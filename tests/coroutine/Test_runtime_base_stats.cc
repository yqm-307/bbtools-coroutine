#define BOOST_TEST_DYN_LINK
#define BOOST_TEST_MAIN
#include <boost/test/included/unit_test.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#ifndef _WIN32
#include <pthread.h>
#include <sys/eventfd.h>
#include <unistd.h>
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <bbt/coroutine/coroutine.hpp>
#include <bbt/coroutine/detail/StackPool.hpp>

using namespace bbt::co;
using namespace std::chrono_literals;

namespace {

constexpr auto kTestTimeout = 5s;
constexpr int kWaitMs = 5000;
constexpr int kExpireMs = 50;
constexpr std::size_t kStackSize = 128 * 1024;

#if defined(__x86_64__) && defined(__LP64__) && defined(__GLIBCXX__) && !defined(_GLIBCXX_DEBUG)
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
/* 编入按需诊断时记录预留位与锁代次/持有者元数据后的对象大小。 */
static_assert(sizeof(sync::CoMutex) == 168);
static_assert(sizeof(sync::CoRWMutex) == 320);
static_assert(sizeof(sync::CoCond) == 152);
static_assert(sizeof(sync::CoSignal) == 64);
#else
/* 固定 x86-64 libstdc++ 上未编入按需诊断（B0）时的对象大小（零增量）。 */
static_assert(sizeof(sync::CoMutex) == 144);
static_assert(sizeof(sync::CoRWMutex) == 288);
static_assert(sizeof(sync::CoCond) == 144);
static_assert(sizeof(sync::CoSignal) == 64);
#endif
#endif

static_assert(noexcept(GetSchedulerStats()));
static_assert(noexcept(GetStackPoolStats()));
static_assert(noexcept(GetWaitStats()));
static_assert(noexcept(GetSyncStats()));
static_assert(noexcept(GetChanSelectStats()));
static_assert(noexcept(std::declval<const pool::CoPool&>().GetStats()));
static_assert(noexcept(std::declval<const sync::Chan<int, 1>&>().Stats()));
static_assert(noexcept(std::declval<const sync::Chan<int, 0>&>().Stats()));

template <class Predicate> bool WaitUntil(Predicate ready)
{
    const auto deadline = std::chrono::steady_clock::now() + kTestTimeout;
    do {
        if (ready())
            return true;
        std::this_thread::sleep_for(1ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return ready();
}

template <class F> auto Post(F fn, detail::ProcesserId target = BBT_COROUTINE_INVALID_PROCESSER_ID)
{
    auto task = std::make_shared<std::packaged_task<std::invoke_result_t<F>()>>(std::move(fn));
    auto result = task->get_future();
    if (target == BBT_COROUTINE_INVALID_PROCESSER_ID)
        g_scheduler->RegistCoroutineTask(kStackSize, [task] { (*task)(); });
    else
        g_scheduler->RegistCoroutineTaskOn(target, kStackSize, [task] { (*task)(); });
    return result;
}

template <class T> T Await(std::future<T> result)
{
    BOOST_REQUIRE(result.wait_for(kTestTimeout) == std::future_status::ready);
    return result.get();
}

void RequireParked(std::uint64_t count)
{
    BOOST_REQUIRE_MESSAGE(
        WaitUntil([=] { return GetSchedulerStats().blocked_coroutines == count; }),
        "Expected coroutines to park: " << count);
}

void RequireDrained()
{
    BOOST_REQUIRE(WaitUntil([] {
        const auto stats = GetSchedulerStats();
        return stats.live_coroutines == 0 && stats.blocked_coroutines == 0 && stats.running_coroutines == 0;
    }));
}

template <class Stats> void CheckTime(const Stats& before, const Stats& after)
{
    BOOST_CHECK_EQUAL(after.origin_time_ns, before.origin_time_ns);
    BOOST_CHECK_LE(after.origin_time_ns, after.sample_time_ns);
    BOOST_CHECK_GE(after.sample_time_ns, before.sample_time_ns);
}

/**
 * 首次读取全局快照不得创建单例；各用例单独运行时也使用同一份启动配置。
 */
void EnsureRuntime()
{
    static const bool started = [] {
        const auto cold = GetSchedulerStats();
        const auto stack = GetStackPoolStats();
        const auto wait = GetWaitStats();
        const auto sync_stats = GetSyncStats();
        const auto chan = GetChanSelectStats();
        BOOST_CHECK(detail::Scheduler::TryGetInstance() == nullptr);
        BOOST_CHECK(detail::StackPool::TryGetInstance() == nullptr);
        BOOST_CHECK_EQUAL(cold.active_workers, 0u);
        BOOST_CHECK_EQUAL(stack.live, 0u);
        BOOST_CHECK_GT(cold.origin_time_ns, 0u);
        BOOST_CHECK_LE(cold.origin_time_ns, cold.sample_time_ns);
        BOOST_CHECK_EQUAL(stack.origin_time_ns, cold.origin_time_ns);
        BOOST_CHECK_EQUAL(wait.origin_time_ns, cold.origin_time_ns);
        BOOST_CHECK_EQUAL(sync_stats.origin_time_ns, cold.origin_time_ns);
        BOOST_CHECK_EQUAL(chan.origin_time_ns, cold.origin_time_ns);

        auto& cfg = *g_bbt_coroutine_config;
        cfg.m_cfg_static_thread_num = 1;
        cfg.m_cfg_processer_min_num = 1;
        cfg.m_cfg_processer_max_num = 2;
        cfg.m_cfg_stack_size = kStackSize;
        g_scheduler->Start();
        CheckTime(cold, GetSchedulerStats());
        return true;
    }();
    (void)started;
    RequireDrained();
}

WorkerStats Worker(const SchedulerStats& stats, detail::ProcesserId id)
{
    const auto it = std::find_if(
        stats.workers.begin(), stats.workers.end(), [=](const auto& worker) { return worker.processer_id == id; });
    BOOST_REQUIRE(it != stats.workers.end());
    return *it;
}

void CheckRetiredTotals(const SchedulerStats& before, const SchedulerStats& after)
{
    CheckTime(before, after);
    BOOST_CHECK_EQUAL(after.submitted_total, before.submitted_total);
    BOOST_CHECK_EQUAL(after.admitted_total, before.admitted_total);
    BOOST_CHECK_EQUAL(after.rejected_total, before.rejected_total);
    BOOST_CHECK_EQUAL(after.scheduled_total, before.scheduled_total);
    BOOST_CHECK_EQUAL(after.completed_total, before.completed_total);
    BOOST_CHECK_EQUAL(after.suspended_total, before.suspended_total);
    BOOST_CHECK_EQUAL(after.steal_in_total, before.steal_in_total);
    BOOST_CHECK_EQUAL(after.steal_out_total, before.steal_out_total);
    BOOST_CHECK_EQUAL(after.migrated_in_total, before.migrated_in_total);
    BOOST_CHECK_EQUAL(after.global_pull_total, before.global_pull_total);
    BOOST_CHECK_EQUAL(after.worker_admitted_total, before.worker_admitted_total);
    BOOST_CHECK_GE(after.stall_loops, before.stall_loops);
}

void ExercisePool(bool routed)
{
    using pool::CoPool;
    using pool::CoPoolOptions;
    using Status = pool::CoPoolSubmitStatus;
    const StackRequest request{kStackSize, true};
    auto work_pool = routed ? CoPool::Create(CoPoolOptions{{{request, 1, 1}}}) : CoPool::Create(1);
    auto submit = [&](auto fn) {
        if (routed)
            return work_pool->Submit(request, std::move(fn));
        return work_pool->Submit(std::move(fn)) == 0 ? Status::Accepted : Status::Released;
    };
    BOOST_REQUIRE(submit([] { throw std::runtime_error("unhandled test job"); }) == Status::Accepted);
    BOOST_REQUIRE(WaitUntil([&] { return work_pool->GetStats().completed_total == 1; }));

    /**
     * 运行中的任务只在池封口后返回，确保第二条任务留在队列里供 Release 排空。
     */
    BOOST_REQUIRE(
        submit([work_pool] {
            const auto deadline = std::chrono::steady_clock::now() + kTestTimeout;
            while (!work_pool->GetStats().closed && std::chrono::steady_clock::now() < deadline)
                (void)bbtco_sleep(1);
            if (!work_pool->GetStats().closed)
                throw std::runtime_error("pool did not close");
        })
        == Status::Accepted);
    BOOST_REQUIRE(WaitUntil([&] { return work_pool->GetStats().running == 1; }));
    BOOST_REQUIRE(submit([] { throw std::runtime_error("queued job must not run"); }) == Status::Accepted);
    BOOST_REQUIRE_EQUAL(work_pool->GetStats().queued, 1u);
    if (routed) {
        BOOST_CHECK(submit([] {}) == Status::QueueFull);
        BOOST_CHECK(work_pool->Submit(StackRequest{kStackSize, false}, [] {}) == Status::NoExactClass);
    }

    work_pool->Release();
    BOOST_CHECK(submit([] {}) == Status::Released);
    const auto drained = work_pool->GetStats();
    BOOST_CHECK_EQUAL(drained.routed_mode, routed);
    BOOST_CHECK(drained.closed);
    BOOST_CHECK_EQUAL(drained.running, 0u);
    BOOST_CHECK_EQUAL(drained.queued, 0u);
    BOOST_CHECK_EQUAL(drained.workers_total, 1u);
    BOOST_CHECK_EQUAL(drained.workers_active, 0u);
    BOOST_CHECK_EQUAL(drained.queue_capacity, routed ? 1u : 0u);
    BOOST_CHECK_EQUAL(drained.submitted_total, 3u);
    BOOST_CHECK_EQUAL(drained.completed_total, 2u);
    BOOST_CHECK_EQUAL(drained.rejected_full_total, routed ? 1u : 0u);
    BOOST_CHECK_EQUAL(drained.rejected_closed_total, 1u);
    BOOST_CHECK_EQUAL(drained.rejected_no_class_total, routed ? 1u : 0u);
    BOOST_CHECK_EQUAL(drained.cancelled_on_drain_total, 1u);
    BOOST_CHECK_EQUAL(drained.unhandled_exception_total, 1u);
    BOOST_CHECK_EQUAL(work_pool->GetUnhandledExceptionCount(), drained.unhandled_exception_total);
    BOOST_REQUIRE_EQUAL(drained.classes.size(), routed ? 1u : 0u);
    if (routed) {
        const auto& entry = drained.classes.front();
        BOOST_CHECK_EQUAL(entry.request.usable_bytes, request.usable_bytes);
        BOOST_CHECK_EQUAL(entry.request.protect, request.protect);
        BOOST_CHECK_EQUAL(entry.submitted_total, drained.submitted_total);
        BOOST_CHECK_EQUAL(entry.completed_total, drained.completed_total);
        BOOST_CHECK_EQUAL(entry.rejected_full_total, drained.rejected_full_total);
        BOOST_CHECK_EQUAL(entry.rejected_closed_total, drained.rejected_closed_total);
        BOOST_CHECK_EQUAL(entry.cancelled_on_drain_total, drained.cancelled_on_drain_total);
        BOOST_CHECK_EQUAL(entry.unhandled_exception_total, drained.unhandled_exception_total);
        BOOST_CHECK_EQUAL(entry.running, 0u);
        BOOST_CHECK_EQUAL(entry.queued, 0u);
    }
    RequireDrained();
}

#ifndef _WIN32
struct EventFd {
    const int fd = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);

    ~EventFd()
    {
        if (fd >= 0)
            ::close(fd);
    }
};
#endif

/**
 * 持锁者用独立通道等待放行，避免为待测的同步原语额外记账。
 */
template <class Hold, class Release, class Timed, class Acquire>
void ExerciseLock(Hold hold, Release release, Timed timed, Acquire acquire)
{
    auto gate = sync::Chan<int, 1>::Create();
    auto holder = Post([=] {
        const int locked = hold();
        if (locked != 0)
            return locked;
        int token = 0;
        const int received = gate->TryRead(token, kWaitMs);
        release();
        return received;
    });
    RequireParked(1);
    BOOST_CHECK_EQUAL(Await(Post([=] { return timed(kExpireMs); })), 1);
    auto contender = Post(acquire);
    RequireParked(2);
    BOOST_REQUIRE_EQUAL(gate->TryWrite(1), 0);
    BOOST_CHECK_EQUAL(Await(std::move(holder)), 0);
    BOOST_CHECK_EQUAL(Await(std::move(contender)), 0);
    RequireDrained();
}

void CheckLock(const MutexStats& before, const MutexStats& after)
{
    BOOST_CHECK_EQUAL(after.fast_acquired_total - before.fast_acquired_total, 1u);
    BOOST_CHECK_EQUAL(after.contended_total - before.contended_total, 2u);
    BOOST_CHECK_EQUAL(after.acquired_total - before.acquired_total, 2u);
    BOOST_CHECK_EQUAL(after.unlocked_total - before.unlocked_total, 2u);
    BOOST_CHECK_EQUAL(after.timed_out_total - before.timed_out_total, 1u);
    BOOST_CHECK_EQUAL(after.wake_total - before.wake_total, 1u);
    BOOST_CHECK_EQUAL(after.active_waiters, 0u);
}

} // namespace

BOOST_AUTO_TEST_CASE(scheduler_worker_counters_survive_retirement)
{
    EnsureRuntime();
    const auto before = GetSchedulerStats();
    BOOST_REQUIRE_EQUAL(before.active_workers, 1u);
    BOOST_REQUIRE_EQUAL(before.workers.size(), 1u);
    const auto original = before.workers.front().processer_id;
    auto signal = sync::CoSignal::Create();
    auto parked = Post(
        [signal] {
            if (signal->Wait() != WaitStatus::Completed)
                throw std::runtime_error("scheduler migration wait failed");
            return detail::Processer::TryGetLocalProcesser()->GetId();
        },
        original);
    RequireParked(1);
    BOOST_CHECK_EQUAL(GetSchedulerStats().live_coroutines, 1u);

    /**
     * 先在唯一 worker 上挂起任务并占住该 worker，再扩容。队列只能由新增
     * worker 偷取；原 worker 仍被占用时唤醒挂起任务，恢复方也只能是新增 worker。
     */
    std::promise<void> unblock;
    auto entered = std::make_shared<std::promise<void>>();
    auto occupied = Post(
        [gate = unblock.get_future().share(), entered] {
            entered->set_value();
            return gate.wait_for(kTestTimeout) == std::future_status::ready;
        },
        original);
    Await(entered->get_future());
    constexpr std::size_t batch_size = 8;
    std::vector<std::future<detail::ProcesserId>> stolen;
    for (std::size_t i = 0; i < batch_size; ++i)
        stolen.push_back(Post([] { return detail::Processer::TryGetLocalProcesser()->GetId(); }, original));

    using Resize = detail::ProcesserResizeResult;
    BOOST_REQUIRE(g_scheduler->SetProcesserNum(2) == Resize::Ok);
    const auto expanded = GetSchedulerStats();
    BOOST_REQUIRE_EQUAL(expanded.active_workers, 2u);
    BOOST_REQUIRE_EQUAL(expanded.workers.size(), 2u);
    const auto newcomer = expanded.workers[expanded.workers.front().processer_id == original ? 1 : 0].processer_id;
    BOOST_REQUIRE_NE(newcomer, original);
    for (auto& result : stolen)
        BOOST_CHECK_EQUAL(Await(std::move(result)), newcomer);
    signal->Notify();
    BOOST_CHECK_EQUAL(Await(std::move(parked)), newcomer);
    unblock.set_value();
    BOOST_CHECK(Await(std::move(occupied)));
    RequireDrained();

    const auto drained = GetSchedulerStats();
    CheckTime(before, drained);
    BOOST_CHECK_EQUAL(drained.submitted_total - before.submitted_total, batch_size + 2);
    BOOST_CHECK_EQUAL(drained.admitted_total - before.admitted_total, batch_size + 2);
    BOOST_CHECK_EQUAL(drained.completed_total - before.completed_total, batch_size + 2);
    BOOST_CHECK_EQUAL(drained.scheduled_total - before.scheduled_total, batch_size + 3);
    BOOST_CHECK_EQUAL(drained.suspended_total - before.suspended_total, 1u);
    BOOST_CHECK_GE(drained.steal_in_total - before.steal_in_total, batch_size);
    BOOST_CHECK_EQUAL(drained.steal_in_total - before.steal_in_total, drained.steal_out_total - before.steal_out_total);
    BOOST_CHECK_EQUAL(drained.migrated_in_total - before.migrated_in_total, 1u);
    BOOST_CHECK_EQUAL(drained.live_coroutines, 0u);
    BOOST_CHECK_EQUAL(drained.blocked_coroutines, 0u);
    const auto source = Worker(drained, original);
    const auto recipient = Worker(drained, newcomer);
    BOOST_CHECK_EQUAL(source.suspended_count - before.workers.front().suspended_count, 1u);
    BOOST_CHECK_GE(source.steal_out_count - before.workers.front().steal_out_count, batch_size);
    BOOST_CHECK_GE(source.admitted_count - before.workers.front().admitted_count, batch_size + 2);
    BOOST_CHECK_GE(recipient.steal_in_count, batch_size);
    BOOST_CHECK_EQUAL(recipient.migrated_in_count, 1u);
    BOOST_CHECK_EQUAL(recipient.scheduled_count, batch_size + 1);
    BOOST_CHECK_EQUAL(recipient.completed_count, batch_size + 1);
    BOOST_CHECK(!source.busy);
    BOOST_CHECK(!recipient.busy);

    BOOST_REQUIRE(g_scheduler->SetProcesserNum(1) == Resize::Pending);
    BOOST_REQUIRE(WaitUntil([&] { return GetSchedulerStats().retired_workers_total > drained.retired_workers_total; }));
    const auto retired = GetSchedulerStats();
    BOOST_CHECK_EQUAL(retired.retired_workers_total, drained.retired_workers_total + 1);
    BOOST_CHECK_EQUAL(retired.active_workers, 1u);
    BOOST_REQUIRE_EQUAL(retired.workers.size(), 1u);
    BOOST_CHECK_GT(retired.completed_total, retired.workers.front().completed_count);
    CheckRetiredTotals(drained, retired);
}

BOOST_AUTO_TEST_CASE(stack_cache_and_routed_and_legacy_pool_counters)
{
    EnsureRuntime();
    auto& stack_pool = *detail::StackPool::GetInstance();
    stack_pool.ReleaseUnused();
    const auto before = GetStackPoolStats();
    constexpr StackRequest request{256 * 1024, true};
    auto lease = stack_pool.Acquire(request);
    BOOST_REQUIRE(lease);
    const auto borrowed = GetStackPoolStats();
    BOOST_CHECK_EQUAL(borrowed.borrowed, before.borrowed + 1);
    BOOST_CHECK_EQUAL(borrowed.idle, before.idle);
    BOOST_CHECK_EQUAL(borrowed.miss_total, before.miss_total + 1);
    BOOST_CHECK_EQUAL(borrowed.hit_total, before.hit_total);
    BOOST_CHECK_GE(borrowed.peak_borrowed, borrowed.borrowed);
    BOOST_CHECK_GE(borrowed.peak_borrowed, before.peak_borrowed);
    BOOST_CHECK_EQUAL(borrowed.committed_usable_bytes, before.committed_usable_bytes + request.usable_bytes);

    lease.reset();
    const auto returned = GetStackPoolStats();
    BOOST_CHECK_EQUAL(returned.borrowed, before.borrowed);
    BOOST_CHECK_EQUAL(returned.idle, before.idle + 1);
    BOOST_CHECK_EQUAL(returned.return_total, before.return_total + 1);
    lease = stack_pool.Acquire(request);
    BOOST_REQUIRE(lease);
    BOOST_CHECK_EQUAL(GetStackPoolStats().hit_total, before.hit_total + 1);
    lease.reset();
    const auto reused = GetStackPoolStats();
    BOOST_CHECK_EQUAL(reused.return_total, before.return_total + 2);
    BOOST_CHECK_EQUAL(reused.miss_total, borrowed.miss_total);
    BOOST_CHECK_EQUAL(reused.peak_borrowed, borrowed.peak_borrowed);
    CheckTime(before, reused);

    stack_pool.ReleaseUnused();
    const auto recycled = GetStackPoolStats();
    BOOST_CHECK_EQUAL(recycled.idle, 0u);
    BOOST_CHECK_EQUAL(recycled.borrowed, before.borrowed);
    BOOST_CHECK_EQUAL(recycled.return_total, reused.return_total);
    BOOST_CHECK_EQUAL(recycled.hit_total, reused.hit_total);
    BOOST_CHECK_EQUAL(recycled.miss_total, reused.miss_total);
    ExercisePool(true);
    ExercisePool(false);
}

#ifndef _WIN32
BOOST_AUTO_TEST_CASE(poll_event_registration_and_waiter_outcomes_are_separate)
{
    EnsureRuntime();
    const auto before = GetWaitStats();
    auto waiter = sync::CoWaiter::Create();
    BOOST_CHECK(waiter->Wait(WaitOptions{}) == WaitStatus::InvalidContext);

    auto waiting = Post([waiter] { return waiter->Wait(WaitOptions{}); });
    RequireParked(1);
    const auto pending = GetWaitStats();
    BOOST_CHECK_EQUAL(pending.poll_event.active_events, before.poll_event.active_events + 1);
    BOOST_CHECK_EQUAL(pending.waiter.active_waiters, before.waiter.active_waiters + 1);
    BOOST_CHECK(Await(Post([waiter] { return waiter->Wait(WaitOptions{}); })) == WaitStatus::AlreadyWaiting);
    BOOST_REQUIRE_EQUAL(waiter->Notify(), 0);
    BOOST_CHECK(Await(std::move(waiting)) == WaitStatus::Completed);
    BOOST_CHECK_EQUAL(Await(Post([waiter] { return waiter->WaitWithTimeout(kExpireMs); })), 1);

    auto current = std::make_shared<std::promise<detail::Coroutine*>>();
    auto cancelling = Post([waiter, current] {
        current->set_value(g_bbt_tls_coroutine_co);
        return waiter->Wait(WaitOptions{});
    });
    auto* coroutine = Await(current->get_future());
    BOOST_REQUIRE(coroutine != nullptr);
    RequireParked(1);
    coroutine->RequestCancel();
    BOOST_CHECK(Await(std::move(cancelling)) == WaitStatus::Cancelled);

    auto event = std::make_shared<EventFd>();
    BOOST_REQUIRE_GE(event->fd, 0);
    auto reading = Post([waiter, event] {
        sync::CombinedWaitOptions options;
        options.fd = event->fd;
        options.want_readable = true;
        return waiter->Wait(options);
    });
    RequireParked(1);
    const std::uint64_t token = 1;
    BOOST_REQUIRE_EQUAL(::write(event->fd, &token, sizeof(token)), sizeof(token));
    BOOST_CHECK(Await(std::move(reading)) == sync::CombinedWaitStatus::FdReadable);
    RequireDrained();

    const auto after = GetWaitStats();
    CheckTime(before, after);
    BOOST_CHECK_EQUAL(after.poll_event.registered_total - before.poll_event.registered_total, 4u);
    BOOST_CHECK_EQUAL(after.poll_event.custom_registered_total - before.poll_event.custom_registered_total, 4u);
    BOOST_CHECK_EQUAL(after.poll_event.fd_registered_total - before.poll_event.fd_registered_total, 1u);
    BOOST_CHECK_EQUAL(after.poll_event.timer_registered_total - before.poll_event.timer_registered_total, 1u);
    BOOST_CHECK_EQUAL(after.poll_event.triggered_total - before.poll_event.triggered_total, 4u);
    BOOST_CHECK_EQUAL(after.poll_event.fd_ready_total - before.poll_event.fd_ready_total, 1u);
    BOOST_CHECK_EQUAL(after.poll_event.timed_out_total - before.poll_event.timed_out_total, 1u);
    BOOST_CHECK_EQUAL(after.poll_event.cancelled_total - before.poll_event.cancelled_total, 1u);
    BOOST_CHECK_EQUAL(after.poll_event.active_events, before.poll_event.active_events);
    BOOST_CHECK_EQUAL(after.waiter.wait_total - before.waiter.wait_total, 6u);
    BOOST_CHECK_EQUAL(after.waiter.completed_total - before.waiter.completed_total, 1u);
    BOOST_CHECK_EQUAL(after.waiter.timed_out_total - before.waiter.timed_out_total, 1u);
    BOOST_CHECK_EQUAL(after.waiter.cancelled_total - before.waiter.cancelled_total, 1u);
    BOOST_CHECK_EQUAL(after.waiter.already_waiting_total - before.waiter.already_waiting_total, 1u);
    BOOST_CHECK_EQUAL(after.waiter.invalid_context_total - before.waiter.invalid_context_total, 1u);
    BOOST_CHECK_EQUAL(after.waiter.combined_wait_total - before.waiter.combined_wait_total, 1u);
    BOOST_CHECK_EQUAL(after.waiter.fd_ready_total - before.waiter.fd_ready_total, 1u);
    BOOST_CHECK_EQUAL(after.waiter.active_waiters, before.waiter.active_waiters);
}
#endif

BOOST_AUTO_TEST_CASE(sync_fast_contended_timed_and_delivered_wakes)
{
    EnsureRuntime();
    const auto before = GetSyncStats();
    auto mutex = sync::CoMutex::Create();
    const auto lock = [mutex] {
        mutex->Lock();
        return 0;
    };
    const auto unlock = [mutex] {
        mutex->UnLock();
    };
    ExerciseLock(
        lock,
        unlock,
        [mutex](int ms) { return mutex->TryLock(ms); },
        [=] {
            lock();
            unlock();
            return 0;
        });

    auto rw = sync::CoRWMutex::Create();
    ExerciseLock(
        [rw] { return rw->WLock(); },
        [rw] { rw->WUnLock(); },
        [rw](int ms) { return rw->TryRLock(ms); },
        [rw] {
            const int rc = rw->RLock();
            return rc == 0 ? rw->RUnLock() : rc;
        });
    ExerciseLock(
        [rw] { return rw->RLock(); },
        [rw] { rw->RUnLock(); },
        [rw](int ms) { return rw->TryWLock(ms); },
        [rw] {
            const int rc = rw->WLock();
            return rc == 0 ? rw->WUnLock() : rc;
        });

    auto cond = sync::CoCond::Create();
    auto first = Post([cond] { return cond->WaitFor(kWaitMs); });
    auto second = Post([cond] { return cond->WaitFor(kWaitMs); });
    RequireParked(2);
    BOOST_CHECK_EQUAL(GetSyncStats().cond.active_waiters, 2u);
    BOOST_REQUIRE_EQUAL(cond->NotifyOne(), 0);
    RequireParked(1);
    BOOST_CHECK_EQUAL(GetSyncStats().cond.wakes_delivered_total, before.cond.wakes_delivered_total + 1);
    cond->NotifyAll();
    BOOST_CHECK_EQUAL(Await(std::move(first)), 0);
    BOOST_CHECK_EQUAL(Await(std::move(second)), 0);
    BOOST_CHECK_EQUAL(Await(Post([cond] { return cond->WaitFor(kExpireMs); })), 1);

    auto signal = sync::CoSignal::Create();
    auto blocked =
        Post([signal] { return signal->Wait(WaitOptions{std::chrono::steady_clock::now() + kTestTimeout}); });
    RequireParked(1);
    BOOST_CHECK_EQUAL(GetSyncStats().signal.active_waiters, 1u);
    signal->Notify();
    BOOST_CHECK(Await(std::move(blocked)) == WaitStatus::Completed);
    BOOST_CHECK(Await(Post([signal] { return signal->Wait(); })) == WaitStatus::Completed);
    auto unsignalled = sync::CoSignal::Create();
    BOOST_CHECK(
        Await(Post([unsignalled] {
            return unsignalled->Wait(
                WaitOptions{std::chrono::steady_clock::now() + std::chrono::milliseconds(kExpireMs)});
        }))
        == WaitStatus::TimedOut);
    RequireDrained();

    const auto after = GetSyncStats();
    CheckTime(before, after);
    CheckLock(before.mutex, after.mutex);
    CheckLock(before.rw_mutex.read, after.rw_mutex.read);
    CheckLock(before.rw_mutex.write, after.rw_mutex.write);
    BOOST_CHECK_EQUAL(after.cond.wait_total - before.cond.wait_total, 3u);
    BOOST_CHECK_EQUAL(after.cond.completed_total - before.cond.completed_total, 2u);
    BOOST_CHECK_EQUAL(after.cond.timed_out_total - before.cond.timed_out_total, 1u);
    BOOST_CHECK_EQUAL(after.cond.notify_one_total - before.cond.notify_one_total, 1u);
    BOOST_CHECK_EQUAL(after.cond.notify_all_total - before.cond.notify_all_total, 1u);
    BOOST_CHECK_EQUAL(after.cond.wakes_delivered_total - before.cond.wakes_delivered_total, 2u);
    BOOST_CHECK_EQUAL(after.cond.active_waiters, 0u);
    BOOST_CHECK_EQUAL(after.signal.wait_total - before.signal.wait_total, 3u);
    BOOST_CHECK_EQUAL(after.signal.completed_total - before.signal.completed_total, 2u);
    BOOST_CHECK_EQUAL(after.signal.fast_completed_total - before.signal.fast_completed_total, 1u);
    BOOST_CHECK_EQUAL(after.signal.timed_out_total - before.signal.timed_out_total, 1u);
    BOOST_CHECK_EQUAL(after.signal.notify_total - before.signal.notify_total, 1u);
    BOOST_CHECK_EQUAL(after.signal.wakes_delivered_total - before.signal.wakes_delivered_total, 1u);
    BOOST_CHECK_EQUAL(after.signal.active_waiters, 0u);
}

/**
 * 通道与多路选择：核对有缓冲/无缓冲收发、关闭、选择胜出（立即/阻塞/关闭/默认/超时）及输家不重复计完成。
 */
BOOST_AUTO_TEST_CASE(chan_and_coselect_winner_only_accounting)
{
    EnsureRuntime();
    const auto before = GetChanSelectStats();

    auto ch1 = sync::Chan<int, 2>::Create();
    auto ch2 = sync::Chan<int, 2>::Create();
    auto unbuf = sync::Chan<int, 0>::Create();

    /* 1. 有缓冲立即写/读与 CoSelect 立即写胜出，输家不计入完成。 */
    const int winner =
        Await(Post([ch1, ch2] { return bbt_co_await sync::CoSelect().CaseWrite(ch1, 42).CaseWrite(ch2, 99).Run(); }));
    BOOST_CHECK(winner == 0 || winner == 1);
    const auto s1 = ch1->Stats();
    const auto s2 = ch2->Stats();
    BOOST_CHECK_EQUAL(s1.send_immediate_total + s2.send_immediate_total, 1u);
    BOOST_CHECK_EQUAL(s1.buffered + s2.buffered, 1u);

    /* 2. CoSelect 阻塞读胜出，输家分支撤销不计完成。 */
    auto recv_ch = sync::Chan<int, 1>::Create();
    auto idle_ch = sync::Chan<int, 1>::Create();
    auto selected_val = std::make_shared<int>(0);
    auto sel_fut = Post([recv_ch, idle_ch, selected_val] {
        return bbt_co_await sync::CoSelect().CaseRead(recv_ch, *selected_val).CaseRead(idle_ch, *selected_val).Run();
    });
    RequireParked(1);
    BOOST_CHECK_EQUAL(Await(Post([recv_ch] { return bbt_co_await recv_ch->Write(77); })), 0);
    BOOST_CHECK_EQUAL(Await(std::move(sel_fut)), 0);
    BOOST_CHECK_EQUAL(*selected_val, 77);
    BOOST_CHECK_EQUAL(recv_ch->Stats().recv_blocked_total, 1u);
    BOOST_CHECK_EQUAL(idle_ch->Stats().recv_immediate_total, 0u);
    BOOST_CHECK_EQUAL(idle_ch->Stats().recv_blocked_total, 0u);

    /* 3. Default、Timeout 与已关闭通道胜出。 */
    int dummy = 0;
    BOOST_CHECK_EQUAL(
        Await(
            Post([idle_ch, &dummy] { return bbt_co_await sync::CoSelect().CaseRead(idle_ch, dummy).Default().Run(); })),
        -1);
    BOOST_CHECK_EQUAL(
        Await(Post([idle_ch, &dummy] {
            return bbt_co_await sync::CoSelect().CaseRead(idle_ch, dummy).CaseTimeout(kExpireMs).Run();
        })),
        -1);
    idle_ch->Close();
    BOOST_CHECK_EQUAL(
        Await(Post([idle_ch, &dummy] { return bbt_co_await sync::CoSelect().CaseRead(idle_ch, dummy).Run(); })), 0);
    BOOST_CHECK_GE(idle_ch->Stats().recv_closed_total, 1u);

    /* 4. 无缓冲通道直连配对与 size/capacity 口径。 */
    BOOST_CHECK_EQUAL(unbuf->capacity(), 0u);
    BOOST_CHECK_EQUAL(unbuf->size(), 0u);
    auto writer = Post([unbuf] { return bbt_co_await unbuf->Write(123); });
    RequireParked(1);
    int got = 0;
    BOOST_CHECK_EQUAL(Await(Post([unbuf, &got] { return bbt_co_await unbuf->Read(got); })), 0);
    BOOST_CHECK_EQUAL(Await(std::move(writer)), 0);
    BOOST_CHECK_EQUAL(got, 123);
    BOOST_CHECK_EQUAL(unbuf->Stats().send_blocked_total, 1u);
    BOOST_CHECK_EQUAL(unbuf->Stats().recv_immediate_total, 1u);
    RequireDrained();

    const auto after = GetChanSelectStats();
    CheckTime(before, after);
    BOOST_CHECK_GE(after.chan.send_total - before.chan.send_total, 3u);
    BOOST_CHECK_GE(after.chan.recv_total - before.chan.recv_total, 2u);
    BOOST_CHECK_GE(after.chan.closed_total - before.chan.closed_total, 1u);
    BOOST_CHECK_EQUAL(after.select_total - before.select_total, 5u);
    BOOST_CHECK_EQUAL(after.select_completed_total - before.select_completed_total, 3u);
    BOOST_CHECK_EQUAL(after.select_default_total - before.select_default_total, 1u);
    BOOST_CHECK_EQUAL(after.select_timed_out_total - before.select_timed_out_total, 1u);
}

#ifndef _WIN32
/**
 * 原生线程首次统计发生在 pthread_key_create 析构回调中时，退出后快照不悬空且计数归档。
 */
BOOST_AUTO_TEST_CASE(late_pthread_destructor_first_stats_use_is_safe)
{
    EnsureRuntime();
    const auto before = GetSyncStats();
    pthread_key_t key{};
    BOOST_REQUIRE_EQUAL(
        ::pthread_key_create(
            &key,
            [](void* arg) {
                auto* sig = static_cast<sync::CoSignal*>(arg);
                sig->Notify();
            }),
        0);

    sync::CoSignal signal;
    std::thread native_thread([&key, &signal] { ::pthread_setspecific(key, &signal); });
    native_thread.join();
    ::pthread_key_delete(key);

    const auto after = GetSyncStats();
    BOOST_CHECK_GE(after.signal.notify_total, before.signal.notify_total + 1);
    const auto sched = GetSchedulerStats();
    BOOST_CHECK(sched.details_complete);
    BOOST_CHECK_EQUAL(sched.ready_coroutines, sched.global_ready_queue_size);
    for (const auto& w : sched.workers)
        BOOST_CHECK_EQUAL(w.ready_queue_size, 0u);
}
#else
namespace {
void WINAPI LateFlsStatsCallback(void* arg)
{
    if (arg != nullptr)
        static_cast<sync::CoSignal*>(arg)->Notify();
}
} // namespace

/**
 * Windows 原生线程首次统计发生在 FlsAlloc 析构回调中时，退出后快照不悬空且计数归档。
 */
BOOST_AUTO_TEST_CASE(late_fls_destructor_first_stats_use_is_safe)
{
    EnsureRuntime();
    const auto before = GetSyncStats();
    const DWORD key = ::FlsAlloc(&LateFlsStatsCallback);
    BOOST_REQUIRE_NE(key, FLS_OUT_OF_INDEXES);

    sync::CoSignal signal;
    std::thread native_thread([key, &signal] { (void)::FlsSetValue(key, &signal); });
    native_thread.join();
    BOOST_CHECK(::FlsFree(key) != 0);

    const auto after = GetSyncStats();
    BOOST_CHECK_GE(after.signal.notify_total, before.signal.notify_total + 1);
    const auto sched = GetSchedulerStats();
    BOOST_CHECK(sched.details_complete);
    BOOST_CHECK_EQUAL(sched.ready_coroutines, sched.global_ready_queue_size);
    for (const auto& w : sched.workers)
        BOOST_CHECK_EQUAL(w.ready_queue_size, 0u);
}
#endif
