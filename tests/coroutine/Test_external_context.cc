/**
 * @file Test_external_context.cc
 * @brief Stage 2 independent QA suite for ExternalContext (BBT-2 §2.1-2.5, zero Lua dependency).
 *
 * Each test case runs in its own isolated OS process via CTest `--run_test=external_context/<mode>`
 * because Scheduler::Start() obeys the single-initialization process-lifetime contract.
 */

#define BOOST_TEST_MAIN
#include <boost/test/included/unit_test.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

#include <bbt/core/thread/Lock.hpp>
#include <bbt/coroutine/ExternalContext.hpp>
#include <bbt/coroutine/coroutine.hpp>
#include <bbt/coroutine/detail/CfsRunQueue.hpp>
#include <bbt/coroutine/detail/CoPollEvent.hpp>
#include <bbt/coroutine/detail/Coroutine.hpp>
#include <bbt/coroutine/detail/GlobalConfig.hpp>
#include <bbt/coroutine/detail/Processer.hpp>
#include <bbt/coroutine/detail/Scheduler.hpp>
#include <bbt/coroutine/sync/Chan.hpp>
#include <bbt/coroutine/sync/CoMutex.hpp>
#include <bbt/coroutine/sync/CoSelect.hpp>
#include <bbt/coroutine/sync/CoSignal.hpp>
#include <bbt/coroutine/sync/CoWaiter.hpp>

using namespace bbt::co;
using namespace bbt::co::detail;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

#if defined(__linux__)
/* 仅在显式布防的故障注入窗口内按序触发 bad_alloc，其余用例与线程零干预。 */
inline thread_local bool tl_oom_armed = false;
inline thread_local int tl_oom_seen = 0;
inline thread_local int tl_oom_fail_on = 0;
inline thread_local int tl_oom_hits = 0;

struct ScopedOomInjector {
    explicit ScopedOomInjector(int fail_on) noexcept
    {
        tl_oom_seen = 0;
        tl_oom_fail_on = fail_on;
        tl_oom_hits = 0;
        tl_oom_armed = true;
    }

    ~ScopedOomInjector() noexcept { tl_oom_armed = false; }

    int Hits() const noexcept { return tl_oom_hits; }
};
#endif

struct SimpleTrackedContext {
    int* destroy_calls{nullptr};
    int* dtor_calls{nullptr};
    std::thread::id* dtor_tid{nullptr};
    bool moved{false};

    SimpleTrackedContext(int* dc, int* dtor, std::thread::id* tid) noexcept
        : destroy_calls(dc)
        , dtor_calls(dtor)
        , dtor_tid(tid)
    {
    }

    SimpleTrackedContext(SimpleTrackedContext&& other) noexcept
        : destroy_calls(other.destroy_calls)
        , dtor_calls(other.dtor_calls)
        , dtor_tid(other.dtor_tid)
    {
        other.moved = true;
    }

    SimpleTrackedContext(const SimpleTrackedContext&) = delete;
    SimpleTrackedContext& operator=(const SimpleTrackedContext&) = delete;
    SimpleTrackedContext& operator=(SimpleTrackedContext&&) = delete;

    ~SimpleTrackedContext() noexcept
    {
        if (!moved && dtor_calls != nullptr) {
            ++(*dtor_calls);
            if (dtor_tid != nullptr)
                *dtor_tid = std::this_thread::get_id();
        }
    }

    ExternalAction Resume(const ExternalResumeInput&) noexcept { return ExternalAction::Complete(); }

    void Destroy(ExternalDestroyReason) noexcept
    {
        if (destroy_calls != nullptr)
            ++(*destroy_calls);
    }
};

struct SimpleTrackedFactory {
    int* factory_calls{nullptr};
    int* dtor_calls{nullptr};
    int* destroy_calls{nullptr};
    std::thread::id* dtor_tid{nullptr};
    bool moved{false};

    SimpleTrackedFactory(int* fc, int* dtor, int* dc, std::thread::id* tid) noexcept
        : factory_calls(fc)
        , dtor_calls(dtor)
        , destroy_calls(dc)
        , dtor_tid(tid)
    {
    }

    SimpleTrackedFactory(SimpleTrackedFactory&& other) noexcept
        : factory_calls(other.factory_calls)
        , dtor_calls(other.dtor_calls)
        , destroy_calls(other.destroy_calls)
        , dtor_tid(other.dtor_tid)
    {
        other.moved = true;
    }

    SimpleTrackedFactory(const SimpleTrackedFactory&) = delete;
    SimpleTrackedFactory& operator=(const SimpleTrackedFactory&) = delete;
    SimpleTrackedFactory& operator=(SimpleTrackedFactory&&) = delete;

    ~SimpleTrackedFactory() noexcept
    {
        if (!moved && dtor_calls != nullptr) {
            ++(*dtor_calls);
            if (dtor_tid != nullptr)
                *dtor_tid = std::this_thread::get_id();
        }
    }

    SimpleTrackedContext operator()() noexcept
    {
        if (factory_calls != nullptr)
            ++(*factory_calls);
        return SimpleTrackedContext(destroy_calls, nullptr, nullptr);
    }
};

template <class Predicate> bool WaitUntil(Predicate&& pred, std::chrono::milliseconds budget = 5000ms)
{
    const auto deadline = Clock::now() + budget;
    while (!pred()) {
        if (Clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

std::string ExtractExceptionMessage(std::exception_ptr ex)
{
    if (!ex)
        return {};
    try {
        std::rethrow_exception(ex);
    } catch (const std::exception& e) {
        return e.what();
    } catch (...) {
        return "<non-std-exception>";
    }
}

void ConfigureScheduler(size_t initial, size_t min_num, size_t max_num)
{
    auto& cfg = *g_bbt_coroutine_config;
    cfg.m_cfg_static_thread_num = initial;
    cfg.m_cfg_processer_min_num = min_num;
    cfg.m_cfg_processer_max_num = max_num;
    cfg.m_cfg_static_coroutine = 0;
    cfg.m_cfg_stack_protect = false;
    cfg.m_cfg_worker_stall_warn_ms = 0;
    cfg.m_cfg_processer_auto_scale = false;
}

struct CompletionCapture {
    std::mutex mutex;
    std::condition_variable cv;
    int calls{0};
    ExternalCompletionInfo last{};
    std::thread::id callback_tid{};

    void Record(const ExternalCompletionInfo& info)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            ++calls;
            last = info;
            callback_tid = std::this_thread::get_id();
        }
        cv.notify_all();
    }

    bool Wait(std::chrono::milliseconds budget = 5000ms)
    {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, budget, [&] { return calls > 0; });
    }

    int Count()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return calls;
    }
};

struct Gate {
    std::mutex mutex;
    std::condition_variable cv;
    bool entered{false};
    bool open{false};

    void Pass()
    {
        std::unique_lock<std::mutex> lock(mutex);
        entered = true;
        cv.notify_all();
        cv.wait_for(lock, 5s, [&] { return open; });
    }

    bool WaitEntered(std::chrono::milliseconds budget = 5000ms)
    {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, budget, [&] { return entered; });
    }

    void Open()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            open = true;
        }
        cv.notify_all();
    }
};

struct FunctionalExternalContext {
    std::function<ExternalAction(const ExternalResumeInput&)> on_resume;
    std::function<void(ExternalDestroyReason)> on_destroy;
    std::function<void()> on_dtor;
    bool moved_out{false};

    FunctionalExternalContext(
        std::function<ExternalAction(const ExternalResumeInput&)> r,
        std::function<void(ExternalDestroyReason)> d = {},
        std::function<void()> dtor = {})
        : on_resume(std::move(r))
        , on_destroy(std::move(d))
        , on_dtor(std::move(dtor))
    {
    }

    FunctionalExternalContext(FunctionalExternalContext&& other) noexcept
        : on_resume(std::move(other.on_resume))
        , on_destroy(std::move(other.on_destroy))
        , on_dtor(std::move(other.on_dtor))
    {
        other.moved_out = true;
    }

    FunctionalExternalContext& operator=(FunctionalExternalContext&&) = delete;
    FunctionalExternalContext(const FunctionalExternalContext&) = delete;
    FunctionalExternalContext& operator=(const FunctionalExternalContext&) = delete;

    ~FunctionalExternalContext()
    {
        if (!moved_out && on_dtor)
            on_dtor();
    }

    ExternalAction Resume(const ExternalResumeInput& input)
    {
        if (on_resume)
            return on_resume(input);
        return ExternalAction::Complete();
    }

    void Destroy(ExternalDestroyReason reason)
    {
        if (on_destroy)
            on_destroy(reason);
    }
};

/**
 * Distinct non-Lua external body #1: tiny bytecode VM stepper.
 */
struct BytecodeStepperContext {
    enum class Op { Add, Yield, Done };

    std::vector<Op> program;
    size_t pc{0};
    int acc{0};
    std::shared_ptr<std::atomic<int>> out_result;
    std::shared_ptr<std::atomic<int>> destroy_calls;

    ExternalAction Resume(const ExternalResumeInput&)
    {
        while (pc < program.size()) {
            const Op op = program[pc++];
            if (op == Op::Add)
                acc += 7;
            else if (op == Op::Yield)
                return ExternalAction::Ready();
            else if (op == Op::Done)
                return ExternalAction::Complete();
        }
        return ExternalAction::Complete();
    }

    void Destroy(ExternalDestroyReason)
    {
        if (out_result)
            out_result->store(acc, std::memory_order_release);
        if (destroy_calls)
            destroy_calls->fetch_add(1, std::memory_order_acq_rel);
    }
};

/**
 * Distinct non-Lua external body #2: step-table generator with wait support.
 */
struct StepTableContext {
    int stage{0};
    std::shared_ptr<std::atomic<int>> sum;
    std::shared_ptr<std::atomic<int>> destroy_calls;

    ExternalAction Resume(const ExternalResumeInput& input)
    {
        if (stage == 0) {
            ++stage;
            if (sum)
                sum->fetch_add(10, std::memory_order_acq_rel);
            return ExternalAction::Wait(ExternalWait::SleepFor(10ms));
        }
        if (stage == 1) {
            ++stage;
            if (input.reason == ExternalResumeReason::WaitCompleted && sum)
                sum->fetch_add(20, std::memory_order_acq_rel);
            return ExternalAction::Ready();
        }
        if (sum)
            sum->fetch_add(30, std::memory_order_acq_rel);
        return ExternalAction::Complete();
    }

    void Destroy(ExternalDestroyReason)
    {
        if (destroy_calls)
            destroy_calls->fetch_add(1, std::memory_order_acq_rel);
    }
};

class MinimalDriver final : public IProcesserDriver {
public:
    ProcesserDriverResult OnTick(ProcesserDriverPhase) override { return ProcesserDriverResult::Ok; }

    ProcesserDriverResult Wait(std::chrono::microseconds timeout) override
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_cv.wait_for(lock, timeout, [&] { return m_notified; });
        m_notified = false;
        return ProcesserDriverResult::Ok;
    }

    void Wake() noexcept override
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_notified = true;
        }
        m_cv.notify_one();
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_notified{false};
};

struct DomainMisuseReport {
    CoroutineId local_id{999};
    size_t local_stack{999};
    bool in_co{true};
    bool in_ext_ctx{false};
    bool on_worker_thread{false};
    bool require_threw{false};
    bool yield_noop_ok{false};
    int sleep_ret{0};
    WaitStatus waiter_status{WaitStatus::Completed};
    sync::CombinedWaitStatus combined_waiter_status{sync::CombinedWaitStatus::Completed};
    int waiter_legacy_wait_ret{0};
    int waiter_legacy_cb_ret{0};
    int waiter_legacy_timeout_ret{0};
    int waiter_legacy_timeout_cb_ret{0};
    int cond_wait_ret{0};
    int cond_wait_for_ret{0};
    int rw_rlock_ret{0};
    int rw_wlock_ret{0};
    int rw_runlock_ret{0};
    int rw_wunlock_ret{0};
    int rw_tryrlock_ret{0};
    int rw_tryrlock_ms_ret{0};
    int rw_trywlock_ret{0};
    int rw_trywlock_ms_ret{0};
    bool wait_for_macro_threw{false};
    WaitStatus signal_status{WaitStatus::Completed};
    bool mutex_lock_threw{false};
    bool mutex_unlock_threw{false};
    int mutex_trylock_ret{0};
    int mutex_trylock_ms_ret{0};
    int chan_buf_write_ret{0};
    int chan_buf_read_ret{0};
    int chan_buf_trywrite_ms_ret{0};
    int chan_buf_tryread_ms_ret{0};
    int chan_buf_readall_ret{0};
    int chan_zero_write_ret{0};
    int chan_zero_read_ret{0};
    int select_ret{0};
};

DomainMisuseReport RunDomainMisuseChecks()
{
    DomainMisuseReport r{};
    r.local_id = GetLocalCoroutineId();
    r.local_stack = GetLocalCoroutineStackSize();
    r.in_co = IsInCoroutineContext();
    r.in_ext_ctx = IsInExternalCoroutineContext();
    r.on_worker_thread = IsOnSchedulerWorkerThread();

    try {
        RequireCoroutineContext();
        r.require_threw = false;
    } catch (const std::logic_error&) {
        r.require_threw = true;
    } catch (...) {
        r.require_threw = false;
    }

    bbtco_yield;
    r.yield_noop_ok = true;

    r.sleep_ret = bbtco_sleep(10);

    auto waiter = sync::CoWaiter::Create();
    r.waiter_status = waiter->Wait(WaitOptions{});
    r.combined_waiter_status = waiter->Wait(sync::CombinedWaitOptions{});
    r.waiter_legacy_wait_ret = waiter->Wait();
    r.waiter_legacy_cb_ret = waiter->WaitWithCallback([]() { return true; });
    r.waiter_legacy_timeout_ret = waiter->WaitWithTimeout(10);
    r.waiter_legacy_timeout_cb_ret = waiter->WaitWithTimeoutAndCallback(10, []() { return true; });

    auto cond = sync::CoCond::Create();
    r.cond_wait_ret = cond->Wait();
    r.cond_wait_for_ret = cond->WaitFor(10);

    auto rw = sync::CoRWMutex::Create();
    r.rw_rlock_ret = rw->RLock();
    r.rw_wlock_ret = rw->WLock();
    r.rw_runlock_ret = rw->RUnLock();
    r.rw_wunlock_ret = rw->WUnLock();
    r.rw_tryrlock_ret = rw->TryRLock();
    r.rw_tryrlock_ms_ret = rw->TryRLock(10);
    r.rw_trywlock_ret = rw->TryWLock();
    r.rw_trywlock_ms_ret = rw->TryWLock(10);

    try {
        bbtco_wait_for(-1, bbtco_emev_readable, 10);
    } catch (const std::logic_error&) {
        r.wait_for_macro_threw = true;
    } catch (...) {
        r.wait_for_macro_threw = false;
    }

    auto sig = sync::CoSignal::Create();
    r.signal_status = sig->Wait(WaitOptions{});

    auto mtx = sync::CoMutex::Create();
    try {
        mtx->Lock();
    } catch (const std::logic_error&) {
        r.mutex_lock_threw = true;
    }
    try {
        mtx->UnLock();
    } catch (const std::logic_error&) {
        r.mutex_unlock_threw = true;
    }
    r.mutex_trylock_ret = mtx->TryLock();
    r.mutex_trylock_ms_ret = mtx->TryLock(10);

    auto ch_buf = sync::Chan<int, 2>::Create();
    r.chan_buf_write_ret = ch_buf->Write(1);
    int v = 0;
    r.chan_buf_read_ret = ch_buf->Read(v);
    r.chan_buf_trywrite_ms_ret = ch_buf->TryWrite(2, 10);
    r.chan_buf_tryread_ms_ret = ch_buf->TryRead(v, 10);
    std::vector<int> vec;
    r.chan_buf_readall_ret = ch_buf->ReadAll(vec);

    auto ch_zero = sync::Chan<int, 0>::Create();
    r.chan_zero_write_ret = ch_zero->Write(1);
    r.chan_zero_read_ret = ch_zero->Read(v);

    int sel_val = 0;
    r.select_ret = sync::CoSelect().CaseRead(ch_buf, sel_val).Default().Run();
    return r;
}

void AssertDomainMisuseReport(const DomainMisuseReport& r)
{
    BOOST_CHECK_EQUAL(r.local_id, 0u);
    BOOST_CHECK_EQUAL(r.local_stack, 0u);
    BOOST_CHECK(!r.in_co);
    BOOST_CHECK(r.in_ext_ctx);
    BOOST_CHECK(r.on_worker_thread);
    BOOST_CHECK(r.require_threw);
    BOOST_CHECK(r.yield_noop_ok);
    BOOST_CHECK_EQUAL(r.sleep_ret, -1);
    BOOST_CHECK(r.waiter_status == WaitStatus::InvalidContext);
    BOOST_CHECK(r.combined_waiter_status == sync::CombinedWaitStatus::InvalidContext);
    BOOST_CHECK_EQUAL(r.waiter_legacy_wait_ret, -1);
    BOOST_CHECK_EQUAL(r.waiter_legacy_cb_ret, -1);
    BOOST_CHECK_EQUAL(r.waiter_legacy_timeout_ret, -1);
    BOOST_CHECK_EQUAL(r.waiter_legacy_timeout_cb_ret, -1);
    BOOST_CHECK_EQUAL(r.cond_wait_ret, -1);
    BOOST_CHECK_EQUAL(r.cond_wait_for_ret, -1);
    BOOST_CHECK_EQUAL(r.rw_rlock_ret, -1);
    BOOST_CHECK_EQUAL(r.rw_wlock_ret, -1);
    BOOST_CHECK_EQUAL(r.rw_runlock_ret, -1);
    BOOST_CHECK_EQUAL(r.rw_wunlock_ret, -1);
    BOOST_CHECK_EQUAL(r.rw_tryrlock_ret, -1);
    BOOST_CHECK_EQUAL(r.rw_tryrlock_ms_ret, -1);
    BOOST_CHECK_EQUAL(r.rw_trywlock_ret, -1);
    BOOST_CHECK_EQUAL(r.rw_trywlock_ms_ret, -1);
    BOOST_CHECK(r.wait_for_macro_threw);
    BOOST_CHECK(r.signal_status == WaitStatus::InvalidContext);
    BOOST_CHECK(r.mutex_lock_threw);
    BOOST_CHECK(r.mutex_unlock_threw);
    BOOST_CHECK_EQUAL(r.mutex_trylock_ret, -1);
    BOOST_CHECK_EQUAL(r.mutex_trylock_ms_ret, -1);
    BOOST_CHECK_EQUAL(r.chan_buf_write_ret, -2);
    BOOST_CHECK_EQUAL(r.chan_buf_read_ret, -2);
    BOOST_CHECK_EQUAL(r.chan_buf_trywrite_ms_ret, -2);
    BOOST_CHECK_EQUAL(r.chan_buf_tryread_ms_ret, -2);
    BOOST_CHECK_EQUAL(r.chan_buf_readall_ret, -2);
    BOOST_CHECK_EQUAL(r.chan_zero_write_ret, -2);
    BOOST_CHECK_EQUAL(r.chan_zero_read_ret, -2);
    BOOST_CHECK_EQUAL(r.select_ret, -1);
}

#if defined(__linux__)
int RunInChildProcess(const std::function<int()>& body)
{
    const pid_t pid = ::fork();
    BOOST_REQUIRE(pid >= 0);
    if (pid == 0) {
        const int rc = body();
        ::_exit(rc);
    }
    int status = 0;
    BOOST_REQUIRE_EQUAL(::waitpid(pid, &status, 0), pid);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}
#endif

} // namespace

#if defined(__linux__)
void* operator new(std::size_t n)
{
    if (tl_oom_armed) {
        const int ordinal = ++tl_oom_seen;
        if (tl_oom_fail_on > 0 && ordinal == tl_oom_fail_on) {
            tl_oom_armed = false;
            ++tl_oom_hits;
            throw std::bad_alloc();
        }
    }
    if (void* p = std::malloc(n ? n : 1))
        return p;
    throw std::bad_alloc();
}

void* operator new[](std::size_t n)
{
    return ::operator new(n);
}

void operator delete(void* p) noexcept
{
    std::free(p);
}

void operator delete[](void* p) noexcept
{
    std::free(p);
}

void operator delete(void* p, std::size_t) noexcept
{
    std::free(p);
}

void operator delete[](void* p, std::size_t) noexcept
{
    std::free(p);
}
#endif

BOOST_AUTO_TEST_SUITE(external_context)

/**
 * Mode 1: Direct CfsRunQueue::TakeMigratable verification (no Scheduler::Start).
 */
BOOST_AUTO_TEST_CASE(cfs_queue)
{
    // 1. Mixed queue with pinned prefix (6 pinned + 4 unpinned), bounded scan advances cursor.
    {
        CfsRunQueue q;
        CfsEntity pinned[6];
        CfsEntity unpinned[4];
        for (int i = 0; i < 6; ++i) {
            pinned[i].SetPinned(true);
            BOOST_REQUIRE(q.Enqueue(pinned[i], nullptr, CO_PRIORITY_NORMAL, 1));
        }
        for (int i = 0; i < 4; ++i) {
            unpinned[i].SetPinned(false);
            BOOST_REQUIRE(q.Enqueue(unpinned[i], nullptr, CO_PRIORITY_NORMAL, 1));
        }
        BOOST_CHECK_EQUAL(q.Size(), 10u);

        // Scan budget 4 covers pinned[0..3], returns nullptr and advances cursor to pinned[4].
        BOOST_CHECK(q.TakeMigratable(4) == nullptr);
        BOOST_CHECK_EQUAL(q.Size(), 10u);

        // Next call resumes at pinned[4], skips pinned[4..5], steals unpinned[0].
        BOOST_CHECK(q.TakeMigratable(4) == &unpinned[0]);
        BOOST_CHECK(q.TakeMigratable(4) == &unpinned[1]);
        BOOST_CHECK(q.TakeMigratable(4) == &unpinned[2]);
        BOOST_CHECK(q.TakeMigratable(4) == &unpinned[3]);
        BOOST_CHECK_EQUAL(q.Size(), 6u);

        // Only pinned nodes remain: TakeMigratable refuses all of them.
        BOOST_CHECK(q.TakeMigratable(8) == nullptr);
        BOOST_CHECK_EQUAL(q.Size(), 6u);

        // Pinned nodes were never popped/re-inserted: Pick/Account preserves exact CFS order 0..5.
        for (int i = 0; i < 6; ++i) {
            CfsEntity* e = q.Pick();
            BOOST_REQUIRE(e == &pinned[i]);
            q.Account(*e, 10, false);
        }
        BOOST_CHECK_EQUAL(q.Size(), 0u);
    }

    // 2. Pure unpinned fast-path + CFS ordering preserved across Pick/Account + Take() drains all.
    {
        CfsRunQueue q;
        CfsEntity a, b, c;
        BOOST_REQUIRE(q.Enqueue(a, nullptr, CO_PRIORITY_NORMAL, 1));
        BOOST_REQUIRE(q.Enqueue(b, nullptr, CO_PRIORITY_NORMAL, 1));
        BOOST_REQUIRE(q.Enqueue(c, nullptr, CO_PRIORITY_NORMAL, 1));
        BOOST_CHECK(q.TakeMigratable(1) == &a);
        BOOST_CHECK(q.TakeMigratable(1) == &b);
        BOOST_CHECK(q.TakeMigratable(1) == &c);
        BOOST_CHECK(q.TakeMigratable(1) == nullptr);
    }

    // 3. Interleaved pinned/unpinned with varied vruntime debts + cursor invalidation via Pick/Take.
    {
        CfsRunQueue q;
        CfsEntity p0, p1, p2, u0, u1;
        p0.SetPinned(true);
        p1.SetPinned(true);
        p2.SetPinned(true);

        BOOST_REQUIRE(q.Enqueue(p0, nullptr, CO_PRIORITY_NORMAL, 1));
        BOOST_REQUIRE(q.Pick() == &p0);
        q.Account(p0, 20, false);
        BOOST_REQUIRE(q.Enqueue(p0, nullptr, CO_PRIORITY_NORMAL, 1));

        BOOST_REQUIRE(q.Enqueue(p1, nullptr, CO_PRIORITY_NORMAL, 1));
        BOOST_REQUIRE(q.Enqueue(p2, nullptr, CO_PRIORITY_NORMAL, 1));
        BOOST_REQUIRE(q.Enqueue(u0, nullptr, CO_PRIORITY_NORMAL, 1));
        BOOST_REQUIRE(q.Enqueue(u1, nullptr, CO_PRIORITY_NORMAL, 1));

        // Cursor advances into pinned region (p1), then Pick consumes nodes including cursor target.
        BOOST_CHECK(q.TakeMigratable(1) == nullptr);
        CfsEntity* first_pick = q.Pick();
        BOOST_REQUIRE(first_pick != nullptr);
        q.Account(*first_pick, 50, false);
        BOOST_REQUIRE(q.Enqueue(*first_pick, nullptr, CO_PRIORITY_NORMAL, 1));

        CfsEntity* second_pick = q.Pick();
        BOOST_REQUIRE(second_pick != nullptr);
        q.Account(*second_pick, 50, false);
        BOOST_REQUIRE(q.Enqueue(*second_pick, nullptr, CO_PRIORITY_NORMAL, 1));

        // TakeMigratable must still only return unpinned nodes without crashing on stale cursor.
        std::vector<CfsEntity*> stolen;
        while (auto* e = q.TakeMigratable(8))
            stolen.push_back(e);
        BOOST_CHECK_EQUAL(stolen.size(), 2u);
        for (auto* e : stolen)
            BOOST_CHECK(!e->IsPinned());

        // Remaining 3 pinned nodes are all drained by Take() (used on worker retire drain).
        std::vector<CfsEntity*> drained;
        while (auto* e = q.Take())
            drained.push_back(e);
        BOOST_CHECK_EQUAL(drained.size(), 3u);
        for (auto* e : drained)
            BOOST_CHECK(e->IsPinned());
        BOOST_CHECK_EQUAL(q.Size(), 0u);
    }
}

/**
 * Mode 2: Pre-Start API boundaries, rollback on caller thread, abandoned wait requests.
 */
BOOST_AUTO_TEST_CASE(pre_start)
{
    BOOST_REQUIRE(!g_scheduler->IsInitialized());
    BOOST_CHECK(!IsInExternalCoroutineContext());
    BOOST_CHECK(!IsOnSchedulerWorkerThread());

    ExternalWorkerPinToken tok{};
    tok.worker_id = 42;
    tok.generation = 77;
    BOOST_CHECK(AcquireExternalWorkerPin(1, tok) == ExternalWorkerPinStatus::NotInitialized);
    BOOST_CHECK_EQUAL(tok.worker_id, 42u);
    BOOST_CHECK_EQUAL(tok.generation, 77u);
    BOOST_CHECK(ReleaseExternalWorkerPin(tok) == ExternalWorkerPinStatus::NotInitialized);
    BOOST_CHECK_EQUAL(GetExternalWorkerPinCount(1), 0u);
    BOOST_CHECK(GetLastShrinkRestriction() == ExternalShrinkRestriction::None);

    // Direct SubmitExternalTask before Start rolls back on caller thread, never calls Destroy.
    const auto caller_tid = std::this_thread::get_id();
    int destroy_calls = 0;
    int dtor_calls = 0;
    std::thread::id dtor_tid{};
    {
        ExternalTaskOptions opts{};
        auto res = SubmitExternalTask(
            opts,
            FunctionalExternalContext(
                [](const ExternalResumeInput&) { return ExternalAction::Complete(); },
                [&](ExternalDestroyReason) { ++destroy_calls; },
                [&]() {
                    ++dtor_calls;
                    dtor_tid = std::this_thread::get_id();
                }));
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(!res.error.empty());
        BOOST_CHECK(!res.cancel_token.Valid());
        BOOST_CHECK_EQUAL(res.id, BBT_COROUTINE_INVALID_COROUTINE_ID);
    }
    BOOST_CHECK_EQUAL(destroy_calls, 0);
    BOOST_CHECK_EQUAL(dtor_calls, 1);
    BOOST_CHECK(dtor_tid == caller_tid);

    // SubmitExternalTaskFactory before Start rolls back on caller thread without invoking factory.
    int factory_calls = 0;
    int factory_dtor_calls = 0;

    struct TrackedFactory {
        int* calls;
        int* dtors;
        int* ctx_destroys;
        std::thread::id* dtor_tid;
        bool moved{false};

        TrackedFactory(int* c, int* d, int* cd, std::thread::id* tid)
            : calls(c)
            , dtors(d)
            , ctx_destroys(cd)
            , dtor_tid(tid)
        {
        }

        TrackedFactory(TrackedFactory&& o) noexcept
            : calls(o.calls)
            , dtors(o.dtors)
            , ctx_destroys(o.ctx_destroys)
            , dtor_tid(o.dtor_tid)
        {
            o.moved = true;
        }

        ~TrackedFactory()
        {
            if (!moved && dtors) {
                ++(*dtors);
                *dtor_tid = std::this_thread::get_id();
            }
        }

        FunctionalExternalContext operator()()
        {
            ++(*calls);
            return FunctionalExternalContext(
                [](const ExternalResumeInput&) { return ExternalAction::Complete(); },
                [cd = ctx_destroys](ExternalDestroyReason) { ++(*cd); });
        }
    };

    std::thread::id factory_dtor_tid{};
    int factory_ctx_destroys = 0;
    auto fres = SubmitExternalTaskFactory(
        ExternalTaskOptions{},
        TrackedFactory(&factory_calls, &factory_dtor_calls, &factory_ctx_destroys, &factory_dtor_tid));
    BOOST_CHECK(!fres.ok);
    BOOST_CHECK(!fres.error.empty());
    BOOST_CHECK_EQUAL(factory_calls, 0);
    BOOST_CHECK_EQUAL(factory_ctx_destroys, 0);
    BOOST_CHECK_EQUAL(factory_dtor_calls, 1);
    BOOST_CHECK(factory_dtor_tid == caller_tid);

#if defined(__linux__)
    /*
     * 早期拒绝分支逐分配点注入 OOM（ordinal=1 命中 Adapter 构造，ordinal=2 命中拒绝后
     * result.error 堆分配），验证 Direct 与 Factory 均仅析构一次且从不调用 Destroy。
     */
    for (int fail_on = 1; fail_on <= 2; ++fail_on) {
        int d_destroy = 0;
        int d_dtor = 0;
        std::thread::id d_tid{};
        bool threw = false;
        ExternalSubmitResult res{};
        int hits = 0;
        {
            ScopedOomInjector oom(fail_on);
            try {
                res = SubmitExternalTask(ExternalTaskOptions{}, SimpleTrackedContext(&d_destroy, &d_dtor, &d_tid));
            } catch (const std::bad_alloc&) {
                threw = true;
            }
            hits = oom.Hits();
        }
        BOOST_CHECK_EQUAL(hits, 1);
        BOOST_CHECK_EQUAL(threw, fail_on == 1);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(d_destroy, 0);
        BOOST_CHECK_EQUAL(d_dtor, 1);
        BOOST_CHECK(d_tid == caller_tid);

        int f_calls = 0;
        int f_dtor = 0;
        int f_destroy = 0;
        std::thread::id f_tid{};
        bool f_threw = false;
        ExternalSubmitResult fres_oom{};
        int f_hits = 0;
        {
            ScopedOomInjector oom(fail_on);
            try {
                fres_oom = SubmitExternalTaskFactory(
                    ExternalTaskOptions{}, SimpleTrackedFactory(&f_calls, &f_dtor, &f_destroy, &f_tid));
            } catch (const std::bad_alloc&) {
                f_threw = true;
            }
            f_hits = oom.Hits();
        }
        BOOST_CHECK_EQUAL(f_hits, 1);
        BOOST_CHECK_EQUAL(f_threw, fail_on == 1);
        BOOST_CHECK(!fres_oom.ok);
        BOOST_CHECK_EQUAL(f_calls, 0);
        BOOST_CHECK_EQUAL(f_destroy, 0);
        BOOST_CHECK_EQUAL(f_dtor, 1);
        BOOST_CHECK(f_tid == caller_tid);
    }
#endif

    // Abandoned ExternalWaitRequests have zero side effects and invalidate OneShot handle.
    ExternalOneShotHandle abandoned_handle;
    {
        auto w1 = ExternalWait::SleepFor(50ms);
        auto w2 = ExternalWait::SleepUntil(Clock::now() + 50ms);
        auto w3 = ExternalWait::OneShot(abandoned_handle, Clock::now() + 50ms);
        BOOST_CHECK(w1.Valid());
        BOOST_CHECK(w2.Valid());
        BOOST_CHECK(w3.Valid());
        BOOST_CHECK(abandoned_handle.Valid());
    }
    BOOST_CHECK(!abandoned_handle.Valid());
    BOOST_CHECK_NE(abandoned_handle.Notify(), 0);
    BOOST_CHECK_NE(abandoned_handle.Notify(CoEventValue::From(7)), 0);
}

/**
 * Mode 3: §2.1 / R4 External Context lifecycle, zero native stack proof (0 -> 64 -> 200 -> drained),
 * replaceable non-Lua bodies, rollback, factory/direct error/cancel/Destroy exception isolation.
 */
BOOST_AUTO_TEST_CASE(lifecycle_single)
{
    ConfigureScheduler(1, 1, 1);
    g_scheduler->Start(SCHE_START_OPT_SCHE_THREAD);
    BOOST_REQUIRE(g_scheduler->IsInitialized());
    const auto worker_ids = g_scheduler->GetWorkerProcesserIds();
    BOOST_REQUIRE_EQUAL(worker_ids.size(), 1u);
    const ProcesserId only_worker = worker_ids.front();

    // 1. Zero native stack proof: 0 -> 64 -> 200 suspended external tasks -> drained.
    const auto stack_before = GetStackPoolStats();
    BOOST_CHECK_EQUAL(stack_before.live, 0u);
    BOOST_CHECK_EQUAL(stack_before.borrowed, 0u);
    BOOST_CHECK_EQUAL(stack_before.pending, 0u);
    BOOST_CHECK_EQUAL(stack_before.miss_total, 0u);
    BOOST_CHECK_EQUAL(stack_before.hit_total, 0u);

    constexpr int kWave1 = 64;
    constexpr int kWave2 = 136;
    constexpr int kTotal = kWave1 + kWave2;
    std::vector<ExternalOneShotHandle> handles(kTotal);
    std::atomic<int> entered{0};
    std::atomic<int> completed{0};
    std::atomic<int> payload_ok{0};
    std::atomic<int> id_mismatch{0};

    auto submit_parked_external = [&](int idx) {
        auto expected_id = std::make_shared<std::atomic<CoroutineId>>(BBT_COROUTINE_INVALID_COROUTINE_ID);
        ExternalTaskOptions opts{};
        opts.desc = "qa_ext_park";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            if (info.destroy_reason == ExternalDestroyReason::Completed)
                completed.fetch_add(1, std::memory_order_acq_rel);
        };
        auto res = SubmitExternalTask(
            opts,
            FunctionalExternalContext(
                [&, idx, expected_id, step = 0](const ExternalResumeInput& input) mutable -> ExternalAction {
                    const auto eid = expected_id->load(std::memory_order_acquire);
                    if (eid != BBT_COROUTINE_INVALID_COROUTINE_ID && input.id != eid)
                        id_mismatch.fetch_add(1, std::memory_order_relaxed);
                    if (step == 0) {
                        ++step;
                        auto req = ExternalWait::OneShot(handles[idx]);
                        entered.fetch_add(1, std::memory_order_release);
                        return ExternalAction::Wait(std::move(req));
                    }
                    if (input.reason == ExternalResumeReason::WaitCompleted && input.payload.has_value()) {
                        int got = -1;
                        if (input.payload->Get(got) && got == idx + 1000)
                            payload_ok.fetch_add(1, std::memory_order_relaxed);
                    }
                    return ExternalAction::Complete();
                }));
        BOOST_REQUIRE(res.ok);
        expected_id->store(res.id, std::memory_order_release);
    };

    for (int i = 0; i < kWave1; ++i)
        submit_parked_external(i);
    BOOST_REQUIRE(WaitUntil([&] { return entered.load(std::memory_order_acquire) == kWave1; }));
    const auto stack_64 = GetStackPoolStats();
    BOOST_CHECK_EQUAL(stack_64.live, stack_before.live);
    BOOST_CHECK_EQUAL(stack_64.borrowed, stack_before.borrowed);
    BOOST_CHECK_EQUAL(stack_64.pending, stack_before.pending);
    BOOST_CHECK_EQUAL(stack_64.hit_total, stack_before.hit_total);
    BOOST_CHECK_EQUAL(stack_64.miss_total, stack_before.miss_total);
    BOOST_CHECK_EQUAL(stack_64.committed_usable_bytes, stack_before.committed_usable_bytes);
    BOOST_CHECK_EQUAL(stack_64.peak_borrowed, stack_before.peak_borrowed);

    for (int i = kWave1; i < kTotal; ++i)
        submit_parked_external(i);
    BOOST_REQUIRE(WaitUntil([&] { return entered.load(std::memory_order_acquire) == kTotal; }));
    const auto stack_200 = GetStackPoolStats();
    BOOST_CHECK_EQUAL(stack_200.live, stack_before.live);
    BOOST_CHECK_EQUAL(stack_200.borrowed, stack_before.borrowed);
    BOOST_CHECK_EQUAL(stack_200.pending, stack_before.pending);
    BOOST_CHECK_EQUAL(stack_200.hit_total, stack_before.hit_total);
    BOOST_CHECK_EQUAL(stack_200.miss_total, stack_before.miss_total);
    BOOST_CHECK_EQUAL(stack_200.committed_usable_bytes, stack_before.committed_usable_bytes);
    BOOST_CHECK_EQUAL(stack_200.peak_borrowed, stack_before.peak_borrowed);

    // While 200 external tasks are parked on OneShot, run Task B yielding repeatedly with stable ID.
    {
        auto cap_b = std::make_shared<CompletionCapture>();
        std::vector<CoroutineId> seen_ids;
        std::vector<ProcesserId> seen_workers;
        std::vector<ExternalResumeReason> seen_reasons;
        ExternalTaskOptions opts{};
        opts.desc = "qa_ext_yielder";
        opts.on_complete = [cap_b](const ExternalCompletionInfo& info) {
            cap_b->Record(info);
        };

        auto res_b = SubmitExternalTask(
            opts, FunctionalExternalContext([&, round = 0](const ExternalResumeInput& input) mutable -> ExternalAction {
                seen_ids.push_back(input.id);
                seen_workers.push_back(input.worker_id);
                seen_reasons.push_back(input.reason);
                if (round++ < 15)
                    return ExternalAction::Ready();
                return ExternalAction::Complete();
            }));
        BOOST_REQUIRE(res_b.ok);
        BOOST_REQUIRE(cap_b->Wait());
        BOOST_CHECK_EQUAL(cap_b->calls, 1);
        BOOST_CHECK(cap_b->last.destroy_reason == ExternalDestroyReason::Completed);
        BOOST_CHECK_EQUAL(cap_b->last.id, res_b.id);
        BOOST_CHECK_EQUAL(cap_b->last.worker_id, only_worker);
        BOOST_REQUIRE_EQUAL(seen_ids.size(), 16u);
        BOOST_CHECK(seen_reasons[0] == ExternalResumeReason::FirstRun);
        for (size_t i = 0; i < seen_ids.size(); ++i) {
            BOOST_CHECK_EQUAL(seen_ids[i], res_b.id);
            BOOST_CHECK_EQUAL(seen_workers[i], only_worker);
            if (i > 0)
                BOOST_CHECK(seen_reasons[i] == ExternalResumeReason::Yielded);
        }
    }

    // Drain all 200 parked external tasks and re-verify zero native stacks allocated.
    for (int i = 0; i < kTotal; ++i)
        BOOST_CHECK_EQUAL(handles[i].Notify(CoEventValue::From(i + 1000)), 0);
    BOOST_REQUIRE(WaitUntil([&] { return completed.load(std::memory_order_acquire) == kTotal; }));
    BOOST_CHECK_EQUAL(payload_ok.load(), kTotal);
    BOOST_CHECK_EQUAL(id_mismatch.load(), 0);
    const auto stack_drained = GetStackPoolStats();
    BOOST_CHECK_EQUAL(stack_drained.live, stack_before.live);
    BOOST_CHECK_EQUAL(stack_drained.borrowed, stack_before.borrowed);
    BOOST_CHECK_EQUAL(stack_drained.pending, stack_before.pending);
    BOOST_CHECK_EQUAL(stack_drained.hit_total, stack_before.hit_total);
    BOOST_CHECK_EQUAL(stack_drained.miss_total, stack_before.miss_total);
    BOOST_CHECK_EQUAL(stack_drained.peak_borrowed, stack_before.peak_borrowed);

    // 2. Mixed concurrent progress on same single worker: Task A (OneShot), Task B (Ready), native C++ coroutines.
    {
        ExternalOneShotHandle handle_a;
        std::atomic_bool a_armed{false};
        std::atomic<int> a_payload{0};
        auto cap_a = std::make_shared<CompletionCapture>();
        auto cap_b = std::make_shared<CompletionCapture>();
        std::atomic<int> b_yields{0};
        std::atomic<int> native_done{0};

        ExternalTaskOptions opts_a{};
        opts_a.on_complete = [cap_a](const ExternalCompletionInfo& info) {
            cap_a->Record(info);
        };
        auto res_a = SubmitExternalTask(
            opts_a,
            FunctionalExternalContext([&, step = 0](const ExternalResumeInput& input) mutable -> ExternalAction {
                if (step == 0) {
                    ++step;
                    auto req = ExternalWait::OneShot(handle_a);
                    a_armed.store(true, std::memory_order_release);
                    return ExternalAction::Wait(std::move(req));
                }
                if (input.reason == ExternalResumeReason::WaitCompleted && input.payload.has_value()) {
                    int v = 0;
                    if (input.payload->Get(v))
                        a_payload.store(v, std::memory_order_release);
                }
                return ExternalAction::Complete();
            }));
        BOOST_REQUIRE(res_a.ok);
        BOOST_REQUIRE(WaitUntil([&] { return a_armed.load(std::memory_order_acquire); }));

        ExternalTaskOptions opts_b{};
        opts_b.on_complete = [cap_b](const ExternalCompletionInfo& info) {
            cap_b->Record(info);
        };
        auto res_b =
            SubmitExternalTask(opts_b, FunctionalExternalContext([&](const ExternalResumeInput&) -> ExternalAction {
                                   if (b_yields.fetch_add(1, std::memory_order_acq_rel) < 20)
                                       return ExternalAction::Ready();
                                   return ExternalAction::Complete();
                               }));
        BOOST_REQUIRE(res_b.ok);

        for (int i = 0; i < 4; ++i) {
            bbtco [&, i]() {
                for (int r = 0; r < 5; ++r)
                    bbtco_yield;
                bbtco_sleep(10);
                if (i == 0)
                    handle_a.Notify(CoEventValue::From(777));
                native_done.fetch_add(1, std::memory_order_acq_rel);
            };
        }

        BOOST_REQUIRE(cap_a->Wait());
        BOOST_REQUIRE(cap_b->Wait());
        BOOST_REQUIRE(WaitUntil([&] { return native_done.load(std::memory_order_acquire) == 4; }));
        BOOST_CHECK_EQUAL(a_payload.load(), 777);
        BOOST_CHECK_GE(b_yields.load(), 20);
    }

    // 3. Replaceable non-Lua execution bodies via identical public API.
    {
        auto bc_res = std::make_shared<std::atomic<int>>(0);
        auto bc_destroys = std::make_shared<std::atomic<int>>(0);
        auto cap_bc = std::make_shared<CompletionCapture>();
        ExternalTaskOptions opts_bc{};
        opts_bc.on_complete = [cap_bc](const ExternalCompletionInfo& info) {
            cap_bc->Record(info);
        };
        auto sub1 = SubmitExternalTask(
            opts_bc,
            BytecodeStepperContext{
                {BytecodeStepperContext::Op::Add,
                 BytecodeStepperContext::Op::Yield,
                 BytecodeStepperContext::Op::Add,
                 BytecodeStepperContext::Op::Add,
                 BytecodeStepperContext::Op::Done},
                0,
                0,
                bc_res,
                bc_destroys});
        BOOST_REQUIRE(sub1.ok);

        auto st_sum = std::make_shared<std::atomic<int>>(0);
        auto st_destroys = std::make_shared<std::atomic<int>>(0);
        auto cap_st = std::make_shared<CompletionCapture>();
        ExternalTaskOptions opts_st{};
        opts_st.on_complete = [cap_st](const ExternalCompletionInfo& info) {
            cap_st->Record(info);
        };
        auto sub2 = SubmitExternalTaskFactory(
            opts_st, [st_sum, st_destroys]() { return StepTableContext{0, st_sum, st_destroys}; });
        BOOST_REQUIRE(sub2.ok);

        BOOST_REQUIRE(cap_bc->Wait());
        BOOST_REQUIRE(cap_st->Wait());
        BOOST_CHECK_EQUAL(bc_res->load(), 21);
        BOOST_CHECK_EQUAL(bc_destroys->load(), 1);
        BOOST_CHECK_EQUAL(st_sum->load(), 60);
        BOOST_CHECK_EQUAL(st_destroys->load(), 1);
    }

    // 4. Invalid pin rollback on caller thread (default, bogus target, released/stale pin).
    {
        const auto caller_tid = std::this_thread::get_id();
        ExternalWorkerPinToken released_tok{};
        BOOST_REQUIRE(AcquireExternalWorkerPin(only_worker, released_tok) == ExternalWorkerPinStatus::Ok);
        BOOST_REQUIRE(ReleaseExternalWorkerPin(released_tok) == ExternalWorkerPinStatus::Ok);

        const std::vector<ExternalWorkerPinToken> bad_pins = {
            ExternalWorkerPinToken{},
            ExternalWorkerPinToken{999999, 1},
            released_tok,
        };
        for (const auto& pin : bad_pins) {
            int destroy_calls = 0;
            int dtor_calls = 0;
            std::thread::id dtor_tid{};
            ExternalTaskOptions opts{};
            opts.placement = ExternalPlacement::FixedWorker;
            opts.worker_pin = pin;
            auto res = SubmitExternalTask(
                opts,
                FunctionalExternalContext(
                    [](const ExternalResumeInput&) { return ExternalAction::Complete(); },
                    [&](ExternalDestroyReason) { ++destroy_calls; },
                    [&]() {
                        ++dtor_calls;
                        dtor_tid = std::this_thread::get_id();
                    }));
            BOOST_CHECK(!res.ok);
            BOOST_CHECK_EQUAL(destroy_calls, 0);
            BOOST_CHECK_EQUAL(dtor_calls, 1);
            BOOST_CHECK(dtor_tid == caller_tid);

            int f_calls = 0;
            int f_dtor = 0;
            int f_destroy = 0;
            std::thread::id f_tid{};
            auto fres = SubmitExternalTaskFactory(opts, SimpleTrackedFactory(&f_calls, &f_dtor, &f_destroy, &f_tid));
            BOOST_CHECK(!fres.ok);
            BOOST_CHECK_EQUAL(f_calls, 0);
            BOOST_CHECK_EQUAL(f_destroy, 0);
            BOOST_CHECK_EQUAL(f_dtor, 1);
            BOOST_CHECK(f_tid == caller_tid);
        }

#if defined(__linux__)
        /*
         * 无效 FixedWorker pin（空凭证早拒与已释放旧凭证后拒）逐分配点注入 OOM，
         * 验证 Direct 与 Factory 所有失败路径均唯一析构一次且不触发 Destroy。
         */
        for (const auto& pin : {ExternalWorkerPinToken{}, released_tok}) {
            const int max_ordinal = pin.Valid() ? 6 : 2;
            for (int fail_on = 1; fail_on <= max_ordinal; ++fail_on) {
                ExternalTaskOptions opts{};
                opts.placement = ExternalPlacement::FixedWorker;
                opts.worker_pin = pin;
                opts.desc = "early_reject_oom_pin_description";

                int d_destroy = 0;
                int d_dtor = 0;
                std::thread::id d_tid{};
                bool d_threw = false;
                ExternalSubmitResult d_res{};
                int d_hits = 0;
                {
                    ScopedOomInjector oom(fail_on);
                    try {
                        d_res = SubmitExternalTask(opts, SimpleTrackedContext(&d_destroy, &d_dtor, &d_tid));
                    } catch (const std::bad_alloc&) {
                        d_threw = true;
                    }
                    d_hits = oom.Hits();
                }
                if (fail_on <= 2)
                    BOOST_CHECK_EQUAL(d_hits, 1);
                BOOST_CHECK_EQUAL(d_threw, fail_on == 1);
                BOOST_CHECK(!d_res.ok);
                BOOST_CHECK_EQUAL(d_destroy, 0);
                BOOST_CHECK_EQUAL(d_dtor, 1);
                BOOST_CHECK(d_tid == caller_tid);

                int f_calls = 0;
                int f_dtor = 0;
                int f_destroy = 0;
                std::thread::id f_tid{};
                bool f_threw = false;
                ExternalSubmitResult f_res{};
                int f_hits = 0;
                {
                    ScopedOomInjector oom(fail_on);
                    try {
                        f_res = SubmitExternalTaskFactory(
                            opts, SimpleTrackedFactory(&f_calls, &f_dtor, &f_destroy, &f_tid));
                    } catch (const std::bad_alloc&) {
                        f_threw = true;
                    }
                    f_hits = oom.Hits();
                }
                if (fail_on <= 2)
                    BOOST_CHECK_EQUAL(f_hits, 1);
                BOOST_CHECK_EQUAL(f_threw, fail_on == 1);
                BOOST_CHECK(!f_res.ok);
                BOOST_CHECK_EQUAL(f_calls, 0);
                BOOST_CHECK_EQUAL(f_destroy, 0);
                BOOST_CHECK_EQUAL(f_dtor, 1);
                BOOST_CHECK(f_tid == caller_tid);
            }
        }
#endif
    }

    // 5. SubmitExternalTaskFactory: factory exception on first run records Failed + error_exception, never calls Destroy.
    {
        auto cap = std::make_shared<CompletionCapture>();
        std::atomic<int> destroy_calls{0};
        ExternalTaskOptions opts{};
        opts.on_complete = [cap](const ExternalCompletionInfo& info) {
            cap->Record(info);
        };
        auto res = SubmitExternalTaskFactory(opts, [&]() -> FunctionalExternalContext {
            throw std::runtime_error("factory_init_boom");
            return FunctionalExternalContext(
                [](const ExternalResumeInput&) { return ExternalAction::Complete(); },
                [&](ExternalDestroyReason) { destroy_calls.fetch_add(1); });
        });
        BOOST_REQUIRE(res.ok);
        BOOST_REQUIRE(cap->Wait());
        BOOST_CHECK_EQUAL(cap->calls, 1);
        BOOST_CHECK(cap->last.destroy_reason == ExternalDestroyReason::Failed);
        BOOST_CHECK(cap->last.error_exception != nullptr);
        BOOST_CHECK_EQUAL(ExtractExceptionMessage(cap->last.error_exception), "factory_init_boom");
        BOOST_CHECK(cap->last.cleanup_exception == nullptr);
        BOOST_CHECK_EQUAL(destroy_calls.load(), 0);
        BOOST_CHECK(res.cancel_token.IsTerminal());
        BOOST_CHECK(!res.cancel_token.RequestCancel());
    }

    // 6. Cancel before first run: factory never constructed; direct calls Destroy(CancelledBeforeRun) once.
    {
        auto gate = std::make_shared<Gate>();
        auto gate_cap = std::make_shared<CompletionCapture>();
        ExternalTaskOptions gate_opts{};
        gate_opts.on_complete = [gate_cap](const ExternalCompletionInfo& info) {
            gate_cap->Record(info);
        };
        auto gate_res = SubmitExternalTask(gate_opts, FunctionalExternalContext([gate](const ExternalResumeInput&) {
                                               gate->Pass();
                                               return ExternalAction::Complete();
                                           }));
        BOOST_REQUIRE(gate_res.ok);
        BOOST_REQUIRE(gate->WaitEntered());

        // Single worker is deterministically held inside gate->Pass(). Queue factory + direct tasks and cancel them.
        std::atomic<int> factory_calls{0};
        std::atomic<int> factory_destroys{0};
        auto cap_factory_cancel = std::make_shared<CompletionCapture>();
        ExternalTaskOptions f_opts{};
        f_opts.on_complete = [cap_factory_cancel](const ExternalCompletionInfo& info) {
            cap_factory_cancel->Record(info);
        };
        auto f_res = SubmitExternalTaskFactory(f_opts, [&]() {
            factory_calls.fetch_add(1, std::memory_order_acq_rel);
            return FunctionalExternalContext(
                [](const ExternalResumeInput&) { return ExternalAction::Complete(); },
                [&](ExternalDestroyReason) { factory_destroys.fetch_add(1, std::memory_order_acq_rel); });
        });
        BOOST_REQUIRE(f_res.ok);
        BOOST_CHECK(f_res.cancel_token.RequestCancel());
        BOOST_CHECK(f_res.cancel_token.IsCancelRequested());

        std::atomic<int> direct_resumes{0};
        std::atomic<int> direct_destroys{0};
        std::atomic<ExternalDestroyReason> direct_reason{ExternalDestroyReason::Completed};
        auto cap_direct_cancel = std::make_shared<CompletionCapture>();
        ExternalTaskOptions d_opts{};
        d_opts.on_complete = [cap_direct_cancel](const ExternalCompletionInfo& info) {
            cap_direct_cancel->Record(info);
        };
        auto d_res = SubmitExternalTask(
            d_opts,
            FunctionalExternalContext(
                [&](const ExternalResumeInput&) {
                    direct_resumes.fetch_add(1, std::memory_order_acq_rel);
                    return ExternalAction::Complete();
                },
                [&](ExternalDestroyReason r) {
                    direct_destroys.fetch_add(1, std::memory_order_acq_rel);
                    direct_reason.store(r, std::memory_order_release);
                }));
        BOOST_REQUIRE(d_res.ok);
        BOOST_CHECK(d_res.cancel_token.RequestCancel());

        // Direct context cancelled before first run whose Destroy(CancelledBeforeRun) throws:
        // contract §13.1 requires cleanup exceptions from Destroy(reason) to be captured and independently recorded.
        std::atomic<int> direct_throw_destroys{0};
        auto cap_direct_cancel_throw = std::make_shared<CompletionCapture>();
        ExternalTaskOptions dt_opts{};
        dt_opts.on_complete = [cap_direct_cancel_throw](const ExternalCompletionInfo& info) {
            cap_direct_cancel_throw->Record(info);
        };
        auto dt_res = SubmitExternalTask(
            dt_opts,
            FunctionalExternalContext(
                [](const ExternalResumeInput&) { return ExternalAction::Complete(); },
                [&](ExternalDestroyReason) {
                    direct_throw_destroys.fetch_add(1, std::memory_order_acq_rel);
                    throw std::runtime_error("destroy_cancelled_before_run_boom");
                }));
        BOOST_REQUIRE(dt_res.ok);
        BOOST_CHECK(dt_res.cancel_token.RequestCancel());

        gate->Open();
        BOOST_REQUIRE(gate_cap->Wait());
        BOOST_REQUIRE(cap_factory_cancel->Wait());
        BOOST_REQUIRE(cap_direct_cancel->Wait());
        BOOST_REQUIRE(cap_direct_cancel_throw->Wait());

        BOOST_CHECK_EQUAL(cap_factory_cancel->calls, 1);
        BOOST_CHECK(cap_factory_cancel->last.destroy_reason == ExternalDestroyReason::CancelledBeforeRun);
        BOOST_CHECK_EQUAL(factory_calls.load(), 0);
        BOOST_CHECK_EQUAL(factory_destroys.load(), 0);

        BOOST_CHECK_EQUAL(cap_direct_cancel->calls, 1);
        BOOST_CHECK(cap_direct_cancel->last.destroy_reason == ExternalDestroyReason::CancelledBeforeRun);
        BOOST_CHECK_EQUAL(direct_resumes.load(), 0);
        BOOST_CHECK_EQUAL(direct_destroys.load(), 1);
        BOOST_CHECK(direct_reason.load() == ExternalDestroyReason::CancelledBeforeRun);

        BOOST_CHECK_EQUAL(cap_direct_cancel_throw->calls, 1);
        BOOST_CHECK(cap_direct_cancel_throw->last.destroy_reason == ExternalDestroyReason::CancelledBeforeRun);
        BOOST_CHECK_EQUAL(direct_throw_destroys.load(), 1);
        BOOST_CHECK(cap_direct_cancel_throw->last.cleanup_exception != nullptr);
        if (cap_direct_cancel_throw->last.cleanup_exception) {
            BOOST_CHECK_EQUAL(
                ExtractExceptionMessage(cap_direct_cancel_throw->last.cleanup_exception),
                "destroy_cancelled_before_run_boom");
        }
    }

    // 7. Fail(msg, ex), uncaught Resume exception, and Destroy exception recorded in cleanup_exception alongside error_exception.
    {
        // 7a. Explicit Fail(msg, ex) + Destroy(Failed) throwing cleanup exception.
        auto cap_fail = std::make_shared<CompletionCapture>();
        std::atomic<int> destroy_calls{0};
        std::atomic<ExternalDestroyReason> destroy_reason{ExternalDestroyReason::Completed};
        ExternalTaskOptions opts{};
        opts.on_complete = [cap_fail](const ExternalCompletionInfo& info) {
            cap_fail->Record(info);
        };

        auto res = SubmitExternalTask(
            opts,
            FunctionalExternalContext(
                [](const ExternalResumeInput&) {
                    return ExternalAction::Fail(
                        "explicit_fail_msg", std::make_exception_ptr(std::runtime_error("explicit_fail_ex")));
                },
                [&](ExternalDestroyReason r) {
                    destroy_calls.fetch_add(1, std::memory_order_acq_rel);
                    destroy_reason.store(r, std::memory_order_release);
                    throw std::runtime_error("cleanup_after_fail_boom");
                }));
        BOOST_REQUIRE(res.ok);
        BOOST_REQUIRE(cap_fail->Wait());
        BOOST_CHECK_EQUAL(cap_fail->calls, 1);
        BOOST_CHECK_EQUAL(destroy_calls.load(), 1);
        BOOST_CHECK(destroy_reason.load() == ExternalDestroyReason::Failed);
        BOOST_CHECK(cap_fail->last.destroy_reason == ExternalDestroyReason::Failed);
        BOOST_CHECK_EQUAL(cap_fail->last.error_message, "explicit_fail_msg");
        BOOST_CHECK_EQUAL(ExtractExceptionMessage(cap_fail->last.error_exception), "explicit_fail_ex");
        BOOST_CHECK_EQUAL(ExtractExceptionMessage(cap_fail->last.cleanup_exception), "cleanup_after_fail_boom");

        // 7b. Uncaught Resume exception + Destroy(Failed) throwing cleanup exception.
        auto cap_throw = std::make_shared<CompletionCapture>();
        std::atomic<int> throw_destroys{0};
        std::atomic<ExternalDestroyReason> throw_destroy_reason{ExternalDestroyReason::Completed};
        ExternalTaskOptions opts2{};
        opts2.on_complete = [cap_throw](const ExternalCompletionInfo& info) {
            cap_throw->Record(info);
        };
        auto res2 = SubmitExternalTask(
            opts2,
            FunctionalExternalContext(
                [](const ExternalResumeInput&) -> ExternalAction { throw std::runtime_error("uncaught_resume_boom"); },
                [&](ExternalDestroyReason r) {
                    throw_destroys.fetch_add(1, std::memory_order_acq_rel);
                    throw_destroy_reason.store(r, std::memory_order_release);
                    throw std::runtime_error("cleanup_after_throw_boom");
                }));
        BOOST_REQUIRE(res2.ok);
        BOOST_REQUIRE(cap_throw->Wait());
        BOOST_CHECK_EQUAL(cap_throw->Count(), 1);
        BOOST_CHECK_EQUAL(throw_destroys.load(), 1);
        BOOST_CHECK(throw_destroy_reason.load() == ExternalDestroyReason::Failed);
        BOOST_CHECK(cap_throw->last.destroy_reason == ExternalDestroyReason::Failed);
        BOOST_CHECK_EQUAL(cap_throw->last.error_message, "uncaught_resume_boom");
        BOOST_CHECK_EQUAL(ExtractExceptionMessage(cap_throw->last.error_exception), "uncaught_resume_boom");
        BOOST_CHECK_EQUAL(ExtractExceptionMessage(cap_throw->last.cleanup_exception), "cleanup_after_throw_boom");

        // 7c. Destroy(Completed) throws + on_complete throws: both isolated from worker!
        auto cap_cb_throw = std::make_shared<CompletionCapture>();
        ExternalTaskOptions opts3{};
        opts3.on_complete = [cap_cb_throw](const ExternalCompletionInfo& info) {
            cap_cb_throw->Record(info);
            throw std::runtime_error("on_complete_boom");
        };
        auto res3 = SubmitExternalTask(
            opts3,
            FunctionalExternalContext(
                [](const ExternalResumeInput&) { return ExternalAction::Complete(); },
                [](ExternalDestroyReason) { throw std::runtime_error("cleanup_on_complete_boom"); }));
        BOOST_REQUIRE(res3.ok);
        BOOST_REQUIRE(cap_cb_throw->Wait());
        BOOST_CHECK(cap_cb_throw->last.destroy_reason == ExternalDestroyReason::Completed);
        BOOST_CHECK(cap_cb_throw->last.error_exception == nullptr);
        BOOST_CHECK_EQUAL(ExtractExceptionMessage(cap_cb_throw->last.cleanup_exception), "cleanup_on_complete_boom");

        // Worker remains healthy after all exception isolation cases, and lvalue forwarding works (P2-3).
        struct CopyableContext {
            std::shared_ptr<std::atomic<int>> hits;

            ExternalAction Resume(const ExternalResumeInput&)
            {
                hits->fetch_add(1, std::memory_order_acq_rel);
                return ExternalAction::Complete();
            }

            void Destroy(ExternalDestroyReason) {}
        };

        auto lval_hits = std::make_shared<std::atomic<int>>(0);
        CopyableContext lval_ctx{lval_hits};
        auto cap_lval = std::make_shared<CompletionCapture>();
        ExternalTaskOptions opts_lval{};
        opts_lval.on_complete = [cap_lval](const ExternalCompletionInfo& info) {
            cap_lval->Record(info);
        };
        BOOST_REQUIRE(SubmitExternalTask(opts_lval, lval_ctx).ok);
        BOOST_REQUIRE(cap_lval->Wait());
        BOOST_CHECK_EQUAL(lval_hits->load(), 1);

        auto lval_factory_hits = std::make_shared<std::atomic<int>>(0);
        auto lval_factory = [lval_factory_hits]() {
            return CopyableContext{lval_factory_hits};
        };
        auto cap_lval_f = std::make_shared<CompletionCapture>();
        ExternalTaskOptions opts_lval_f{};
        opts_lval_f.on_complete = [cap_lval_f](const ExternalCompletionInfo& info) {
            cap_lval_f->Record(info);
        };
        BOOST_REQUIRE(SubmitExternalTaskFactory(opts_lval_f, lval_factory).ok);
        BOOST_REQUIRE(cap_lval_f->Wait());
        BOOST_CHECK_EQUAL(lval_factory_hits->load(), 1);
    }
}

/**
 * Mode 4: §2.2 / R1 Execution domain isolation (core APIs, Linux Hooks, fd epoch, post-misuse native health).
 */
BOOST_AUTO_TEST_CASE(domain_isolation)
{
    ConfigureScheduler(1, 1, 1);
    g_scheduler->Start(SCHE_START_OPT_SCHE_THREAD);
    BOOST_REQUIRE(g_scheduler->IsInitialized());
    BOOST_CHECK(!IsInExternalCoroutineContext());
    BOOST_CHECK(!IsOnSchedulerWorkerThread());
    const ProcesserId only_worker = g_scheduler->GetWorkerProcesserIds().front();

    // 1. Check domain isolation inside factory init, Resume, Destroy, and on_complete (P1-1),
    //    plus UnregisterProcesserDriver from external domain -> SelfDetach (P2-2).
    ProcesserDriverToken drv_tok{};
    BOOST_REQUIRE(
        g_scheduler->RegisterProcesserDriver(only_worker, std::make_shared<MinimalDriver>(), drv_tok)
        == ProcesserDriverStatus::Ok);
    ProcesserDriverStatus resume_unreg_status = ProcesserDriverStatus::Ok;
    ProcesserDriverStatus complete_unreg_status = ProcesserDriverStatus::Ok;

    DomainMisuseReport init_report{};
    DomainMisuseReport resume_report{};
    DomainMisuseReport destroy_report{};
    DomainMisuseReport complete_report{};
    auto cap = std::make_shared<CompletionCapture>();
    ExternalTaskOptions opts{};
    opts.on_complete = [&, cap](const ExternalCompletionInfo& info) {
        complete_report = RunDomainMisuseChecks();
        complete_unreg_status = g_scheduler->UnregisterProcesserDriver(drv_tok);
        cap->Record(info);
    };

    auto res = SubmitExternalTaskFactory(opts, [&]() {
        init_report = RunDomainMisuseChecks();
        return FunctionalExternalContext(
            [&](const ExternalResumeInput&) {
                resume_report = RunDomainMisuseChecks();
                resume_unreg_status = g_scheduler->UnregisterProcesserDriver(drv_tok);
                return ExternalAction::Complete();
            },
            [&](ExternalDestroyReason) { destroy_report = RunDomainMisuseChecks(); });
    });
    BOOST_REQUIRE(res.ok);
    BOOST_REQUIRE(cap->Wait());
    BOOST_CHECK(cap->last.destroy_reason == ExternalDestroyReason::Completed);
    BOOST_CHECK(resume_unreg_status == ProcesserDriverStatus::SelfDetach);
    BOOST_CHECK(complete_unreg_status == ProcesserDriverStatus::SelfDetach);
    BOOST_REQUIRE(g_scheduler->UnregisterProcesserDriver(drv_tok) == ProcesserDriverStatus::Ok);

    AssertDomainMisuseReport(init_report);
    AssertDomainMisuseReport(resume_report);
    AssertDomainMisuseReport(destroy_report);
    AssertDomainMisuseReport(complete_report);

#if defined(__linux__)
    // 2. Linux Hook isolation inside external slice: all blocking hooked syscalls fail immediately without blocking.
    int sp[2] = {-1, -1};
    BOOST_REQUIRE_EQUAL(::socketpair(AF_UNIX, SOCK_STREAM, 0, sp), 0);
    int close_target_sp[2] = {-1, -1};
    BOOST_REQUIRE_EQUAL(::socketpair(AF_UNIX, SOCK_STREAM, 0, close_target_sp), 0);
    int connect_sock = ::socket(AF_UNIX, SOCK_STREAM, 0);
    BOOST_REQUIRE_GE(connect_sock, 0);

    struct HookCheckResult {
        ssize_t read_ret{0};
        int read_err{0};
        ssize_t write_ret{0};
        int write_err{0};
        int poll_ret{0};
        int poll_err{0};
        int select_ret{0};
        int select_err{0};
        unsigned int sleep_ret{0};
        int sleep_err{0};
        int usleep_ret{0};
        int usleep_err{0};
        int nanosleep_ret{0};
        int nanosleep_err{0};
        int clock_nanosleep_ret{0};
        int connect_ret{0};
        int connect_err{0};
        ssize_t send_ret{0};
        int send_err{0};
        ssize_t recv_ret{0};
        int recv_err{0};
        int gai_ret{0};
        bool ghbn_is_null{false};
        int ghbn_herr{0};
        int close_ret{-1};
        long long elapsed_ms{999999};
    } hook_res{};

    auto hook_cap = std::make_shared<CompletionCapture>();
    ExternalTaskOptions hook_opts{};
    hook_opts.on_complete = [hook_cap](const ExternalCompletionInfo& info) {
        hook_cap->Record(info);
    };

    auto hsub = SubmitExternalTask(
        hook_opts, FunctionalExternalContext([&](const ExternalResumeInput&) -> ExternalAction {
            const auto t0 = Clock::now();
            char buf = 0;

            errno = 0;
            hook_res.read_ret = ::read(sp[0], &buf, 1);
            hook_res.read_err = errno;

            errno = 0;
            hook_res.write_ret = ::write(sp[1], "a", 1);
            hook_res.write_err = errno;

            struct pollfd pfd{};
            pfd.fd = sp[0];
            pfd.events = POLLIN;
            errno = 0;
            hook_res.poll_ret = ::poll(&pfd, 1, 5000);
            hook_res.poll_err = errno;

            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(sp[0], &rfds);
            struct timeval tv{5, 0};
            errno = 0;
            hook_res.select_ret = ::select(sp[0] + 1, &rfds, nullptr, nullptr, &tv);
            hook_res.select_err = errno;

            errno = 0;
            hook_res.sleep_ret = ::sleep(5);
            hook_res.sleep_err = errno;

            errno = 0;
            hook_res.usleep_ret = ::usleep(500000);
            hook_res.usleep_err = errno;

            struct timespec ts{5, 0};
            errno = 0;
            hook_res.nanosleep_ret = ::nanosleep(&ts, nullptr);
            hook_res.nanosleep_err = errno;

            hook_res.clock_nanosleep_ret = ::clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, nullptr);

            struct sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            std::strncpy(addr.sun_path, "/tmp/bbt_nonexistent_ext_test.sock", sizeof(addr.sun_path) - 1);
            errno = 0;
            hook_res.connect_ret = ::connect(connect_sock, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
            hook_res.connect_err = errno;

            errno = 0;
            hook_res.send_ret = ::send(sp[1], "b", 1, 0);
            hook_res.send_err = errno;

            errno = 0;
            hook_res.recv_ret = ::recv(sp[0], &buf, 1, 0);
            hook_res.recv_err = errno;

            struct addrinfo* ai = nullptr;
            hook_res.gai_ret = ::getaddrinfo("localhost", "80", nullptr, &ai);
            if (ai)
                ::freeaddrinfo(ai);

            h_errno = 0;
            struct hostent* he = ::gethostbyname("localhost");
            hook_res.ghbn_is_null = (he == nullptr);
            hook_res.ghbn_herr = h_errno;

            hook_res.close_ret = ::close(close_target_sp[0]);
            hook_res.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
            return ExternalAction::Complete();
        }));
    BOOST_REQUIRE(hsub.ok);
    BOOST_REQUIRE(hook_cap->Wait());

    BOOST_CHECK_LT(hook_res.elapsed_ms, 500);
    BOOST_CHECK_EQUAL(hook_res.read_ret, -1);
    BOOST_CHECK_EQUAL(hook_res.read_err, EOPNOTSUPP);
    BOOST_CHECK_EQUAL(hook_res.write_ret, -1);
    BOOST_CHECK_EQUAL(hook_res.write_err, EOPNOTSUPP);
    BOOST_CHECK_EQUAL(hook_res.poll_ret, -1);
    BOOST_CHECK_EQUAL(hook_res.poll_err, EOPNOTSUPP);
    BOOST_CHECK_EQUAL(hook_res.select_ret, -1);
    BOOST_CHECK_EQUAL(hook_res.select_err, EOPNOTSUPP);
    BOOST_CHECK_EQUAL(hook_res.sleep_ret, 5u);
    BOOST_CHECK_EQUAL(hook_res.sleep_err, EOPNOTSUPP);
    BOOST_CHECK_EQUAL(hook_res.usleep_ret, -1);
    BOOST_CHECK_EQUAL(hook_res.usleep_err, EOPNOTSUPP);
    BOOST_CHECK_EQUAL(hook_res.nanosleep_ret, -1);
    BOOST_CHECK_EQUAL(hook_res.nanosleep_err, EOPNOTSUPP);
    BOOST_CHECK_EQUAL(hook_res.clock_nanosleep_ret, EOPNOTSUPP);
    BOOST_CHECK_EQUAL(hook_res.connect_ret, -1);
    BOOST_CHECK_EQUAL(hook_res.connect_err, EOPNOTSUPP);
    BOOST_CHECK_EQUAL(hook_res.send_ret, -1);
    BOOST_CHECK_EQUAL(hook_res.send_err, EOPNOTSUPP);
    BOOST_CHECK_EQUAL(hook_res.recv_ret, -1);
    BOOST_CHECK_EQUAL(hook_res.recv_err, EOPNOTSUPP);
    BOOST_CHECK_EQUAL(hook_res.gai_ret, EAI_FAIL);
    BOOST_CHECK(hook_res.ghbn_is_null);
    BOOST_CHECK_EQUAL(hook_res.ghbn_herr, NO_RECOVERY);
    BOOST_CHECK_EQUAL(hook_res.close_ret, 0);
    BOOST_CHECK_EQUAL(::fcntl(close_target_sp[0], F_GETFD), -1);
    BOOST_CHECK_EQUAL(errno, EBADF);

    ::close(close_target_sp[1]);
    ::close(connect_sock);
    ::close(sp[0]);
    ::close(sp[1]);

    // 3. close() inside external slice preserves fd epoch semantics and wakes a parked native reader with EBADF.
    {
        int ep_sp[2] = {-1, -1};
        BOOST_REQUIRE_EQUAL(::socketpair(AF_UNIX, SOCK_STREAM, 0, ep_sp), 0);
        std::atomic<ssize_t> native_read_ret{99};
        std::atomic<int> native_read_err{0};
        bbt::core::thread::CountDownLatch native_done{1};

        bbtco [&, fd = ep_sp[0]]() {
            char c = 0;
            errno = 0;
            const ssize_t n = ::read(fd, &c, 1);
            native_read_err.store(errno, std::memory_order_release);
            native_read_ret.store(n, std::memory_order_release);
            native_done.Down();
        };
        BOOST_REQUIRE(WaitUntil([&] { return CoPollEvent::FdWaiterCount(ep_sp[0]) > 0; }));

        std::atomic<int> ext_close_rc{-1};
        auto ext_close_cap = std::make_shared<CompletionCapture>();
        ExternalTaskOptions c_opts{};
        c_opts.on_complete = [ext_close_cap](const ExternalCompletionInfo& info) {
            ext_close_cap->Record(info);
        };
        BOOST_REQUIRE(
            SubmitExternalTask(c_opts, FunctionalExternalContext([&, fd = ep_sp[0]](const ExternalResumeInput&) {
                                   ext_close_rc.store(::close(fd), std::memory_order_release);
                                   return ExternalAction::Complete();
                               }))
                .ok);

        BOOST_REQUIRE(ext_close_cap->Wait());
        BOOST_REQUIRE_EQUAL(native_done.WaitTimeout(5000), 0);
        BOOST_CHECK_EQUAL(ext_close_rc.load(), 0);
        BOOST_CHECK_EQUAL(native_read_ret.load(), -1);
        BOOST_CHECK_EQUAL(native_read_err.load(), EBADF);
        ::close(ep_sp[1]);
    }
#endif

    // 4. Immediately after external misuse attempts, native C++ coroutines on the same worker work normally.
    {
        std::atomic_bool ctx_ok{false};
        std::atomic_bool native_in_ext_ctx{true};
        std::atomic_bool native_on_worker_thread{false};
        std::atomic<int> sleep_rc{-1};
        std::atomic<int> io_ok{0};
        std::atomic<int> mtx_sum{0};
        std::atomic<WaitStatus> sig_st{WaitStatus::InvalidContext};
        std::atomic<int> chan_val{0};
        std::atomic<int> sel_idx{-1};
        std::atomic<int> sel_val{0};
        bbt::core::thread::CountDownLatch all_done{1};

        bbtco [&]() {
            bool req_ok = true;
            try {
                RequireCoroutineContext();
            } catch (...) {
                req_ok = false;
            }
            ctx_ok.store(
                GetLocalCoroutineId() != 0 && GetLocalCoroutineStackSize() > 0 && IsInCoroutineContext() && req_ok,
                std::memory_order_release);
            native_in_ext_ctx.store(IsInExternalCoroutineContext(), std::memory_order_release);
            native_on_worker_thread.store(IsOnSchedulerWorkerThread(), std::memory_order_release);
            sleep_rc.store(bbtco_sleep(15), std::memory_order_release);

#if defined(__linux__)
            int nsp[2] = {-1, -1};
            if (::socketpair(AF_UNIX, SOCK_STREAM, 0, nsp) == 0) {
                bbt::core::thread::CountDownLatch io_latch{1};
                bbtco [fd = nsp[1], &io_latch]() {
                    const char msg[] = "OK";
                    (void)::write(fd, msg, 2);
                    io_latch.Down();
                };
                char rbuf[3] = {};
                const ssize_t n = ::read(nsp[0], rbuf, 2);
                io_latch.WaitTimeout(3000);
                if (n == 2 && rbuf[0] == 'O' && rbuf[1] == 'K')
                    io_ok.store(1, std::memory_order_release);
                ::close(nsp[0]);
                ::close(nsp[1]);
            }
#else
            io_ok.store(1, std::memory_order_release);
#endif

            auto mtx = sync::CoMutex::Create();
            bbt::core::thread::CountDownLatch mtx_latch{2};
            for (int i = 0; i < 2; ++i) {
                bbtco [mtx, &mtx_sum, &mtx_latch]() {
                    mtx->Lock();
                    bbtco_sleep(5);
                    mtx_sum.fetch_add(1, std::memory_order_acq_rel);
                    mtx->UnLock();
                    mtx_latch.Down();
                };
            }
            while (mtx_latch.WaitTimeout(0) != 0)
                bbtco_sleep(2);

            auto sig = sync::CoSignal::Create();
            bbtco [sig]() {
                bbtco_sleep(5);
                sig->Notify();
            };
            sig_st.store(sig->Wait(WaitOptions{}), std::memory_order_release);

            auto ch = sync::Chan<int, 2>::Create();
            bbtco [ch]() {
                bbtco_sleep(5);
                ch->Write(1234);
            };
            int v = 0;
            if (ch->Read(v) == 0)
                chan_val.store(v, std::memory_order_release);

            auto sel_ch = sync::Chan<int, 2>::Create();
            bbtco [sel_ch]() {
                bbtco_sleep(5);
                sel_ch->Write(5678);
            };
            int sv = 0;
            int idx = sync::CoSelect().CaseRead(sel_ch, sv).Run();
            sel_idx.store(idx, std::memory_order_release);
            sel_val.store(sv, std::memory_order_release);

            all_done.Down();
        };

        BOOST_REQUIRE_EQUAL(all_done.WaitTimeout(10000), 0);
        BOOST_CHECK(ctx_ok.load());
        BOOST_CHECK(!native_in_ext_ctx.load());
        BOOST_CHECK(native_on_worker_thread.load());
        BOOST_CHECK_EQUAL(sleep_rc.load(), 0);
        BOOST_CHECK_EQUAL(io_ok.load(), 1);
        BOOST_CHECK_EQUAL(mtx_sum.load(), 2);
        BOOST_CHECK(sig_st.load() == WaitStatus::Completed);
        BOOST_CHECK_EQUAL(chan_val.load(), 1234);
        BOOST_CHECK_EQUAL(sel_idx.load(), 0);
        BOOST_CHECK_EQUAL(sel_val.load(), 5678);
    }
}

/**
 * Mode 5: §2.3 / R5 FixedWorker pin management, strict OS thread affinity under active work stealing.
 */
BOOST_AUTO_TEST_CASE(fixed_worker_steal)
{
    ConfigureScheduler(4, 4, 4);
    g_scheduler->Start(SCHE_START_OPT_SCHE_THREAD);
    const auto ids = g_scheduler->GetWorkerProcesserIds();
    BOOST_REQUIRE_EQUAL(ids.size(), 4u);
    const ProcesserId w0 = ids[0];
    const ProcesserId w1 = ids[1];

    // 1. Pin API: invalid target, multiple pins on same worker, stale/double-release rejection.
    {
        ExternalWorkerPinToken bad_tok{123, 456};
        BOOST_CHECK(AcquireExternalWorkerPin(999999, bad_tok) == ExternalWorkerPinStatus::InvalidTarget);
        BOOST_CHECK_EQUAL(bad_tok.worker_id, 123u);
        BOOST_CHECK_EQUAL(bad_tok.generation, 456u);
        BOOST_CHECK(
            AcquireExternalWorkerPin(BBT_COROUTINE_INVALID_PROCESSER_ID, bad_tok)
            == ExternalWorkerPinStatus::InvalidTarget);

        ExternalWorkerPinToken tok1{}, tok2{};
        BOOST_REQUIRE(AcquireExternalWorkerPin(w0, tok1) == ExternalWorkerPinStatus::Ok);
        BOOST_REQUIRE(AcquireExternalWorkerPin(w0, tok2) == ExternalWorkerPinStatus::Ok);
        BOOST_CHECK(tok1.Valid());
        BOOST_CHECK(tok2.Valid());
        BOOST_CHECK_NE(tok1.generation, tok2.generation);
        BOOST_CHECK_EQUAL(GetExternalWorkerPinCount(w0), 2u);

        BOOST_CHECK(ReleaseExternalWorkerPin(ExternalWorkerPinToken{}) == ExternalWorkerPinStatus::StaleToken);
        BOOST_CHECK(
            ReleaseExternalWorkerPin(ExternalWorkerPinToken{w0, 999999999ULL}) == ExternalWorkerPinStatus::StaleToken);

        BOOST_CHECK(ReleaseExternalWorkerPin(tok1) == ExternalWorkerPinStatus::Ok);
        BOOST_CHECK_EQUAL(GetExternalWorkerPinCount(w0), 1u);
        BOOST_CHECK(ReleaseExternalWorkerPin(tok1) == ExternalWorkerPinStatus::StaleToken);
        BOOST_CHECK(ReleaseExternalWorkerPin(tok2) == ExternalWorkerPinStatus::Ok);
        BOOST_CHECK_EQUAL(GetExternalWorkerPinCount(w0), 0u);
        BOOST_CHECK(ReleaseExternalWorkerPin(tok2) == ExternalWorkerPinStatus::StaleToken);
    }

    // 2. Acquire pin on w0 and capture its exact OS thread ID.
    ExternalWorkerPinToken pin_w0{};
    BOOST_REQUIRE(AcquireExternalWorkerPin(w0, pin_w0) == ExternalWorkerPinStatus::Ok);

    std::thread::id w0_tid{};
    ProcesserId probe_worker_id = BBT_COROUTINE_INVALID_PROCESSER_ID;
    {
        auto probe_cap = std::make_shared<CompletionCapture>();
        ExternalTaskOptions opts{};
        opts.placement = ExternalPlacement::FixedWorker;
        opts.worker_pin = pin_w0;
        opts.on_complete = [probe_cap](const ExternalCompletionInfo& info) {
            probe_cap->Record(info);
        };
        auto res = SubmitExternalTask(opts, FunctionalExternalContext([&](const ExternalResumeInput& input) {
                                          probe_worker_id = input.worker_id;
                                          w0_tid = std::this_thread::get_id();
                                          return ExternalAction::Complete();
                                      }));
        BOOST_REQUIRE(res.ok);
        BOOST_REQUIRE(probe_cap->Wait());
        BOOST_CHECK_EQUAL(probe_worker_id, w0);
        BOOST_CHECK(probe_cap->callback_tid == w0_tid);
    }

    // 3. Deterministic work-stealing past a pinned prefix + strict FixedWorker OS thread affinity.
    // Hold w0 in an external gate slice while queueing 8 FixedWorker tasks (pinned prefix) +
    // 32 migratable native tasks on w0. While w0 is held, w1/w2/w3 MUST steal the 32 unpinned
    // tasks past the 8 pinned tasks via TakeMigratable without stealing a single FixedWorker task!
    constexpr int kFixedTasks = 8;
    constexpr int kStealTasks = 32;
    std::atomic<int> affinity_violations{0};
    std::atomic<int> fixed_started{0};
    std::atomic<int> fixed_done{0};
    std::atomic<int> steal_done{0};
    std::atomic<int> stolen_to_other_worker{0};
    std::vector<ExternalOneShotHandle> cross_thread_handles(kFixedTasks);
    std::vector<ExternalOneShotHandle> cross_worker_handles(kFixedTasks);
    std::atomic<int> waiting_cross_thread{0};
    std::atomic<int> waiting_cross_worker{0};

    auto hold_w0_gate = std::make_shared<Gate>();
    auto hold_cap = std::make_shared<CompletionCapture>();
    {
        ExternalTaskOptions hold_opts{};
        hold_opts.placement = ExternalPlacement::FixedWorker;
        hold_opts.worker_pin = pin_w0;
        hold_opts.on_complete = [hold_cap](const ExternalCompletionInfo& info) {
            hold_cap->Record(info);
        };
        BOOST_REQUIRE(
            SubmitExternalTask(hold_opts, FunctionalExternalContext([hold_w0_gate](const ExternalResumeInput&) {
                                   hold_w0_gate->Pass();
                                   return ExternalAction::Complete();
                               }))
                .ok);
    }
    BOOST_REQUIRE(hold_w0_gate->WaitEntered());

    // Enqueue 8 FixedWorker tasks FIRST so they occupy the head (pinned prefix) of w0's CFS queue.
    for (int i = 0; i < kFixedTasks; ++i) {
        ExternalTaskOptions opts{};
        opts.placement = ExternalPlacement::FixedWorker;
        opts.worker_pin = pin_w0;
        opts.desc = "qa_fixed_affinity";
        opts.on_complete = [&, w0, w0_tid](const ExternalCompletionInfo& info) {
            if (std::this_thread::get_id() != w0_tid || info.worker_id != w0
                || info.destroy_reason != ExternalDestroyReason::Completed)
                affinity_violations.fetch_add(1, std::memory_order_relaxed);
            fixed_done.fetch_add(1, std::memory_order_acq_rel);
        };

        auto res = SubmitExternalTaskFactory(opts, [&, i, w0, w0_tid]() {
            fixed_started.fetch_add(1, std::memory_order_acq_rel);
            if (std::this_thread::get_id() != w0_tid)
                affinity_violations.fetch_add(1, std::memory_order_relaxed);
            return FunctionalExternalContext(
                [&, i, w0, w0_tid, stage = 0, yields = 0](const ExternalResumeInput& input) mutable -> ExternalAction {
                    if (std::this_thread::get_id() != w0_tid || input.worker_id != w0)
                        affinity_violations.fetch_add(1, std::memory_order_relaxed);
                    if (stage == 0) {
                        if (++yields < 25)
                            return ExternalAction::Ready();
                        stage = 1;
                        auto req = ExternalWait::OneShot(cross_thread_handles[i]);
                        waiting_cross_thread.fetch_add(1, std::memory_order_release);
                        return ExternalAction::Wait(std::move(req));
                    }
                    if (stage == 1) {
                        stage = 2;
                        auto req = ExternalWait::OneShot(cross_worker_handles[i]);
                        waiting_cross_worker.fetch_add(1, std::memory_order_release);
                        return ExternalAction::Wait(std::move(req));
                    }
                    if (stage == 2) {
                        stage = 3;
                        return ExternalAction::Wait(ExternalWait::SleepFor(5ms));
                    }
                    return ExternalAction::Complete();
                },
                [&, w0_tid](ExternalDestroyReason r) {
                    if (std::this_thread::get_id() != w0_tid || r != ExternalDestroyReason::Completed)
                        affinity_violations.fetch_add(1, std::memory_order_relaxed);
                });
        });
        BOOST_REQUIRE(res.ok);
    }

    // Now enqueue 32 migratable tasks directly onto w0 behind the 8 pinned FixedWorker tasks.
    for (int i = 0; i < kStealTasks; ++i) {
        g_scheduler->RegistCoroutineTaskOn(w0, [&]() {
            if (auto p = Processer::TryGetLocalProcesser()) {
                if (p->GetId() != w0)
                    stolen_to_other_worker.fetch_add(1, std::memory_order_relaxed);
            }
            steal_done.fetch_add(1, std::memory_order_acq_rel);
        });
    }

    // While w0 is STILL held in hold_w0_gate, w1/w2/w3 must steal ALL 32 unpinned tasks past the 8 pinned tasks!
    BOOST_REQUIRE(WaitUntil([&] { return steal_done.load(std::memory_order_acquire) == kStealTasks; }, 5000ms));
    BOOST_CHECK_EQUAL(stolen_to_other_worker.load(), kStealTasks);
    BOOST_CHECK_EQUAL(fixed_started.load(), 0);
    const auto stats_during_hold = GetSchedulerStats();
    BOOST_CHECK_GE(stats_during_hold.steal_in_total, static_cast<uint64_t>(kStealTasks));

    // Release w0 so all 8 FixedWorker tasks execute on w0 across yields, cross-thread/worker OneShots, sleep, Destroy.
    hold_w0_gate->Open();
    BOOST_REQUIRE(hold_cap->Wait());

    // Wake round 1 from a brand-new external OS thread (definitely not w0).
    BOOST_REQUIRE(
        WaitUntil([&] { return waiting_cross_thread.load(std::memory_order_acquire) == kFixedTasks; }, 10000ms));
    std::atomic<int> ext_notify_ok{0};
    std::thread external_notifier([&]() {
        for (int i = 0; i < kFixedTasks; ++i) {
            if (cross_thread_handles[i].Notify(CoEventValue::From(i)) == 0)
                ext_notify_ok.fetch_add(1, std::memory_order_relaxed);
        }
    });
    external_notifier.join();
    BOOST_CHECK_EQUAL(ext_notify_ok.load(), kFixedTasks);

    // Wake round 2 from a native coroutine targeted to w1 (another worker).
    BOOST_REQUIRE(
        WaitUntil([&] { return waiting_cross_worker.load(std::memory_order_acquire) == kFixedTasks; }, 10000ms));
    bbt::core::thread::CountDownLatch notifier_done{1};
    g_scheduler->RegistCoroutineTaskOn(w1, [&]() {
        for (int i = 0; i < kFixedTasks; ++i)
            cross_worker_handles[i].Notify(CoEventValue::From(100 + i));
        notifier_done.Down();
    });
    BOOST_REQUIRE_EQUAL(notifier_done.WaitTimeout(5000), 0);

    BOOST_REQUIRE(WaitUntil([&] { return fixed_done.load(std::memory_order_acquire) == kFixedTasks; }, 10000ms));
    BOOST_CHECK_EQUAL(affinity_violations.load(), 0);

    // Cross-worker UnregisterProcesserDriver from an external slice (w0 detaching w1's driver) must return SelfDetach.
    {
        ProcesserDriverToken drv_w1{};
        BOOST_REQUIRE(
            g_scheduler->RegisterProcesserDriver(w1, std::make_shared<MinimalDriver>(), drv_w1)
            == ProcesserDriverStatus::Ok);
        ProcesserDriverStatus cross_unreg_status = ProcesserDriverStatus::Ok;
        auto unreg_cap = std::make_shared<CompletionCapture>();
        ExternalTaskOptions opts{};
        opts.placement = ExternalPlacement::FixedWorker;
        opts.worker_pin = pin_w0;
        opts.on_complete = [unreg_cap](const ExternalCompletionInfo& info) {
            unreg_cap->Record(info);
        };
        BOOST_REQUIRE(SubmitExternalTask(opts, FunctionalExternalContext([&](const ExternalResumeInput&) {
                                             cross_unreg_status = g_scheduler->UnregisterProcesserDriver(drv_w1);
                                             return ExternalAction::Complete();
                                         }))
                          .ok);
        BOOST_REQUIRE(unreg_cap->Wait());
        BOOST_CHECK(cross_unreg_status == ProcesserDriverStatus::SelfDetach);
        BOOST_CHECK(g_scheduler->UnregisterProcesserDriver(drv_w1) == ProcesserDriverStatus::Ok);
    }

    BOOST_CHECK(ReleaseExternalWorkerPin(pin_w0) == ExternalWorkerPinStatus::Ok);
    BOOST_REQUIRE(WaitUntil([&] { return GetExternalWorkerPinCount(w0) == 0; }));
}

/**
 * Mode 6: §2.3 / R5 Shrink competition (ExternalPin vs DriverBound vs inflight task drain vs retiring target).
 */
BOOST_AUTO_TEST_CASE(shrink_competition)
{
    ConfigureScheduler(3, 1, 4);
    g_bbt_coroutine_config->m_cfg_processer_scale_interval_ms = 5000;
    g_bbt_coroutine_config->m_cfg_processer_scale_down_samples = 10;
    g_scheduler->Start(SCHE_START_OPT_SCHE_THREAD);

    auto ids = g_scheduler->GetWorkerProcesserIds();
    BOOST_REQUIRE_EQUAL(ids.size(), 3u);
    const ProcesserId w0 = ids[0];
    const ProcesserId w1 = ids[1];
    const ProcesserId w2 = ids[2];

    // 1. Pin all 3 workers; shrink returns Busy + ExternalPin and preserves target/mode.
    ExternalWorkerPinToken tok0{}, tok1{}, tok2{};
    BOOST_REQUIRE(AcquireExternalWorkerPin(w0, tok0) == ExternalWorkerPinStatus::Ok);
    BOOST_REQUIRE(AcquireExternalWorkerPin(w1, tok1) == ExternalWorkerPinStatus::Ok);
    BOOST_REQUIRE(AcquireExternalWorkerPin(w2, tok2) == ExternalWorkerPinStatus::Ok);
    BOOST_REQUIRE(g_scheduler->SetProcesserAutoScale(true) == ProcesserResizeResult::Ok);
    BOOST_CHECK(g_scheduler->GetProcesserScalingMode() == ProcesserScalingMode::Auto);

    BOOST_CHECK(g_scheduler->SetProcesserNum(2) == ProcesserResizeResult::Busy);
    BOOST_CHECK(GetLastShrinkRestriction() == ExternalShrinkRestriction::ExternalPin);
    BOOST_CHECK_EQUAL(g_scheduler->GetProcesserNum(), 3u);
    BOOST_CHECK_EQUAL(g_scheduler->GetProcesserTargetNum(), 3u);
    BOOST_CHECK(g_scheduler->GetProcesserScalingMode() == ProcesserScalingMode::Auto);

    // 2. Release w2; shrinking to 1 still blocked by w0/w1 pins; shrinking to 2 retires w2!
    BOOST_REQUIRE(ReleaseExternalWorkerPin(tok2) == ExternalWorkerPinStatus::Ok);
    BOOST_CHECK(g_scheduler->SetProcesserNum(1) == ProcesserResizeResult::Busy);
    BOOST_CHECK(GetLastShrinkRestriction() == ExternalShrinkRestriction::ExternalPin);
    BOOST_CHECK_EQUAL(g_scheduler->GetProcesserNum(), 3u);

    // Occupy w2 with a gated native task so w2 stays in Retiring state while we test acquiring a pin on it.
    auto retire_gate = std::make_shared<Gate>();
    bbt::core::thread::CountDownLatch retire_task_done{1};
    g_scheduler->RegistCoroutineTaskOn(w2, [retire_gate, &retire_task_done]() {
        retire_gate->Pass();
        retire_task_done.Down();
    });
    BOOST_REQUIRE(retire_gate->WaitEntered());

    BOOST_CHECK(g_scheduler->SetProcesserNum(2) == ProcesserResizeResult::Pending);
    BOOST_CHECK(GetLastShrinkRestriction() == ExternalShrinkRestriction::None);
    BOOST_CHECK_EQUAL(g_scheduler->GetProcesserNum(), 2u);
    BOOST_CHECK_EQUAL(g_scheduler->GetProcesserRetiringNum(), 1u);

    // Acquiring pin on retiring w2 must specifically report TargetRetiring (P2-1).
    ExternalWorkerPinToken retire_tok{};
    const auto retiring_pin_st = AcquireExternalWorkerPin(w2, retire_tok);
    BOOST_CHECK(retiring_pin_st == ExternalWorkerPinStatus::TargetRetiring);
    BOOST_CHECK(!retire_tok.Valid());

    retire_gate->Open();
    BOOST_REQUIRE_EQUAL(retire_task_done.WaitTimeout(5000), 0);
    BOOST_REQUIRE(WaitUntil([&] {
        return g_scheduler->GetProcesserRetiringNum() == 0 && g_scheduler->GetProcesserExitedUnjoinedNum() == 0;
    }));

    // Acquiring pin on already-reaped w2 reports InvalidTarget.
    const auto retired_pin_st = AcquireExternalWorkerPin(w2, retire_tok);
    BOOST_CHECK(retired_pin_st == ExternalWorkerPinStatus::InvalidTarget);

    // 3. In-flight fixed task on w1 keeps w1 unshrinkable even after ReleaseExternalWorkerPin(tok1) until drained!
    ExternalOneShotHandle drain_handle;
    std::atomic_bool drain_armed{false};
    auto drain_cap = std::make_shared<CompletionCapture>();
    ExternalTaskOptions drain_opts{};
    drain_opts.placement = ExternalPlacement::FixedWorker;
    drain_opts.worker_pin = tok1;
    drain_opts.on_complete = [drain_cap](const ExternalCompletionInfo& info) {
        drain_cap->Record(info);
    };
    auto drain_sub = SubmitExternalTask(
        drain_opts, FunctionalExternalContext([&, step = 0](const ExternalResumeInput&) mutable -> ExternalAction {
            if (step == 0) {
                ++step;
                auto req = ExternalWait::OneShot(drain_handle);
                drain_armed.store(true, std::memory_order_release);
                return ExternalAction::Wait(std::move(req));
            }
            return ExternalAction::Complete();
        }));
    BOOST_REQUIRE(drain_sub.ok);
    BOOST_REQUIRE(WaitUntil([&] { return drain_armed.load(std::memory_order_acquire); }));

    // Release tok1 while fixed task is parked: pin seals against new submissions, count remains 1, shrink still Busy.
    BOOST_REQUIRE(ReleaseExternalWorkerPin(tok1) == ExternalWorkerPinStatus::Ok);
    BOOST_CHECK_EQUAL(GetExternalWorkerPinCount(w1), 1u);
    auto sealed_sub = SubmitExternalTask(
        drain_opts, FunctionalExternalContext([](const ExternalResumeInput&) { return ExternalAction::Complete(); }));
    BOOST_CHECK(!sealed_sub.ok);
    BOOST_CHECK(g_scheduler->SetProcesserNum(1) == ProcesserResizeResult::Busy);
    BOOST_CHECK(GetLastShrinkRestriction() == ExternalShrinkRestriction::ExternalPin);

    // Wake and drain the fixed task on w1 -> pin count drops to 0 -> shrink to 1 succeeds!
    BOOST_CHECK_EQUAL(drain_handle.Notify(), 0);
    BOOST_REQUIRE(drain_cap->Wait());
    BOOST_REQUIRE(WaitUntil([&] { return GetExternalWorkerPinCount(w1) == 0; }));
    BOOST_CHECK(g_scheduler->SetProcesserNum(1) == ProcesserResizeResult::Pending);
    BOOST_CHECK(GetLastShrinkRestriction() == ExternalShrinkRestriction::None);
    BOOST_REQUIRE(WaitUntil([&] {
        return g_scheduler->GetProcesserNum() == 1 && g_scheduler->GetProcesserRetiringNum() == 0
               && g_scheduler->GetProcesserExitedUnjoinedNum() == 0;
    }));

    // 4. Driver-bound shrink STILL returns DriverBound AND GetLastShrinkRestriction() == DriverBound.
    BOOST_REQUIRE(g_scheduler->SetProcesserNum(2) == ProcesserResizeResult::Ok);
    auto two_ids = g_scheduler->GetWorkerProcesserIds();
    BOOST_REQUIRE_EQUAL(two_ids.size(), 2u);
    const ProcesserId w_new = (two_ids[0] == w0) ? two_ids[1] : two_ids[0];

    ProcesserDriverToken drv_tok0{}, drv_tok_new{};
    BOOST_REQUIRE(
        g_scheduler->RegisterProcesserDriver(w0, std::make_shared<MinimalDriver>(), drv_tok0)
        == ProcesserDriverStatus::Ok);
    BOOST_REQUIRE(
        g_scheduler->RegisterProcesserDriver(w_new, std::make_shared<MinimalDriver>(), drv_tok_new)
        == ProcesserDriverStatus::Ok);

    // Both workers are driver-bound (w0 also has external pin): must report DriverBound, not ExternalPin!
    BOOST_CHECK(g_scheduler->SetProcesserNum(1) == ProcesserResizeResult::DriverBound);
    BOOST_CHECK(GetLastShrinkRestriction() == ExternalShrinkRestriction::DriverBound);

    // Unbind driver on w_new and external-pin w_new: driver candidates == 1 >= need(1), unpinned == 0 -> Busy/ExternalPin.
    BOOST_REQUIRE(g_scheduler->UnregisterProcesserDriver(drv_tok_new) == ProcesserDriverStatus::Ok);
    ExternalWorkerPinToken tok_new{};
    BOOST_REQUIRE(AcquireExternalWorkerPin(w_new, tok_new) == ExternalWorkerPinStatus::Ok);
    BOOST_CHECK(g_scheduler->SetProcesserNum(1) == ProcesserResizeResult::Busy);
    BOOST_CHECK(GetLastShrinkRestriction() == ExternalShrinkRestriction::ExternalPin);

    // Release external pin on w_new -> shrink succeeds!
    BOOST_REQUIRE(ReleaseExternalWorkerPin(tok_new) == ExternalWorkerPinStatus::Ok);
    BOOST_CHECK(g_scheduler->SetProcesserNum(1) == ProcesserResizeResult::Pending);
    BOOST_REQUIRE(WaitUntil([&] {
        return g_scheduler->GetProcesserRetiringNum() == 0 && g_scheduler->GetProcesserExitedUnjoinedNum() == 0;
    }));
    BOOST_CHECK(g_scheduler->UnregisterProcesserDriver(drv_tok0) == ProcesserDriverStatus::Ok);
    BOOST_CHECK(ReleaseExternalWorkerPin(tok0) == ExternalWorkerPinStatus::Ok);
}

/**
 * Mode 7: §2.4 / R6 Wait protocol exhaustive tests (SleepFor/SleepUntil, OneShot, races, invalid waits, injection).
 */
BOOST_AUTO_TEST_CASE(wait_protocol)
{
    ConfigureScheduler(1, 1, 1);
    g_scheduler->Start(SCHE_START_OPT_SCHE_THREAD);

    // 1. SleepFor / SleepUntil: natural expiration, zero/negative/past deadline.
    {
        auto cap = std::make_shared<CompletionCapture>();
        std::vector<ExternalResumeReason> reasons;
        long long sleep_for_ms = 0;
        long long sleep_until_ms = 0;
        Clock::time_point t_mark{};

        ExternalTaskOptions opts{};
        opts.on_complete = [cap](const ExternalCompletionInfo& info) {
            cap->Record(info);
        };
        auto res = SubmitExternalTask(
            opts, FunctionalExternalContext([&, step = 0](const ExternalResumeInput& input) mutable -> ExternalAction {
                reasons.push_back(input.reason);
                if (step == 0) {
                    ++step;
                    t_mark = Clock::now();
                    return ExternalAction::Wait(ExternalWait::SleepFor(30ms));
                }
                if (step == 1) {
                    ++step;
                    sleep_for_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t_mark).count();
                    t_mark = Clock::now();
                    return ExternalAction::Wait(ExternalWait::SleepUntil(Clock::now() + 30ms));
                }
                if (step == 2) {
                    ++step;
                    sleep_until_ms =
                        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t_mark).count();
                    return ExternalAction::Wait(ExternalWait::SleepFor(0ms));
                }
                if (step == 3) {
                    ++step;
                    return ExternalAction::Wait(ExternalWait::SleepFor(-10ms));
                }
                if (step == 4) {
                    ++step;
                    return ExternalAction::Wait(ExternalWait::SleepUntil(Clock::now() - 50ms));
                }
                return ExternalAction::Complete();
            }));
        BOOST_REQUIRE(res.ok);
        BOOST_REQUIRE(cap->Wait());
        BOOST_REQUIRE_EQUAL(reasons.size(), 6u);
        BOOST_CHECK(reasons[0] == ExternalResumeReason::FirstRun);
        BOOST_CHECK(reasons[1] == ExternalResumeReason::WaitCompleted);
        BOOST_CHECK(reasons[2] == ExternalResumeReason::WaitCompleted);
        BOOST_CHECK(reasons[3] == ExternalResumeReason::WaitCompleted);
        BOOST_CHECK(reasons[4] == ExternalResumeReason::WaitCompleted);
        BOOST_CHECK(reasons[5] == ExternalResumeReason::WaitCompleted);
        BOOST_CHECK_GE(sleep_for_ms, 20);
        BOOST_CHECK_GE(sleep_until_ms, 20);
    }

    // 2. SleepFor cancel while parked + pre-cancelled SleepFor/SleepUntil.
    {
        auto cap = std::make_shared<CompletionCapture>();
        std::atomic_bool sleeping{false};
        std::vector<ExternalResumeReason> reasons;
        std::vector<bool> cancel_flags;

        ExternalTaskOptions opts{};
        opts.on_complete = [cap](const ExternalCompletionInfo& info) {
            cap->Record(info);
        };
        auto res = SubmitExternalTask(
            opts, FunctionalExternalContext([&, step = 0](const ExternalResumeInput& input) mutable -> ExternalAction {
                reasons.push_back(input.reason);
                cancel_flags.push_back(input.cancel_requested);
                if (step == 0) {
                    ++step;
                    sleeping.store(true, std::memory_order_release);
                    return ExternalAction::Wait(ExternalWait::SleepFor(10000ms));
                }
                if (step == 1) {
                    ++step;
                    // Already cancelled: zero sleep must return WaitCancelled.
                    return ExternalAction::Wait(ExternalWait::SleepFor(0ms));
                }
                if (step == 2) {
                    ++step;
                    // Already cancelled: past SleepUntil must return WaitCancelled.
                    return ExternalAction::Wait(ExternalWait::SleepUntil(Clock::now() - 10ms));
                }
                return ExternalAction::Complete();
            }));
        BOOST_REQUIRE(res.ok);
        BOOST_REQUIRE(WaitUntil([&] { return sleeping.load(std::memory_order_acquire); }));
        std::this_thread::sleep_for(10ms);
        const auto t0 = Clock::now();
        BOOST_CHECK(res.cancel_token.RequestCancel());
        BOOST_REQUIRE(cap->Wait());
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
        BOOST_CHECK_LT(elapsed, 2000);
        BOOST_REQUIRE_EQUAL(reasons.size(), 4u);
        BOOST_CHECK(reasons[1] == ExternalResumeReason::WaitCancelled);
        BOOST_CHECK(reasons[2] == ExternalResumeReason::WaitCancelled);
        BOOST_CHECK(reasons[3] == ExternalResumeReason::WaitCancelled);
        BOOST_CHECK(cancel_flags[1]);
        BOOST_CHECK(cancel_flags[2]);
        BOOST_CHECK(cancel_flags[3]);
    }

    // 3. OneShot: early notify (before Resume returns), duplicate notify preserves first payload,
    //    late notify after park, stale handle from round 1 cannot wake round 2, timeout, abandoned request.
    {
        auto cap = std::make_shared<CompletionCapture>();
        ExternalOneShotHandle h_round1;
        ExternalOneShotHandle h_round2;
        ExternalOneShotHandle h_late;
        ExternalOneShotHandle h_timeout;
        std::atomic_bool waiting_late{false};
        std::atomic_bool waiting_r2{false};
        int got_early = -1;
        int got_late = -1;
        int got_r2 = -1;
        ExternalResumeReason early_reason = ExternalResumeReason::FirstRun;
        ExternalResumeReason r2_reason = ExternalResumeReason::FirstRun;
        ExternalResumeReason late_reason = ExternalResumeReason::FirstRun;
        ExternalResumeReason timeout_reason = ExternalResumeReason::FirstRun;
        int first_notify_rc = -1;
        int dup_rc = 0;
        int abandoned_rc = 0;

        ExternalTaskOptions opts{};
        opts.on_complete = [cap](const ExternalCompletionInfo& info) {
            cap->Record(info);
        };
        auto res = SubmitExternalTask(
            opts, FunctionalExternalContext([&, step = 0](const ExternalResumeInput& input) mutable -> ExternalAction {
                if (step == 0) {
                    ++step;
                    // Abandoned wait requests inside Resume have zero side effects.
                    ExternalOneShotHandle h_abandoned;
                    {
                        auto drop1 = ExternalWait::OneShot(h_abandoned);
                        auto drop2 = ExternalWait::SleepFor(50ms);
                        (void)drop1;
                        (void)drop2;
                    }
                    abandoned_rc = h_abandoned.Notify(CoEventValue::From(555));

                    // Early notify before Resume returns Wait + duplicate notify check (42 vs 999).
                    auto req = ExternalWait::OneShot(h_round1);
                    first_notify_rc = h_round1.Notify(CoEventValue::From(42));
                    dup_rc = h_round1.Notify(CoEventValue::From(999));
                    return ExternalAction::Wait(std::move(req));
                }
                if (step == 1) {
                    ++step;
                    early_reason = input.reason;
                    if (input.payload.has_value())
                        input.payload->Get(got_early);
                    // Round 2: park on h_round2 while external thread tries stale h_round1 first!
                    auto req = ExternalWait::OneShot(h_round2);
                    waiting_r2.store(true, std::memory_order_release);
                    return ExternalAction::Wait(std::move(req));
                }
                if (step == 2) {
                    ++step;
                    r2_reason = input.reason;
                    if (input.payload.has_value())
                        input.payload->Get(got_r2);
                    // Round 3: late notify after park.
                    auto req = ExternalWait::OneShot(h_late);
                    waiting_late.store(true, std::memory_order_release);
                    return ExternalAction::Wait(std::move(req));
                }
                if (step == 3) {
                    ++step;
                    late_reason = input.reason;
                    if (input.payload.has_value())
                        input.payload->Get(got_late);
                    // Round 4: OneShot timeout.
                    return ExternalAction::Wait(ExternalWait::OneShot(h_timeout, Clock::now() + 30ms));
                }
                timeout_reason = input.reason;
                return ExternalAction::Complete();
            }));
        BOOST_REQUIRE(res.ok);

        BOOST_REQUIRE(WaitUntil([&] { return waiting_r2.load(std::memory_order_acquire); }));
        std::this_thread::sleep_for(15ms);
        // Stale handle from round 1 MUST return non-zero and MUST NOT wake round 2.
        BOOST_CHECK_NE(h_round1.Notify(CoEventValue::From(777)), 0);
        std::this_thread::sleep_for(15ms);
        BOOST_CHECK(!waiting_late.load(std::memory_order_acquire));
        // Now wake round 2 with valid h_round2.
        BOOST_CHECK_EQUAL(h_round2.Notify(CoEventValue::From(888)), 0);

        BOOST_REQUIRE(WaitUntil([&] { return waiting_late.load(std::memory_order_acquire); }));
        std::this_thread::sleep_for(15ms);
        BOOST_CHECK_EQUAL(h_late.Notify(CoEventValue::From(222)), 0);

        BOOST_REQUIRE(cap->Wait());
        BOOST_CHECK_NE(abandoned_rc, 0);
        BOOST_CHECK_EQUAL(first_notify_rc, 0);
        BOOST_CHECK_NE(dup_rc, 0);
        BOOST_CHECK(early_reason == ExternalResumeReason::WaitCompleted);
        BOOST_CHECK_EQUAL(got_early, 42);
        BOOST_CHECK(r2_reason == ExternalResumeReason::WaitCompleted);
        BOOST_CHECK_EQUAL(got_r2, 888);
        BOOST_CHECK(late_reason == ExternalResumeReason::WaitCompleted);
        BOOST_CHECK_EQUAL(got_late, 222);
        BOOST_CHECK(timeout_reason == ExternalResumeReason::WaitTimedOut);
        // Late notify after timeout returns non-zero.
        BOOST_CHECK_NE(h_timeout.Notify(CoEventValue::From(333)), 0);
    }

    // 4. Early notify race before park + cancel/timeout vs notify race: strictly ONE result per round!
    {
        // 4a. Early notify race (concurrent thread notifies right as Resume returns Wait).
        constexpr int kEarlyRounds = 50;
        for (int r = 0; r < kEarlyRounds; ++r) {
            auto cap = std::make_shared<CompletionCapture>();
            std::atomic<int> resume_count{0};
            std::atomic<int> got_payload{-1};
            std::thread notifier;
            ExternalTaskOptions opts{};
            opts.on_complete = [cap](const ExternalCompletionInfo& info) {
                cap->Record(info);
            };
            auto res = SubmitExternalTask(
                opts, FunctionalExternalContext([&, r](const ExternalResumeInput& input) -> ExternalAction {
                    const int n = resume_count.fetch_add(1, std::memory_order_acq_rel);
                    if (n == 0) {
                        ExternalOneShotHandle h;
                        auto req = ExternalWait::OneShot(h, Clock::now() + 5s);
                        notifier = std::thread([h, r]() { (void)h.Notify(CoEventValue::From(r + 1)); });
                        return ExternalAction::Wait(std::move(req));
                    }
                    if (input.reason == ExternalResumeReason::WaitCompleted && input.payload.has_value()) {
                        int v = -1;
                        if (input.payload->Get(v))
                            got_payload.store(v, std::memory_order_release);
                    }
                    return ExternalAction::Complete();
                }));
            BOOST_REQUIRE(res.ok);
            BOOST_REQUIRE(cap->Wait());
            if (notifier.joinable())
                notifier.join();
            BOOST_CHECK_EQUAL(resume_count.load(), 2);
            BOOST_CHECK_EQUAL(got_payload.load(), r + 1);
        }

        // 4b. Cancel vs Notify race: strictly ONE delivery (either WaitCompleted w/ payload OR WaitCancelled).
        constexpr int kRaceRounds = 60;
        int won_notify = 0;
        int won_cancel = 0;
        for (int r = 0; r < kRaceRounds; ++r) {
            auto cap = std::make_shared<CompletionCapture>();
            ExternalOneShotHandle h;
            std::atomic_bool ready_handle{false};
            std::atomic<int> deliveries{0};
            std::atomic<ExternalResumeReason> got_reason{ExternalResumeReason::FirstRun};
            std::atomic<int> got_payload{-1};
            ExternalTaskOptions opts{};
            opts.on_complete = [cap](const ExternalCompletionInfo& info) {
                cap->Record(info);
            };
            auto res = SubmitExternalTask(
                opts,
                FunctionalExternalContext([&, step = 0](const ExternalResumeInput& input) mutable -> ExternalAction {
                    if (step == 0) {
                        ++step;
                        auto req = ExternalWait::OneShot(h, Clock::now() + 5s);
                        ready_handle.store(true, std::memory_order_release);
                        return ExternalAction::Wait(std::move(req));
                    }
                    deliveries.fetch_add(1, std::memory_order_acq_rel);
                    got_reason.store(input.reason, std::memory_order_release);
                    if (input.payload.has_value()) {
                        int v = -1;
                        if (input.payload->Get(v))
                            got_payload.store(v, std::memory_order_release);
                    }
                    return ExternalAction::Complete();
                }));
            BOOST_REQUIRE(res.ok);
            BOOST_REQUIRE(WaitUntil([&] { return ready_handle.load(std::memory_order_acquire); }));

            std::atomic_bool go{false};
            int notify_rc = -99;
            std::thread t_notify([&]() {
                while (!go.load(std::memory_order_acquire))
                    std::this_thread::yield();
                notify_rc = h.Notify(CoEventValue::From(500 + r));
            });
            std::thread t_cancel([&]() {
                while (!go.load(std::memory_order_acquire))
                    std::this_thread::yield();
                (void)res.cancel_token.RequestCancel();
            });
            go.store(true, std::memory_order_release);
            t_notify.join();
            t_cancel.join();

            BOOST_REQUIRE(cap->Wait());
            BOOST_CHECK_EQUAL(deliveries.load(), 1);
            const auto reason = got_reason.load();
            BOOST_CHECK(reason == ExternalResumeReason::WaitCompleted || reason == ExternalResumeReason::WaitCancelled);
            if (reason == ExternalResumeReason::WaitCompleted) {
                ++won_notify;
                BOOST_CHECK_EQUAL(notify_rc, 0);
                BOOST_CHECK_EQUAL(got_payload.load(), 500 + r);
            } else {
                ++won_cancel;
                BOOST_CHECK_NE(notify_rc, 0);
            }
        }
        BOOST_CHECK_EQUAL(won_notify + won_cancel, kRaceRounds);

        // 4c. Timeout vs Notify race: strictly ONE delivery (WaitCompleted w/ payload OR WaitTimedOut).
        for (int r = 0; r < 30; ++r) {
            auto cap = std::make_shared<CompletionCapture>();
            ExternalOneShotHandle h;
            std::atomic_bool ready_handle{false};
            std::atomic<int> deliveries{0};
            std::atomic<ExternalResumeReason> got_reason{ExternalResumeReason::FirstRun};
            std::atomic<int> got_payload{-1};
            ExternalTaskOptions opts{};
            opts.on_complete = [cap](const ExternalCompletionInfo& info) {
                cap->Record(info);
            };
            auto res = SubmitExternalTask(
                opts,
                FunctionalExternalContext([&, step = 0](const ExternalResumeInput& input) mutable -> ExternalAction {
                    if (step == 0) {
                        ++step;
                        auto req = ExternalWait::OneShot(h, Clock::now() + 2ms);
                        ready_handle.store(true, std::memory_order_release);
                        return ExternalAction::Wait(std::move(req));
                    }
                    deliveries.fetch_add(1, std::memory_order_acq_rel);
                    got_reason.store(input.reason, std::memory_order_release);
                    if (input.payload.has_value()) {
                        int v = -1;
                        if (input.payload->Get(v))
                            got_payload.store(v, std::memory_order_release);
                    }
                    return ExternalAction::Complete();
                }));
            BOOST_REQUIRE(res.ok);
            BOOST_REQUIRE(WaitUntil([&] { return ready_handle.load(std::memory_order_acquire); }));
            std::this_thread::sleep_for(std::chrono::milliseconds(r % 4));
            const int nrc = h.Notify(CoEventValue::From(900 + r));
            BOOST_REQUIRE(cap->Wait());
            BOOST_CHECK_EQUAL(deliveries.load(), 1);
            const auto reason = got_reason.load();
            BOOST_CHECK(reason == ExternalResumeReason::WaitCompleted || reason == ExternalResumeReason::WaitTimedOut);
            if (reason == ExternalResumeReason::WaitCompleted) {
                BOOST_CHECK_EQUAL(nrc, 0);
                BOOST_CHECK_EQUAL(got_payload.load(), 900 + r);
            } else {
                BOOST_CHECK_NE(nrc, 0);
            }
        }
    }

    // 5. Invalid wait (SleepUntil(Deadline::max()), empty ExternalWaitRequest{}) and _TestFailNextAwaitRegist()
    //    deliver WaitFailed, and subsequent valid waits succeed cleanly!
    {
        auto cap = std::make_shared<CompletionCapture>();
        std::vector<ExternalResumeReason> reasons;
        std::vector<int> err_codes;
        ExternalOneShotHandle failed_h;
        ExternalOneShotHandle ok_h;
        std::atomic_bool waiting_ok{false};
        int ok_val = -1;

        ExternalTaskOptions opts{};
        opts.on_complete = [cap](const ExternalCompletionInfo& info) {
            cap->Record(info);
        };
        auto res = SubmitExternalTask(
            opts, FunctionalExternalContext([&, step = 0](const ExternalResumeInput& input) mutable -> ExternalAction {
                reasons.push_back(input.reason);
                err_codes.push_back(input.error_code);
                if (step == 0) {
                    ++step;
                    return ExternalAction::Wait(ExternalWait::SleepUntil(Deadline::max()));
                }
                if (step == 1) {
                    ++step;
                    return ExternalAction::Wait(ExternalWaitRequest{});
                }
                if (step == 2) {
                    ++step;
                    Coroutine::_TestFailNextAwaitRegist();
                    return ExternalAction::Wait(ExternalWait::SleepFor(5000ms));
                }
                if (step == 3) {
                    ++step;
                    Coroutine::_TestFailNextAwaitRegist();
                    return ExternalAction::Wait(ExternalWait::OneShot(failed_h, Clock::now() + 5000ms));
                }
                if (step == 4) {
                    ++step;
                    return ExternalAction::Wait(ExternalWait::SleepFor(15ms));
                }
                if (step == 5) {
                    ++step;
                    auto req = ExternalWait::OneShot(ok_h, Clock::now() + 5000ms);
                    waiting_ok.store(true, std::memory_order_release);
                    return ExternalAction::Wait(std::move(req));
                }
                if (input.payload.has_value())
                    input.payload->Get(ok_val);
                return ExternalAction::Complete();
            }));
        BOOST_REQUIRE(res.ok);
        BOOST_REQUIRE(WaitUntil([&] { return waiting_ok.load(std::memory_order_acquire); }));
        BOOST_CHECK_NE(failed_h.Notify(CoEventValue::From(1)), 0);
        BOOST_CHECK_EQUAL(ok_h.Notify(CoEventValue::From(2026)), 0);
        BOOST_REQUIRE(cap->Wait());

        BOOST_REQUIRE_EQUAL(reasons.size(), 7u);
        BOOST_CHECK(reasons[0] == ExternalResumeReason::FirstRun);
        BOOST_CHECK(reasons[1] == ExternalResumeReason::WaitFailed);
        BOOST_CHECK_EQUAL(err_codes[1], -1);
        BOOST_CHECK(reasons[2] == ExternalResumeReason::WaitFailed);
        BOOST_CHECK_EQUAL(err_codes[2], -1);
        BOOST_CHECK(reasons[3] == ExternalResumeReason::WaitFailed);
        BOOST_CHECK_EQUAL(err_codes[3], -1);
        BOOST_CHECK(reasons[4] == ExternalResumeReason::WaitFailed);
        BOOST_CHECK_EQUAL(err_codes[4], -1);
        BOOST_CHECK(reasons[5] == ExternalResumeReason::WaitCompleted);
        BOOST_CHECK(reasons[6] == ExternalResumeReason::WaitCompleted);
        BOOST_CHECK_EQUAL(ok_val, 2026);
    }
}

/**
 * Mode 8: Process-isolated SCHE_START_OPT_SCHE_THREAD verification.
 */
BOOST_AUTO_TEST_CASE(mode_thread)
{
    ConfigureScheduler(2, 1, 2);
    g_scheduler->Start(SCHE_START_OPT_SCHE_THREAD);
    BOOST_REQUIRE(g_scheduler->IsInitialized());
    const auto ids = g_scheduler->GetWorkerProcesserIds();
    BOOST_REQUIRE_EQUAL(ids.size(), 2u);

    ExternalWorkerPinToken pin{};
    BOOST_REQUIRE(AcquireExternalWorkerPin(ids[0], pin) == ExternalWorkerPinStatus::Ok);

    auto cap_sleep = std::make_shared<CompletionCapture>();
    ExternalTaskOptions opts_s{};
    opts_s.placement = ExternalPlacement::FixedWorker;
    opts_s.worker_pin = pin;
    opts_s.on_complete = [cap_sleep](const ExternalCompletionInfo& info) {
        cap_sleep->Record(info);
    };

    std::atomic<ExternalResumeReason> sleep_reason{ExternalResumeReason::FirstRun};
    BOOST_REQUIRE(
        SubmitExternalTask(
            opts_s,
            FunctionalExternalContext([&, step = 0](const ExternalResumeInput& input) mutable -> ExternalAction {
                if (step == 0) {
                    ++step;
                    return ExternalAction::Wait(ExternalWait::SleepFor(25ms));
                }
                sleep_reason.store(input.reason, std::memory_order_release);
                return ExternalAction::Complete();
            }))
            .ok);

    ExternalOneShotHandle oneshot_h;
    std::atomic_bool oneshot_armed{false};
    std::atomic<int> oneshot_val{0};
    auto cap_o = std::make_shared<CompletionCapture>();
    ExternalTaskOptions opts_o{};
    opts_o.on_complete = [cap_o](const ExternalCompletionInfo& info) {
        cap_o->Record(info);
    };
    BOOST_REQUIRE(
        SubmitExternalTask(
            opts_o,
            FunctionalExternalContext([&, step = 0](const ExternalResumeInput& input) mutable -> ExternalAction {
                if (step == 0) {
                    ++step;
                    auto req = ExternalWait::OneShot(oneshot_h, Clock::now() + 5s);
                    oneshot_armed.store(true, std::memory_order_release);
                    return ExternalAction::Wait(std::move(req));
                }
                if (input.payload.has_value()) {
                    int v = 0;
                    if (input.payload->Get(v))
                        oneshot_val.store(v, std::memory_order_release);
                }
                return ExternalAction::Complete();
            }))
            .ok);

    BOOST_REQUIRE(WaitUntil([&] { return oneshot_armed.load(std::memory_order_acquire); }));
    BOOST_CHECK_EQUAL(oneshot_h.Notify(CoEventValue::From(314)), 0);

    BOOST_REQUIRE(cap_sleep->Wait());
    BOOST_REQUIRE(cap_o->Wait());
    BOOST_CHECK(sleep_reason.load() == ExternalResumeReason::WaitCompleted);
    BOOST_CHECK_EQUAL(oneshot_val.load(), 314);
    BOOST_CHECK(ReleaseExternalWorkerPin(pin) == ExternalWorkerPinStatus::Ok);
}

#if defined(__linux__)
/**
 * Mode 9: Process-isolated SCHE_START_OPT_SCHE_LOOP verification (child process runs blocking LOOP).
 */
BOOST_AUTO_TEST_CASE(mode_loop)
{
    const int rc = RunInChildProcess([]() -> int {
        ConfigureScheduler(2, 1, 2);
        std::thread driver([&]() {
            if (!WaitUntil([&] { return g_scheduler->IsInitialized(); }, 3000ms))
                ::_exit(10);

            const auto ids = g_scheduler->GetWorkerProcesserIds();
            if (ids.size() != 2u)
                ::_exit(11);

            ExternalWorkerPinToken pin{};
            if (AcquireExternalWorkerPin(ids[0], pin) != ExternalWorkerPinStatus::Ok)
                ::_exit(12);

            // External SleepFor must be driven by LOOP's own event loop.
            auto cap_sleep = std::make_shared<CompletionCapture>();
            std::atomic<ExternalResumeReason> sleep_reason{ExternalResumeReason::FirstRun};
            ExternalTaskOptions opts_s{};
            opts_s.placement = ExternalPlacement::FixedWorker;
            opts_s.worker_pin = pin;
            opts_s.on_complete = [cap_sleep](const ExternalCompletionInfo& info) {
                cap_sleep->Record(info);
            };
            auto sub_s = SubmitExternalTask(
                opts_s,
                FunctionalExternalContext([&, step = 0](const ExternalResumeInput& input) mutable -> ExternalAction {
                    if (step == 0) {
                        ++step;
                        return ExternalAction::Wait(ExternalWait::SleepFor(30ms));
                    }
                    sleep_reason.store(input.reason, std::memory_order_release);
                    return ExternalAction::Complete();
                }));
            if (!sub_s.ok || !cap_sleep->Wait(3000ms))
                ::_exit(13);
            if (sleep_reason.load() != ExternalResumeReason::WaitCompleted)
                ::_exit(14);

            // External OneShot timeout must also fire via LOOP.
            auto cap_to = std::make_shared<CompletionCapture>();
            ExternalOneShotHandle h_to;
            std::atomic<ExternalResumeReason> to_reason{ExternalResumeReason::FirstRun};
            ExternalTaskOptions opts_to{};
            opts_to.on_complete = [cap_to](const ExternalCompletionInfo& info) {
                cap_to->Record(info);
            };
            auto sub_to = SubmitExternalTask(
                opts_to,
                FunctionalExternalContext([&, step = 0](const ExternalResumeInput& input) mutable -> ExternalAction {
                    if (step == 0) {
                        ++step;
                        return ExternalAction::Wait(ExternalWait::OneShot(h_to, Clock::now() + 30ms));
                    }
                    to_reason.store(input.reason, std::memory_order_release);
                    return ExternalAction::Complete();
                }));
            if (!sub_to.ok || !cap_to->Wait(3000ms))
                ::_exit(15);
            if (to_reason.load() != ExternalResumeReason::WaitTimedOut)
                ::_exit(16);

            // Shrink & reap under LOOP while ids[0] is external-pinned.
            if (g_scheduler->SetProcesserNum(1) != ProcesserResizeResult::Pending)
                ::_exit(17);
            if (!WaitUntil(
                    [&] {
                        return g_scheduler->GetProcesserNum() == 1 && g_scheduler->GetProcesserRetiringNum() == 0
                               && g_scheduler->GetProcesserExitedUnjoinedNum() == 0;
                    },
                    3000ms))
                ::_exit(18);

            if (ReleaseExternalWorkerPin(pin) != ExternalWorkerPinStatus::Ok)
                ::_exit(19);
            ::_exit(0);
        });

        g_scheduler->Start(SCHE_START_OPT_SCHE_LOOP);
        driver.detach();
        return 99;
    });
    BOOST_CHECK_EQUAL(rc, 0);
}
#endif

/**
 * Mode 10: Process-isolated SCHE_START_OPT_SCHE_NO_LOOP verification:
 * manual LoopOnce() advances external timers, worker reaping, and auto-scale samples preserved on ExternalPin.
 */
BOOST_AUTO_TEST_CASE(mode_noloop)
{
    ConfigureScheduler(2, 1, 2);
    g_bbt_coroutine_config->m_cfg_processer_scale_interval_ms = 20;
    g_bbt_coroutine_config->m_cfg_processer_scale_down_samples = 2;
    g_scheduler->Start(SCHE_START_OPT_SCHE_NO_LOOP);
    BOOST_REQUIRE(g_scheduler->IsInitialized());
    const auto ids = g_scheduler->GetWorkerProcesserIds();
    BOOST_REQUIRE_EQUAL(ids.size(), 2u);

    // 1. CPU/Ready external task progresses without LoopOnce.
    {
        auto cap_cpu = std::make_shared<CompletionCapture>();
        ExternalTaskOptions opts{};
        opts.on_complete = [cap_cpu](const ExternalCompletionInfo& info) {
            cap_cpu->Record(info);
        };
        BOOST_REQUIRE(
            SubmitExternalTask(
                opts, FunctionalExternalContext([round = 0](const ExternalResumeInput&) mutable -> ExternalAction {
                    return round++ < 5 ? ExternalAction::Ready() : ExternalAction::Complete();
                }))
                .ok);
        BOOST_REQUIRE(cap_cpu->Wait());
    }

    // 2. External timers (SleepFor & OneShot deadline) MUST NOT converge until manual LoopOnce() runs!
    {
        auto cap_sleep = std::make_shared<CompletionCapture>();
        auto cap_to = std::make_shared<CompletionCapture>();
        std::atomic_bool sleep_armed{false};
        std::atomic_bool to_armed{false};
        std::atomic<ExternalResumeReason> sleep_reason{ExternalResumeReason::FirstRun};
        std::atomic<ExternalResumeReason> to_reason{ExternalResumeReason::FirstRun};
        ExternalOneShotHandle h_to;

        ExternalTaskOptions opts_s{};
        opts_s.on_complete = [cap_sleep](const ExternalCompletionInfo& info) {
            cap_sleep->Record(info);
        };
        BOOST_REQUIRE(
            SubmitExternalTask(
                opts_s,
                FunctionalExternalContext([&, step = 0](const ExternalResumeInput& input) mutable -> ExternalAction {
                    if (step == 0) {
                        ++step;
                        sleep_armed.store(true, std::memory_order_release);
                        return ExternalAction::Wait(ExternalWait::SleepFor(40ms));
                    }
                    sleep_reason.store(input.reason, std::memory_order_release);
                    return ExternalAction::Complete();
                }))
                .ok);

        ExternalTaskOptions opts_t{};
        opts_t.on_complete = [cap_to](const ExternalCompletionInfo& info) {
            cap_to->Record(info);
        };
        BOOST_REQUIRE(
            SubmitExternalTask(
                opts_t,
                FunctionalExternalContext([&, step = 0](const ExternalResumeInput& input) mutable -> ExternalAction {
                    if (step == 0) {
                        ++step;
                        to_armed.store(true, std::memory_order_release);
                        return ExternalAction::Wait(ExternalWait::OneShot(h_to, Clock::now() + 40ms));
                    }
                    to_reason.store(input.reason, std::memory_order_release);
                    return ExternalAction::Complete();
                }))
                .ok);

        BOOST_REQUIRE(WaitUntil([&] { return sleep_armed.load() && to_armed.load(); }));
        // Wait well past the 40ms deadline without calling LoopOnce(): neither timer may resolve!
        std::this_thread::sleep_for(180ms);
        BOOST_CHECK_EQUAL(cap_sleep->Count(), 0);
        BOOST_CHECK_EQUAL(cap_to->Count(), 0);

        // Now manually drive LoopOnce(): both external timers must converge.
        for (int i = 0; i < 100 && (cap_sleep->Count() == 0 || cap_to->Count() == 0); ++i) {
            g_scheduler->LoopOnce();
            std::this_thread::sleep_for(2ms);
        }
        BOOST_CHECK_EQUAL(cap_sleep->Count(), 1);
        BOOST_CHECK_EQUAL(cap_to->Count(), 1);
        BOOST_CHECK(sleep_reason.load() == ExternalResumeReason::WaitCompleted);
        BOOST_CHECK(to_reason.load() == ExternalResumeReason::WaitTimedOut);
    }

    // 3. Auto-scale sample preservation across ExternalPin rejection + manual LoopOnce() worker reaping.
    {
        ExternalWorkerPinToken pin0{}, pin1{};
        BOOST_REQUIRE(AcquireExternalWorkerPin(ids[0], pin0) == ExternalWorkerPinStatus::Ok);
        BOOST_REQUIRE(AcquireExternalWorkerPin(ids[1], pin1) == ExternalWorkerPinStatus::Ok);

        BOOST_REQUIRE(g_scheduler->SetProcesserAutoScale(true) == ProcesserResizeResult::Ok);
        // Wait 1 sample interval and take sample #1 (of 2).
        std::this_thread::sleep_for(30ms);
        g_scheduler->LoopOnce();
        BOOST_CHECK_EQUAL(g_scheduler->GetProcesserNum(), 2u);

        // Manual shrink rejected by ExternalPin must NOT clear auto-scale mode/target/samples.
        BOOST_CHECK(g_scheduler->SetProcesserNum(1) == ProcesserResizeResult::Busy);
        BOOST_CHECK(GetLastShrinkRestriction() == ExternalShrinkRestriction::ExternalPin);
        BOOST_CHECK(g_scheduler->GetProcesserScalingMode() == ProcesserScalingMode::Auto);
        BOOST_CHECK_EQUAL(g_scheduler->GetProcesserTargetNum(), 2u);

        // Release pin on ids[1]; after JUST ONE more sample interval + LoopOnce(), hit #2 triggers auto-shrink!
        BOOST_REQUIRE(ReleaseExternalWorkerPin(pin1) == ExternalWorkerPinStatus::Ok);
        std::this_thread::sleep_for(30ms);
        g_scheduler->LoopOnce();
        BOOST_CHECK_EQUAL(g_scheduler->GetProcesserNum(), 1u);

        // Drive manual LoopOnce() to ensure retired worker is completely reaped.
        for (int i = 0;
             i < 100
             && (g_scheduler->GetProcesserRetiringNum() > 0 || g_scheduler->GetProcesserExitedUnjoinedNum() > 0);
             ++i) {
            g_scheduler->LoopOnce();
            std::this_thread::sleep_for(2ms);
        }
        BOOST_CHECK_EQUAL(g_scheduler->GetProcesserRetiringNum(), 0u);
        BOOST_CHECK_EQUAL(g_scheduler->GetProcesserExitedUnjoinedNum(), 0u);

        // Deterministic negative + positive control for manual LoopOnce() reaping:
        // scale up to 2, hold the 2nd worker with a gate, shrink to 1, open gate, confirm unjoined until LoopOnce().
        BOOST_REQUIRE(g_scheduler->SetProcesserNum(2) == ProcesserResizeResult::Ok);
        const auto ids2 = g_scheduler->GetWorkerProcesserIds();
        BOOST_REQUIRE_EQUAL(ids2.size(), 2u);
        const ProcesserId w_temp = (ids2[0] == ids[0]) ? ids2[1] : ids2[0];

        auto reap_gate = std::make_shared<Gate>();
        bbt::core::thread::CountDownLatch gate_done{1};
        g_scheduler->RegistCoroutineTaskOn(w_temp, [reap_gate, &gate_done]() {
            reap_gate->Pass();
            gate_done.Down();
        });
        BOOST_REQUIRE(reap_gate->WaitEntered());
        BOOST_REQUIRE(g_scheduler->SetProcesserNum(1) == ProcesserResizeResult::Pending);
        reap_gate->Open();
        BOOST_REQUIRE_EQUAL(gate_done.WaitTimeout(5000), 0);
        BOOST_REQUIRE(WaitUntil([&] { return g_scheduler->GetProcesserExitedUnjoinedNum() == 1; }));
        // Without LoopOnce(), no hidden reaper thread may join the exited worker.
        std::this_thread::sleep_for(50ms);
        BOOST_CHECK_EQUAL(g_scheduler->GetProcesserExitedUnjoinedNum(), 1u);
        // Manual LoopOnce() reaps the exited worker cleanly.
        for (int i = 0; i < 50 && g_scheduler->GetProcesserExitedUnjoinedNum() > 0; ++i) {
            g_scheduler->LoopOnce();
            std::this_thread::sleep_for(2ms);
        }
        BOOST_CHECK_EQUAL(g_scheduler->GetProcesserRetiringNum(), 0u);
        BOOST_CHECK_EQUAL(g_scheduler->GetProcesserExitedUnjoinedNum(), 0u);
        BOOST_CHECK_EQUAL(g_scheduler->GetWorkerProcesserIds().size(), 1u);
        BOOST_CHECK_EQUAL(g_scheduler->GetWorkerProcesserIds().front(), ids[0]);

        // Surviving pinned worker still executes fixed external tasks normally.
        auto cap_after = std::make_shared<CompletionCapture>();
        ExternalTaskOptions opts_a{};
        opts_a.placement = ExternalPlacement::FixedWorker;
        opts_a.worker_pin = pin0;
        opts_a.on_complete = [cap_after](const ExternalCompletionInfo& info) {
            cap_after->Record(info);
        };
        BOOST_REQUIRE(SubmitExternalTask(opts_a, FunctionalExternalContext([](const ExternalResumeInput&) {
                                             return ExternalAction::Complete();
                                         }))
                          .ok);
        BOOST_REQUIRE(cap_after->Wait());
        BOOST_CHECK(cap_after->last.destroy_reason == ExternalDestroyReason::Completed);
        BOOST_CHECK(ReleaseExternalWorkerPin(pin0) == ExternalWorkerPinStatus::Ok);
    }
}

BOOST_AUTO_TEST_SUITE_END()
