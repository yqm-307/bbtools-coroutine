#define BOOST_TEST_DYN_LINK
#define BOOST_TEST_MAIN
#include <boost/test/included/unit_test.hpp>

#include <bbt/coroutine/diagnostic/Diagnostics.hpp>

using namespace bbt::coroutine::diagnostics;

#ifndef BBT_COROUTINE_ENABLE_DIAGNOSTICS

BOOST_AUTO_TEST_CASE(disabled_build_has_only_stubs)
{
    BOOST_CHECK(Enable() == SwitchStatus::NotCompiled);
    BOOST_CHECK(Disable() == SwitchStatus::NotCompiled);
    BOOST_CHECK(QueryWaitSnapshot().status == SwitchStatus::NotCompiled);
    BOOST_CHECK(AnalyzeWaitCyclesAndHotspots().status == SwitchStatus::NotCompiled);
    BOOST_CHECK(QueryScheduleWindow().status == SwitchStatus::NotCompiled);
    const auto status = Status();
    BOOST_CHECK(!status.compiled);
    BOOST_CHECK(!status.enabled);
    BOOST_CHECK_EQUAL(status.memory_used_bytes, 0u);
}

#else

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
#include <bbt/coroutine/coroutine.hpp>

using namespace bbt::coroutine;
using namespace std::chrono_literals;

namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kTestTimeout = 5s;
constexpr int kWaitMs = 3000;
constexpr int kCycleWaitMs = 200;
constexpr std::size_t kStackSize = 128 * 1024;
constexpr std::size_t kMemoryBudget = 4 * 1024 * 1024;

/**
 * 无论用例如何筛选或排序，均在本进程第一次 Enable 前观察冷态。
 */
struct ColdDiagnostics {
    ColdDiagnostics()
    {
        const auto cold = Status();
        BOOST_CHECK(cold.compiled);
        BOOST_CHECK(!cold.enabled);
        BOOST_CHECK_EQUAL(cold.memory_used_bytes, 0u);
    }
};

BOOST_TEST_GLOBAL_FIXTURE(ColdDiagnostics);

struct DisableOnExit {
    ~DisableOnExit() { (void)Disable(); }
};

template <class Predicate> bool WaitUntil(Predicate ready, Clock::duration budget = kTestTimeout)
{
    const auto deadline = Clock::now() + budget;
    do {
        if (ready())
            return true;
        std::this_thread::sleep_for(1ms);
    } while (Clock::now() < deadline);
    return false;
}

template <class F> auto Post(F fn)
{
    auto task = std::make_shared<std::packaged_task<std::invoke_result_t<F>()>>(std::move(fn));
    auto result = task->get_future();
    g_scheduler->RegistCoroutineTask(kStackSize, [task] { (*task)(); });
    return result;
}

template <class T> T Await(std::future<T> result)
{
    BOOST_REQUIRE(result.valid());
    BOOST_REQUIRE(result.wait_for(kTestTimeout) == std::future_status::ready);
    return result.get();
}

void RequireParked(std::uint64_t count)
{
    BOOST_REQUIRE_MESSAGE(
        WaitUntil([=] {
            const auto stats = GetSchedulerStats();
            return stats.blocked_coroutines == count && stats.running_coroutines == 0;
        }),
        "Expected parked coroutines: " << count);
}

void RequireDrained()
{
    BOOST_REQUIRE(WaitUntil([] { return GetSchedulerStats().live_coroutines == 0; }));
}

void EnsureRuntime()
{
    static const bool started = [] {
        auto& cfg = *g_bbt_coroutine_config;
        cfg.m_cfg_static_thread_num = 1;
        cfg.m_cfg_processer_min_num = 1;
        cfg.m_cfg_processer_max_num = 1;
        cfg.m_cfg_stack_size = kStackSize;
        g_scheduler->Start();
        return true;
    }();
    (void)started;
    RequireDrained();
}

WaitOptions WaitDeadline()
{
    return WaitOptions{Clock::now() + std::chrono::milliseconds{kWaitMs}};
}

void CheckClosedWindow()
{
    const auto wait = QueryWaitSnapshot();
    const auto analysis = AnalyzeWaitCyclesAndHotspots();
    const auto schedule = QueryScheduleWindow();
    BOOST_CHECK(wait.status == SwitchStatus::Ok);
    BOOST_CHECK(analysis.status == SwitchStatus::Ok);
    BOOST_CHECK(schedule.status == SwitchStatus::Ok);
    BOOST_CHECK_EQUAL(wait.generation, 0u);
    BOOST_CHECK_EQUAL(analysis.generation, 0u);
    BOOST_CHECK_EQUAL(schedule.generation, 0u);
    BOOST_CHECK(wait.active_waits.empty());
    BOOST_CHECK(analysis.active_waits.empty());
    BOOST_CHECK(analysis.suspected_cycles.empty());
    BOOST_CHECK(analysis.top_by_contended_count.empty());
    BOOST_CHECK(analysis.top_by_total_wait_ns.empty());
    BOOST_CHECK(schedule.active_pool_tasks.empty());
    BOOST_CHECK(schedule.recent_slices.empty());
}

ActiveWaitRecord FindWait(const std::vector<ActiveWaitRecord>& waits, WaitResourceKind kind)
{
    const auto found =
        std::find_if(waits.begin(), waits.end(), [=](const auto& wait) { return wait.resource_kind == kind; });
    BOOST_REQUIRE_MESSAGE(found != waits.end(), "Missing resource kind " << static_cast<int>(kind));
    return *found;
}

int WaitForGate(const std::shared_ptr<sync::Chan<int, 1>>& gate)
{
    int token = 0;
    return gate->TryRead(token, kWaitMs);
}

// clang-format off
}
// clang-format on

BOOST_AUTO_TEST_CASE(window_control_validates_clamps_invalidates_and_reuses)
{
    const DisableOnExit cleanup;
    const auto before = Status();
    BOOST_CHECK(Enable({0ms}) == SwitchStatus::InvalidArgument);
    BOOST_CHECK(Enable({-1ms}) == SwitchStatus::InvalidArgument);
    const auto rejected = Status();
    BOOST_CHECK(!rejected.enabled);
    BOOST_CHECK_EQUAL(rejected.generation, before.generation);
    BOOST_CHECK_EQUAL(rejected.memory_used_bytes, before.memory_used_bytes);

    EnsureRuntime();
    BOOST_REQUIRE(Enable({60s}) == SwitchStatus::Ok);
    const auto first = Status();
    BOOST_CHECK(first.enabled);
    BOOST_REQUIRE_GT(first.window_deadline_ns, first.window_start_ns);
    BOOST_CHECK_LE(first.window_deadline_ns - first.window_start_ns, 30'000'000'000u);
    BOOST_CHECK_GT(first.memory_used_bytes, 0u);
    BOOST_CHECK_LE(first.memory_used_bytes, kMemoryBudget);
    BOOST_CHECK(Enable() == SwitchStatus::Busy);
    BOOST_CHECK_EQUAL(Status().generation, first.generation);

    auto gate = std::make_shared<sync::CoSignal>();
    auto pending = Post([gate] { return gate->Wait(WaitDeadline()); });
    RequireParked(1);
    BOOST_REQUIRE(WaitUntil([&] {
        const auto wait = QueryWaitSnapshot();
        const auto schedule = QueryScheduleWindow();
        return wait.status == SwitchStatus::Ok && wait.generation == first.generation && !wait.active_waits.empty()
               && schedule.status == SwitchStatus::Ok && schedule.generation == first.generation
               && !schedule.recent_slices.empty();
    }));
    BOOST_REQUIRE(Disable() == SwitchStatus::Ok);
    BOOST_CHECK(!Status().enabled);
    CheckClosedWindow();
    gate->Notify();
    BOOST_CHECK(Await(std::move(pending)) == WaitStatus::Completed);
    RequireDrained();

    auto generation = first.generation;
    for (int i = 0; i < 3; ++i) {
        BOOST_REQUIRE(Enable() == SwitchStatus::Ok);
        const auto current = Status();
        BOOST_CHECK_GT(current.generation, generation);
        BOOST_CHECK_EQUAL(current.memory_used_bytes, first.memory_used_bytes);
        generation = current.generation;
        BOOST_REQUIRE(Disable() == SwitchStatus::Ok);
        BOOST_CHECK_LE(Status().memory_used_bytes, kMemoryBudget);
    }
}

BOOST_AUTO_TEST_CASE(timed_two_mutex_cycle_disappears_after_release)
{
    EnsureRuntime();
    const DisableOnExit cleanup;
    BOOST_REQUIRE(Enable() == SwitchStatus::Ok);
    auto a = sync::CoMutex::Create();
    auto b = sync::CoMutex::Create();
    auto gate = std::make_shared<sync::Chan<int, 1>>();
    auto first = Post([=] {
        a->Lock();
        const int ready = WaitForGate(gate);
        const int rc = ready == 0 ? b->TryLock(kCycleWaitMs) : -1;
        if (rc == 0)
            b->UnLock();
        a->UnLock();
        return rc;
    });
    RequireParked(1);
    auto second = Post([=] {
        b->Lock();
        const int ready = gate->TryWrite(1);
        const int rc = ready == 0 ? a->TryLock(kCycleWaitMs) : -1;
        if (rc == 0)
            a->UnLock();
        b->UnLock();
        return rc;
    });

    WaitAnalysisReport report;
    BOOST_REQUIRE_MESSAGE(
        WaitUntil(
            [&] {
                report = AnalyzeWaitCyclesAndHotspots();
                return report.status == SwitchStatus::Ok && report.generation != 0 && !report.partial
                       && !report.timed_out
                       && std::count_if(report.active_waits.begin(), report.active_waits.end(), [](const auto& wait) {
                              return wait.resource_kind == WaitResourceKind::CoMutex;
                          }) == 2;
            },
            500ms),
        "Both timed lock waits must overlap");
    BOOST_REQUIRE_EQUAL(report.suspected_cycles.size(), 1u);
    const auto& cycle = report.suspected_cycles.front();
    BOOST_CHECK(cycle.cross_time_snapshot);
    BOOST_CHECK(cycle.any_has_timeout_or_cancel);
    BOOST_REQUIRE_EQUAL(cycle.edges.size(), 2u);
    const auto& left = cycle.edges[0];
    const auto& right = cycle.edges[1];
    BOOST_CHECK_NE(left.resource_id, right.resource_id);
    BOOST_CHECK_NE(left.waiter_coroutine_id, right.waiter_coroutine_id);
    BOOST_CHECK_EQUAL(left.waiter_coroutine_id, right.holder_coroutine_id);
    BOOST_CHECK_EQUAL(right.waiter_coroutine_id, left.holder_coroutine_id);
    for (const auto& edge : cycle.edges) {
        BOOST_CHECK(edge.resource_kind == WaitResourceKind::CoMutex);
        BOOST_CHECK_NE(edge.resource_id, 0u);
        BOOST_CHECK(edge.has_timeout_or_cancel);
        BOOST_CHECK(std::any_of(report.active_waits.begin(), report.active_waits.end(), [&](const auto& wait) {
            return wait.coroutine_id == edge.waiter_coroutine_id && wait.resource_id == edge.resource_id
                   && wait.resource_gen == edge.resource_gen;
        }));
    }

    const int first_rc = Await(std::move(first));
    const int second_rc = Await(std::move(second));
    BOOST_CHECK(first_rc == 1 || second_rc == 1);
    BOOST_CHECK_GE(first_rc, 0);
    BOOST_CHECK_GE(second_rc, 0);
    RequireDrained();
    const auto after = AnalyzeWaitCyclesAndHotspots();
    BOOST_CHECK(after.status == SwitchStatus::Ok);
    BOOST_CHECK_EQUAL(after.generation, report.generation);
    BOOST_CHECK(!after.partial);
    BOOST_CHECK(!after.timed_out);
    BOOST_CHECK(after.active_waits.empty());
    BOOST_CHECK(after.suspected_cycles.empty());
    const auto snapshot = QueryWaitSnapshot();
    BOOST_CHECK(snapshot.status == SwitchStatus::Ok);
    BOOST_CHECK_EQUAL(snapshot.generation, report.generation);
    BOOST_CHECK(!snapshot.partial);
    BOOST_CHECK(!snapshot.timed_out);
    BOOST_CHECK(snapshot.active_waits.empty());
}

BOOST_AUTO_TEST_CASE(shared_readers_are_not_a_unique_holder_or_cycle)
{
    EnsureRuntime();
    const DisableOnExit cleanup;
    BOOST_REQUIRE(Enable() == SwitchStatus::Ok);
    auto rw = sync::CoRWMutex::Create();
    auto gate = std::make_shared<sync::CoSignal>();
    const auto read = [=] {
        if (rw->RLock() != 0)
            return false;
        const auto released = gate->Wait(WaitDeadline());
        return rw->RUnLock() == 0 && released == WaitStatus::Completed;
    };
    auto reader1 = Post(read);
    auto reader2 = Post(read);
    RequireParked(2);
    auto writer = Post([rw] {
        const int rc = rw->TryWLock(kWaitMs);
        return rc == 0 ? rw->WUnLock() : rc;
    });
    RequireParked(3);

    const auto snapshot = QueryWaitSnapshot();
    BOOST_REQUIRE(snapshot.status == SwitchStatus::Ok);
    BOOST_CHECK(!snapshot.partial);
    const auto wait = FindWait(snapshot.active_waits, WaitResourceKind::CoRWMutexWrite);
    BOOST_CHECK(wait.holder_kind == HolderKind::SharedReaders);
    BOOST_CHECK_GE(wait.holder_reader_count, 2u);
    BOOST_CHECK_EQUAL(wait.holder_coroutine_id, 0u);
    BOOST_CHECK(wait.has_timeout_or_cancel);
    const auto analysis = AnalyzeWaitCyclesAndHotspots();
    BOOST_CHECK(analysis.status == SwitchStatus::Ok);
    BOOST_CHECK_EQUAL(analysis.generation, snapshot.generation);
    BOOST_CHECK(!analysis.partial);
    BOOST_CHECK(!analysis.timed_out);
    BOOST_CHECK(analysis.suspected_cycles.empty());

    gate->Notify();
    BOOST_CHECK(Await(std::move(reader1)));
    BOOST_CHECK(Await(std::move(reader2)));
    BOOST_CHECK_EQUAL(Await(std::move(writer)), 0);
    RequireDrained();
}

BOOST_AUTO_TEST_CASE(hotspot_rankings_separate_completed_time_from_frequency_and_active_waits)
{
    EnsureRuntime();
    const DisableOnExit cleanup;
    BOOST_REQUIRE(Enable() == SwitchStatus::Ok);
    auto slow = sync::CoMutex::Create();
    auto frequent = sync::CoMutex::Create();
    const auto hold = [](auto mutex, auto gate) {
        return Post([=] {
            mutex->Lock();
            const auto result = gate->Wait(WaitDeadline());
            mutex->UnLock();
            return result;
        });
    };
    auto short_gate = std::make_shared<sync::CoSignal>();
    auto short_holder = hold(frequent, short_gate);
    RequireParked(1);
    BOOST_REQUIRE_EQUAL(
        Await(Post([frequent] {
            int timeouts = 0;
            for (int i = 0; i < 12; ++i) {
                const int rc = frequent->TryLock(1);
                if (rc == 0)
                    frequent->UnLock();
                if (rc == 1)
                    ++timeouts;
            }
            return timeouts;
        })),
        12);
    short_gate->Notify();
    BOOST_REQUIRE(Await(std::move(short_holder)) == WaitStatus::Completed);
    RequireDrained();
    const auto short_only = AnalyzeWaitCyclesAndHotspots();
    BOOST_REQUIRE(short_only.status == SwitchStatus::Ok);
    BOOST_REQUIRE_EQUAL(short_only.top_by_contended_count.size(), 1u);
    const auto short_stats = short_only.top_by_contended_count.front();
    BOOST_CHECK_EQUAL(short_stats.contended_count, 12u);
    BOOST_CHECK_EQUAL(short_stats.completed_wait_count, 12u);
    BOOST_REQUIRE_GT(short_stats.total_wait_ns, 0u);
    BOOST_REQUIRE_LT(short_stats.total_wait_ns, 1'000'000'000u);

    auto slow_gate = std::make_shared<sync::CoSignal>();
    auto slow_holder = hold(slow, slow_gate);
    RequireParked(1);
    auto contender = Post([slow] {
        const int rc = slow->TryLock(kWaitMs);
        if (rc == 0)
            slow->UnLock();
        return rc;
    });
    RequireParked(2);

    /**
     * 留出约 30 ms 的慢等待；若短等待因调度开销变长，则按实际总耗时留出下界。
     */
    std::this_thread::sleep_for(
        std::max(std::chrono::nanoseconds{30ms}, std::chrono::nanoseconds{short_stats.total_wait_ns} + 1ms));
    const auto active = AnalyzeWaitCyclesAndHotspots();
    BOOST_REQUIRE(active.status == SwitchStatus::Ok);
    const auto waiting = FindWait(active.active_waits, WaitResourceKind::CoMutex);
    BOOST_CHECK_NE(waiting.resource_id, short_stats.resource_id);
    BOOST_REQUIRE_EQUAL(active.top_by_contended_count.size(), 1u);
    BOOST_CHECK_EQUAL(active.top_by_contended_count.front().resource_id, short_stats.resource_id);
    BOOST_REQUIRE_EQUAL(active.top_by_total_wait_ns.size(), 1u);
    BOOST_CHECK_EQUAL(active.top_by_total_wait_ns.front().resource_id, short_stats.resource_id);
    slow_gate->Notify();
    BOOST_CHECK(Await(std::move(slow_holder)) == WaitStatus::Completed);
    BOOST_CHECK_EQUAL(Await(std::move(contender)), 0);
    RequireDrained();

    const auto report = AnalyzeWaitCyclesAndHotspots();
    BOOST_REQUIRE(report.status == SwitchStatus::Ok);
    BOOST_CHECK(report.active_waits.empty());
    BOOST_REQUIRE_EQUAL(report.top_by_contended_count.size(), 2u);
    BOOST_REQUIRE_EQUAL(report.top_by_total_wait_ns.size(), 2u);
    BOOST_CHECK_EQUAL(report.top_by_contended_count.front().resource_id, short_stats.resource_id);
    BOOST_CHECK_EQUAL(report.top_by_contended_count.back().resource_id, waiting.resource_id);
    const auto& long_wait = report.top_by_total_wait_ns.front();
    const auto& short_waits = report.top_by_total_wait_ns.back();
    BOOST_CHECK_EQUAL(long_wait.resource_id, waiting.resource_id);
    BOOST_CHECK_EQUAL(short_waits.resource_id, short_stats.resource_id);
    BOOST_CHECK_EQUAL(long_wait.contended_count, 1u);
    BOOST_CHECK_EQUAL(long_wait.completed_wait_count, 1u);
    BOOST_CHECK_GE(short_waits.contended_count, 12u);
    BOOST_CHECK_GE(long_wait.total_wait_ns, 30'000'000u);
    BOOST_CHECK_GT(long_wait.total_wait_ns, short_waits.total_wait_ns);
}

BOOST_AUTO_TEST_CASE(non_lock_waits_and_pool_slices_have_the_right_attribution)
{
    EnsureRuntime();
    const DisableOnExit cleanup;
    BOOST_REQUIRE(Enable() == SwitchStatus::Ok);
    auto cond = sync::CoCond::Create();
    auto signal = std::make_shared<sync::CoSignal>();
    auto waiter = sync::CoWaiter::Create();
    auto channel = std::make_shared<sync::Chan<int, 1>>();
    auto selected = std::make_shared<sync::Chan<int, 1>>();
    auto on_cond = Post([cond] { return cond->WaitFor(kWaitMs); });
    auto on_signal = Post([signal] { return signal->Wait(WaitDeadline()); });
    auto on_waiter = Post([waiter] { return waiter->WaitWithTimeout(kWaitMs); });
    auto on_chan = Post([channel] { return WaitForGate(channel); });
    auto on_select = Post([selected] {
        int token = 0;
        return sync::CoSelect().CaseRead(selected, token).CaseTimeout(kWaitMs).Run();
    });
    RequireParked(5);
    const auto wait = QueryWaitSnapshot();
    BOOST_REQUIRE(wait.status == SwitchStatus::Ok);
    BOOST_CHECK(FindWait(wait.active_waits, WaitResourceKind::CoCond).holder_kind == HolderKind::Unknown);
    BOOST_CHECK(FindWait(wait.active_waits, WaitResourceKind::CoSignal).holder_kind == HolderKind::Unknown);
    BOOST_CHECK(FindWait(wait.active_waits, WaitResourceKind::CoWaiter).holder_kind == HolderKind::None);
    BOOST_CHECK(FindWait(wait.active_waits, WaitResourceKind::ChanRecv).holder_kind == HolderKind::None);
    BOOST_CHECK(FindWait(wait.active_waits, WaitResourceKind::CoSelect).holder_kind == HolderKind::None);

    cond->NotifyAll();
    signal->Notify();
    BOOST_CHECK_EQUAL(waiter->Notify(), 0);
    BOOST_CHECK_EQUAL(channel->TryWrite(1), 0);
    BOOST_CHECK_EQUAL(selected->TryWrite(1), 0);
    BOOST_CHECK_EQUAL(Await(std::move(on_cond)), 0);
    BOOST_CHECK(Await(std::move(on_signal)) == WaitStatus::Completed);
    BOOST_CHECK_EQUAL(Await(std::move(on_waiter)), 0);
    BOOST_CHECK_EQUAL(Await(std::move(on_chan)), 0);
    BOOST_CHECK_EQUAL(Await(std::move(on_select)), 0);
    RequireDrained();

    auto work_pool = pool::CoPool::Create(1);
    auto gate = std::make_shared<sync::CoSignal>();
    auto task = work_pool->SubmitWithFuture([gate] {
        if (gate->Wait(WaitDeadline()) != WaitStatus::Completed)
            throw std::runtime_error("Pool task was not released");
    });
    BOOST_REQUIRE(task.valid());
    BOOST_REQUIRE(WaitUntil([&] { return work_pool->GetStats().running == 1; }));
    RequireParked(1);
    const auto parked = QueryWaitSnapshot();
    BOOST_REQUIRE(parked.status == SwitchStatus::Ok);
    const auto gate_wait = FindWait(parked.active_waits, WaitResourceKind::CoSignal);
    ScheduleWindowSnapshot schedule;
    BOOST_REQUIRE(WaitUntil([&] {
        schedule = QueryScheduleWindow();
        return schedule.status == SwitchStatus::Ok
               && std::any_of(schedule.recent_slices.begin(), schedule.recent_slices.end(), [&](const auto& slice) {
                      return slice.coroutine_id == gate_wait.coroutine_id;
                  });
    }));
    BOOST_REQUIRE_EQUAL(schedule.active_pool_tasks.size(), 1u);
    const auto& binding = schedule.active_pool_tasks.front();
    BOOST_CHECK_NE(binding.pool_id, 0u);
    BOOST_CHECK_NE(binding.task_id, 0u);
    BOOST_CHECK_EQUAL(binding.worker_coroutine_id, gate_wait.coroutine_id);
    BOOST_CHECK_EQUAL(schedule.generation, parked.generation);

    gate->Notify();
    Await(std::move(task));
    BOOST_REQUIRE(WaitUntil([&] { return work_pool->GetStats().completed_total == 1; }));
    RequireParked(1);
    const auto after = QueryScheduleWindow();
    BOOST_CHECK(after.status == SwitchStatus::Ok);
    BOOST_CHECK_EQUAL(after.generation, schedule.generation);
    BOOST_CHECK(!after.partial);
    BOOST_CHECK(!after.timed_out);
    BOOST_CHECK(after.active_pool_tasks.empty());
    BOOST_CHECK(!after.recent_slices.empty());
    work_pool->Release();
    RequireDrained();
}

BOOST_AUTO_TEST_CASE(oversized_queries_cap_each_output_list)
{
    EnsureRuntime();
    const DisableOnExit cleanup;
    BOOST_REQUIRE(Enable() == SwitchStatus::Ok);
    constexpr std::size_t limit = 100;
    auto gate = std::make_shared<sync::CoSignal>();
    std::vector<std::future<WaitStatus>> waiting;
    for (std::size_t i = 0; i < limit + 8; ++i)
        waiting.push_back(Post([gate] { return gate->Wait(WaitDeadline()); }));
    RequireParked(waiting.size());

    const QueryOptions oversized{500, 100ms};
    const auto wait = QueryWaitSnapshot(oversized);
    const auto analysis = AnalyzeWaitCyclesAndHotspots(oversized);
    const auto schedule = QueryScheduleWindow(oversized);
    BOOST_CHECK(wait.status == SwitchStatus::Ok);
    BOOST_CHECK(analysis.status == SwitchStatus::Ok);
    BOOST_CHECK(schedule.status == SwitchStatus::Ok);
    BOOST_CHECK(!wait.timed_out);
    BOOST_CHECK(!analysis.timed_out);
    BOOST_CHECK(!schedule.timed_out);
    BOOST_CHECK_EQUAL(wait.active_waits.size(), limit);
    BOOST_CHECK_EQUAL(analysis.active_waits.size(), limit);
    BOOST_CHECK_GT(analysis.sample_count, limit);
    BOOST_CHECK_LE(analysis.suspected_cycles.size(), limit);
    BOOST_CHECK_LE(analysis.top_by_contended_count.size(), limit);
    BOOST_CHECK_LE(analysis.top_by_total_wait_ns.size(), limit);
    BOOST_CHECK_LE(schedule.active_pool_tasks.size(), limit);
    BOOST_CHECK_LE(schedule.recent_slices.size(), limit);

    gate->Notify();
    for (auto& task : waiting)
        BOOST_CHECK(Await(std::move(task)) == WaitStatus::Completed);
    RequireDrained();
}

#endif
