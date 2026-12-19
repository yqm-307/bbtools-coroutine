/**
 * @file RuntimeStats.cc
 * @brief 基础计数的进程级存储及只读快照入口。
 */
#include <bbt/coroutine/stats/RuntimeStats.hpp>
#include <array>
#include <chrono>
#include <mutex>
#include <new>
#ifndef _WIN32
#include <pthread.h>
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <bbt/coroutine/detail/Scheduler.hpp>
#include <bbt/coroutine/detail/StackPool.hpp>
#include <bbt/coroutine/stats/detail/BaseStatsCounters.hpp>

namespace bbt::co::detail {
namespace {
constexpr std::size_t kCounterCount = static_cast<std::size_t>(BaseStatsCounter::Count);
constexpr std::size_t kMaxShards = 128;
std::atomic<uint64_t> g_stats_origin_ns{0};

struct BaseStatsRegistry {
    std::mutex mtx;
#ifndef _WIN32
    pthread_key_t key{};
#else
    DWORD fls_index{FLS_OUT_OF_INDEXES};
#endif
    bool key_ready{false};
    bool slot_used[kMaxShards]{};
    BaseStatsShard slots[kMaxShards]{};
    std::atomic<int64_t> retired[kCounterCount]{};
};

void FoldShardOnExit(void* ptr) noexcept;

#ifndef _WIN32
void OnThreadExitFoldShard(void* ptr) noexcept
{
    FoldShardOnExit(ptr);
}
#else
VOID WINAPI OnThreadExitFoldShard(PVOID ptr) noexcept
{
    FoldShardOnExit(ptr);
}
#endif

BaseStatsRegistry& Registry() noexcept
{
    alignas(BaseStatsRegistry) static unsigned char storage[sizeof(BaseStatsRegistry)];
    static std::once_flag init_flag;
    std::call_once(init_flag, [] {
        auto* reg = ::new (static_cast<void*>(storage)) BaseStatsRegistry();
#ifndef _WIN32
        reg->key_ready = (::pthread_key_create(&reg->key, &OnThreadExitFoldShard) == 0);
#else
        reg->fls_index = ::FlsAlloc(&OnThreadExitFoldShard);
        reg->key_ready = (reg->fls_index != FLS_OUT_OF_INDEXES);
#endif
    });
    return *reinterpret_cast<BaseStatsRegistry*>(storage);
}

void FoldShardOnExit(void* ptr) noexcept
{
    g_tls_base_stats_shard = nullptr;
    if (!ptr)
        return;
    auto* shard = static_cast<BaseStatsShard*>(ptr);
    auto& reg = Registry();
    std::lock_guard<std::mutex> lock(reg.mtx);
    const std::ptrdiff_t idx = shard - reg.slots;
    if (idx < 0 || static_cast<std::size_t>(idx) >= kMaxShards || !reg.slot_used[idx])
        return;
    for (std::size_t i = 0; i < kCounterCount; ++i) {
        const auto delta = shard->values[i].load(std::memory_order_relaxed);
        if (delta != 0) {
            reg.retired[i].fetch_add(delta, std::memory_order_relaxed);
            shard->values[i].store(0, std::memory_order_relaxed);
        }
    }
    reg.slot_used[idx] = false;
}

std::array<uint64_t, kCounterCount> SnapshotCounters() noexcept
{
    std::array<int64_t, kCounterCount> sums{};
    auto& reg = Registry();
    {
        std::lock_guard<std::mutex> lock(reg.mtx);
        for (std::size_t i = 0; i < kCounterCount; ++i)
            sums[i] = reg.retired[i].load(std::memory_order_relaxed);
        for (std::size_t s = 0; s < kMaxShards; ++s) {
            if (!reg.slot_used[s])
                continue;
            for (std::size_t i = 0; i < kCounterCount; ++i)
                sums[i] += reg.slots[s].values[i].load(std::memory_order_relaxed);
        }
    }
    std::array<uint64_t, kCounterCount> out{};
    for (std::size_t i = 0; i < kCounterCount; ++i)
        out[i] = sums[i] > 0 ? static_cast<uint64_t>(sums[i]) : 0;
    return out;
}
} // namespace

#if defined(__GNUC__) || defined(__clang__)
thread_local BaseStatsShard* g_tls_base_stats_shard __attribute__((tls_model("initial-exec"))) = nullptr;
#else
thread_local BaseStatsShard* g_tls_base_stats_shard = nullptr;
#endif

BaseStatsShard* AcquireBaseStatsShard() noexcept
{
    auto& reg = Registry();
    if (!reg.key_ready)
        return nullptr;
#ifndef _WIN32
    if (void* existing = ::pthread_getspecific(reg.key)) {
#else
    if (void* existing = ::FlsGetValue(reg.fls_index)) {
#endif
        auto* shard = static_cast<BaseStatsShard*>(existing);
        g_tls_base_stats_shard = shard;
        return shard;
    }
    BaseStatsShard* claimed = nullptr;
    {
        std::lock_guard<std::mutex> lock(reg.mtx);
        for (std::size_t s = 0; s < kMaxShards; ++s) {
            if (!reg.slot_used[s]) {
                reg.slot_used[s] = true;
                claimed = &reg.slots[s];
                break;
            }
        }
    }
    if (!claimed)
        return nullptr;
#ifndef _WIN32
    if (::pthread_setspecific(reg.key, claimed) != 0) {
#else
    if (!::FlsSetValue(reg.fls_index, claimed)) {
#endif
        std::lock_guard<std::mutex> lock(reg.mtx);
        reg.slot_used[claimed - reg.slots] = false;
        return nullptr;
    }
    g_tls_base_stats_shard = claimed;
    return claimed;
}

void RecordBaseStatFallback(BaseStatsCounter counter, int64_t delta) noexcept
{
    Registry().retired[static_cast<std::size_t>(counter)].fetch_add(delta, std::memory_order_relaxed);
}

BaseStatsTime SampleBaseStatsTime() noexcept
{
    using Clock = std::chrono::steady_clock;
    auto origin = g_stats_origin_ns.load(std::memory_order_relaxed);
    const auto sample = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
    if (origin == 0) {
        if (g_stats_origin_ns.compare_exchange_strong(origin, sample, std::memory_order_relaxed))
            origin = sample;
    }
    return {origin, sample < origin ? origin : sample};
}

namespace {

/* 建立计数槽时取起点；其它 TU 的静态初始化若先查询，也只读一次时钟。 */
[[maybe_unused]] const auto g_stats_initial_time = SampleBaseStatsTime();

} // namespace
} // namespace bbt::co::detail

namespace bbt::co {
namespace {
using Counter = detail::BaseStatsCounter;
using CounterArray = std::array<uint64_t, static_cast<std::size_t>(Counter::Count)>;

uint64_t ReadAt(const CounterArray& values, Counter counter) noexcept
{
    return values[static_cast<std::size_t>(counter)];
}
} // namespace

SchedulerStats GetSchedulerStats() noexcept
{
    if (const auto* scheduler = detail::Scheduler::TryGetInstance())
        return scheduler->GetBaseStats();
    SchedulerStats stats;
    detail::StampBaseStats(stats);
    return stats;
}

StackPoolStats GetStackPoolStats() noexcept
{
    if (const auto* pool = detail::StackPool::TryGetInstance())
        return pool->GetStats();
    StackPoolStats stats;
    detail::StampBaseStats(stats);
    return stats;
}

WaitSubsystemStats GetWaitStats() noexcept
{
    WaitSubsystemStats stats;
    detail::StampBaseStats(stats);
    const auto values = detail::SnapshotCounters();
    stats.poll_event = {
        ReadAt(values, Counter::PollEventRegistered),
        ReadAt(values, Counter::PollEventRegisterFailed),
        ReadAt(values, Counter::PollEventTriggered),
        ReadAt(values, Counter::PollEventUnregistered),
        ReadAt(values, Counter::PollEventActive),
        ReadAt(values, Counter::PollEventFdRegistered),
        ReadAt(values, Counter::PollEventTimerRegistered),
        ReadAt(values, Counter::PollEventCustomRegistered),
        ReadAt(values, Counter::PollEventFdReady),
        ReadAt(values, Counter::PollEventFdClosed),
        ReadAt(values, Counter::PollEventTimedOut),
        ReadAt(values, Counter::PollEventCancelled)};
    stats.waiter = {
        ReadAt(values, Counter::WaiterWait),
        ReadAt(values, Counter::WaiterCompleted),
        ReadAt(values, Counter::WaiterTimedOut),
        ReadAt(values, Counter::WaiterCancelled),
        ReadAt(values, Counter::WaiterFailed),
        ReadAt(values, Counter::WaiterNotify),
        ReadAt(values, Counter::WaiterActive),
        ReadAt(values, Counter::WaiterCombinedWait),
        ReadAt(values, Counter::WaiterFdReady),
        ReadAt(values, Counter::WaiterFdClosed),
        ReadAt(values, Counter::WaiterAlreadyWaiting),
        ReadAt(values, Counter::WaiterInvalidContext)};
    return stats;
}

SyncStats GetSyncStats() noexcept
{
    SyncStats stats;
    detail::StampBaseStats(stats);
    const auto values = detail::SnapshotCounters();
    stats.mutex = {
        ReadAt(values, Counter::MutexAcquired),
        ReadAt(values, Counter::MutexContended),
        ReadAt(values, Counter::MutexTimedOut),
        ReadAt(values, Counter::MutexActive),
        ReadAt(values, Counter::MutexFastAcquired),
        ReadAt(values, Counter::MutexUnlocked),
        ReadAt(values, Counter::MutexCancelled),
        ReadAt(values, Counter::MutexFailed),
        ReadAt(values, Counter::MutexWake)};
    stats.rw_mutex.read = {
        ReadAt(values, Counter::RWMutexReadAcquired),
        ReadAt(values, Counter::RWMutexReadContended),
        ReadAt(values, Counter::RWMutexReadTimedOut),
        ReadAt(values, Counter::RWMutexReadActive),
        ReadAt(values, Counter::RWMutexReadFastAcquired),
        ReadAt(values, Counter::RWMutexReadUnlocked),
        ReadAt(values, Counter::RWMutexReadCancelled),
        ReadAt(values, Counter::RWMutexReadFailed),
        ReadAt(values, Counter::RWMutexReadWake)};
    stats.rw_mutex.write = {
        ReadAt(values, Counter::RWMutexWriteAcquired),
        ReadAt(values, Counter::RWMutexWriteContended),
        ReadAt(values, Counter::RWMutexWriteTimedOut),
        ReadAt(values, Counter::RWMutexWriteActive),
        ReadAt(values, Counter::RWMutexWriteFastAcquired),
        ReadAt(values, Counter::RWMutexWriteUnlocked),
        ReadAt(values, Counter::RWMutexWriteCancelled),
        ReadAt(values, Counter::RWMutexWriteFailed),
        ReadAt(values, Counter::RWMutexWriteWake)};
    stats.cond = {
        ReadAt(values, Counter::CondWait),
        ReadAt(values, Counter::CondTimedOut),
        ReadAt(values, Counter::CondCancelled),
        ReadAt(values, Counter::CondNotifyOne),
        ReadAt(values, Counter::CondNotifyAll),
        ReadAt(values, Counter::CondActive),
        ReadAt(values, Counter::CondCompleted),
        ReadAt(values, Counter::CondFailed),
        ReadAt(values, Counter::CondWakesDelivered)};
    stats.signal = {
        ReadAt(values, Counter::SignalWait),
        ReadAt(values, Counter::SignalCompleted),
        ReadAt(values, Counter::SignalTimedOut),
        ReadAt(values, Counter::SignalCancelled),
        ReadAt(values, Counter::SignalNotify),
        ReadAt(values, Counter::SignalActive),
        ReadAt(values, Counter::SignalFastCompleted),
        ReadAt(values, Counter::SignalFailed),
        ReadAt(values, Counter::SignalWakesDelivered)};
    return stats;
}

ChanSelectStats GetChanSelectStats() noexcept
{
    ChanSelectStats stats;
    detail::StampBaseStats(stats);
    const auto values = detail::SnapshotCounters();
    stats.chan = {
        ReadAt(values, Counter::ChanSend),
        ReadAt(values, Counter::ChanRecv),
        ReadAt(values, Counter::ChanBlockedSend),
        ReadAt(values, Counter::ChanBlockedRecv),
        ReadAt(values, Counter::ChanTimedOut),
        ReadAt(values, Counter::ChanCancelled),
        ReadAt(values, Counter::ChanClosed)};
    stats.select_total = ReadAt(values, Counter::Select);
    stats.select_completed_total = ReadAt(values, Counter::SelectCompleted);
    stats.select_timed_out_total = ReadAt(values, Counter::SelectTimedOut);
    stats.select_cancelled_total = ReadAt(values, Counter::SelectCancelled);
    stats.select_default_total = ReadAt(values, Counter::SelectDefault);
    stats.select_failed_total = ReadAt(values, Counter::SelectFailed);
    return stats;
}

} // namespace bbt::co
