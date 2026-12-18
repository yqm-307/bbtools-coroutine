/**
 * @file BaseStatsCounters.hpp
 * @brief 固定类别的全进程计数槽；模板实例与各翻译单元共用同一份存储。
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace bbt::coroutine::detail {

enum class BaseStatsCounter : std::size_t {
    PollEventRegistered,
    PollEventRegisterFailed,
    PollEventTriggered,
    PollEventUnregistered,
    PollEventActive,
    PollEventFdRegistered,
    PollEventTimerRegistered,
    PollEventCustomRegistered,
    PollEventFdReady,
    PollEventFdClosed,
    PollEventTimedOut,
    PollEventCancelled,
    WaiterWait,
    WaiterCompleted,
    WaiterTimedOut,
    WaiterCancelled,
    WaiterFailed,
    WaiterNotify,
    WaiterActive,
    WaiterCombinedWait,
    WaiterFdReady,
    WaiterFdClosed,
    WaiterAlreadyWaiting,
    WaiterInvalidContext,
    MutexAcquired,
    MutexContended,
    MutexTimedOut,
    MutexActive,
    MutexFastAcquired,
    MutexUnlocked,
    MutexCancelled,
    MutexFailed,
    MutexWake,
    RWMutexReadAcquired,
    RWMutexReadContended,
    RWMutexReadTimedOut,
    RWMutexReadActive,
    RWMutexReadFastAcquired,
    RWMutexReadUnlocked,
    RWMutexReadCancelled,
    RWMutexReadFailed,
    RWMutexReadWake,
    RWMutexWriteAcquired,
    RWMutexWriteContended,
    RWMutexWriteTimedOut,
    RWMutexWriteActive,
    RWMutexWriteFastAcquired,
    RWMutexWriteUnlocked,
    RWMutexWriteCancelled,
    RWMutexWriteFailed,
    RWMutexWriteWake,
    CondWait,
    CondTimedOut,
    CondCancelled,
    CondNotifyOne,
    CondNotifyAll,
    CondActive,
    CondCompleted,
    CondFailed,
    CondWakesDelivered,
    SignalWait,
    SignalCompleted,
    SignalTimedOut,
    SignalCancelled,
    SignalNotify,
    SignalActive,
    SignalFastCompleted,
    SignalFailed,
    SignalWakesDelivered,
    ChanSend,
    ChanRecv,
    ChanBlockedSend,
    ChanBlockedRecv,
    ChanTimedOut,
    ChanCancelled,
    ChanClosed,
    Select,
    SelectCompleted,
    SelectTimedOut,
    SelectCancelled,
    SelectDefault,
    SelectFailed,
    Count,
};

struct alignas(64) BaseStatsShard {
    std::atomic<int64_t> values[static_cast<std::size_t>(BaseStatsCounter::Count)]{};
};

#if defined(__GNUC__) || defined(__clang__)
extern thread_local BaseStatsShard* g_tls_base_stats_shard __attribute__((tls_model("initial-exec")));
#else
extern thread_local BaseStatsShard* g_tls_base_stats_shard;
#endif

BaseStatsShard* AcquireBaseStatsShard() noexcept;
void RecordBaseStatFallback(BaseStatsCounter counter, int64_t delta) noexcept;

/**
 * @brief 记录已确定的事件或结果，不读取时钟、不初始化运行时；热路径为单写者线程分片，无原子总线锁。
 */
inline void RecordBaseStat(BaseStatsCounter counter, uint64_t count = 1) noexcept
{
    BaseStatsShard* shard = g_tls_base_stats_shard;
    if (__builtin_expect(!shard, 0))
        shard = AcquireBaseStatsShard();
    if (__builtin_expect(shard != nullptr, 1)) {
        auto& slot = shard->values[static_cast<std::size_t>(counter)];
        slot.store(slot.load(std::memory_order_relaxed) + static_cast<int64_t>(count), std::memory_order_relaxed);
    } else {
        RecordBaseStatFallback(counter, static_cast<int64_t>(count));
    }
}

/**
 * @brief 结束一个已计入的活动项，不参与原语的完成仲裁。
 */
inline void ReleaseBaseStat(BaseStatsCounter counter) noexcept
{
    BaseStatsShard* shard = g_tls_base_stats_shard;
    if (__builtin_expect(!shard, 0))
        shard = AcquireBaseStatsShard();
    if (__builtin_expect(shard != nullptr, 1)) {
        auto& slot = shard->values[static_cast<std::size_t>(counter)];
        slot.store(slot.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
    } else {
        RecordBaseStatFallback(counter, -1);
    }
}

/**
 * @brief 由等待调用的栈帧持有；登记后开始计数，返回或展开时自动核销。
 */
class ScopedBaseStatsGauge {
public:
    explicit ScopedBaseStatsGauge(BaseStatsCounter counter) noexcept
        : m_counter(counter)
    {
    }

    ScopedBaseStatsGauge(const ScopedBaseStatsGauge&) = delete;
    ScopedBaseStatsGauge& operator=(const ScopedBaseStatsGauge&) = delete;

    void Activate() noexcept
    {
        if (!m_active) {
            RecordBaseStat(m_counter);
            m_active = true;
        }
    }

    ~ScopedBaseStatsGauge()
    {
        if (m_active)
            ReleaseBaseStat(m_counter);
    }

private:
    BaseStatsCounter m_counter;
    bool m_active{false};
};

/**
 * @brief 快照的时钟值共享同一 monotonic 起点，不用于计算单次操作耗时。
 */
struct BaseStatsTime {
    uint64_t origin_time_ns;
    uint64_t sample_time_ns;
};

BaseStatsTime SampleBaseStatsTime() noexcept;

template <class Snapshot> void StampBaseStats(Snapshot& snapshot) noexcept
{
    const auto time = SampleBaseStatsTime();
    snapshot.origin_time_ns = time.origin_time_ns;
    snapshot.sample_time_ns = time.sample_time_ns;
}

} // namespace bbt::coroutine::detail
