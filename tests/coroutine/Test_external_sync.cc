/**
 * @file Test_external_sync.cc
 * @brief 外部执行体与原生有栈协程共享四类同步原语的行为与互操作验证。
 *
 * 仅包含公共头文件，不引入脚本运行时或内部实现头；各模式在独立进程中运行，
 * 以满足调度器单次初始化的进程寿命契约。
 */

#define BOOST_TEST_MAIN
#include <boost/test/included/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <bbt/coroutine/ExternalContext.hpp>
#include <bbt/coroutine/ExternalSync.hpp>
#include <bbt/coroutine/coroutine.hpp>

using namespace bbt::co;
using namespace bbt::co::sync;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

#if defined(__linux__)
/* 仅在测试观测窗口内统计或拦截当前线程堆分配，其余用例与线程零干预。 */
inline thread_local bool tl_alloc_watch_armed = false;
inline thread_local int tl_alloc_watch_count = 0;
inline thread_local int tl_alloc_fail_on = 0;
inline thread_local int tl_alloc_oom_hits = 0;

struct PostAdmitAllocSnapshot {
    int allocs{0};
    int oom_hits{0};
};

void ArmPostAdmitAllocWatch(int fail_on_ordinal) noexcept
{
    tl_alloc_watch_count = 0;
    tl_alloc_fail_on = fail_on_ordinal;
    tl_alloc_oom_hits = 0;
    tl_alloc_watch_armed = true;
}

PostAdmitAllocSnapshot DisarmPostAdmitAllocWatch() noexcept
{
    tl_alloc_watch_armed = false;
    return PostAdmitAllocSnapshot{tl_alloc_watch_count, tl_alloc_oom_hits};
}

constexpr int kPostAdmitExpectedWorkerAllocs =
#ifdef BBT_COROUTINE_STRINGENT_DEBUG
    1;
#else
    0;
#endif
#endif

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

void StartFixedWorkers(size_t workers)
{
    auto& cfg = *g_bbt_coroutine_config;
    cfg.m_cfg_static_thread_num = workers;
    cfg.m_cfg_processer_min_num = workers;
    cfg.m_cfg_processer_max_num = workers;
    cfg.m_cfg_static_coroutine = 0;
    cfg.m_cfg_stack_protect = false;
    cfg.m_cfg_worker_stall_warn_ms = 0;
    cfg.m_cfg_processer_auto_scale = false;
    g_scheduler->Start(bbt::co::SCHE_START_OPT_SCHE_THREAD);
}

struct CompletionCapture {
    std::mutex mutex;
    std::condition_variable cv;
    int calls{0};
    ExternalCompletionInfo last{};

    void Record(const ExternalCompletionInfo& info)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            ++calls;
            last = info;
        }
        cv.notify_all();
    }

    bool Wait(std::chrono::milliseconds budget = 5000ms)
    {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, budget, [&] { return calls > 0; });
    }
};

struct ThreadGate {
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

    explicit FunctionalExternalContext(
        std::function<ExternalAction(const ExternalResumeInput&)> r, std::function<void(ExternalDestroyReason)> d = {})
        : on_resume(std::move(r))
        , on_destroy(std::move(d))
    {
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

ExternalTaskOptions MakeFixedOptions(
    const ExternalWorkerPinToken& pin,
    const std::shared_ptr<CompletionCapture>& cap = nullptr,
    const char* desc = nullptr)
{
    ExternalTaskOptions opts{};
    opts.placement = ExternalPlacement::FixedWorker;
    opts.worker_pin = pin;
    opts.desc = desc;
    if (cap) {
        opts.on_complete = [cap](const ExternalCompletionInfo& info) {
            cap->Record(info);
        };
    }
    return opts;
}

ExternalTaskOptions MakeAnyOptions(const std::shared_ptr<CompletionCapture>& cap = nullptr, const char* desc = nullptr)
{
    ExternalTaskOptions opts{};
    opts.placement = ExternalPlacement::AnyWorker;
    opts.desc = desc;
    if (cap) {
        opts.on_complete = [cap](const ExternalCompletionInfo& info) {
            cap->Record(info);
        };
    }
    return opts;
}

struct ThrowingCopyItem {
    int value{0};
    bool throw_on_copy_assign{false};

    ThrowingCopyItem() = default;

    ThrowingCopyItem(int v, bool should_throw)
        : value(v)
        , throw_on_copy_assign(should_throw)
    {
    }

    ThrowingCopyItem(const ThrowingCopyItem&) = default;
    ThrowingCopyItem(ThrowingCopyItem&&) noexcept = default;
    ThrowingCopyItem& operator=(ThrowingCopyItem&&) noexcept = default;

    ThrowingCopyItem& operator=(const ThrowingCopyItem& other)
    {
        if (other.throw_on_copy_assign)
            throw std::runtime_error("simulated native delivery assignment failure");
        value = other.value;
        throw_on_copy_assign = other.throw_on_copy_assign;
        return *this;
    }
};

void VerifySignalFastPaths(const ExternalWorkerPinToken& pin)
{

    /**
     * 未提交的等待请求析构不得触碰信号状态或统计。
     */
    auto unused_sig = CoSignal::Create();
    const auto stats_before_unused = GetSyncStats().signal;
    {
        auto req = ExternalWaitSignal(unused_sig);
        BOOST_CHECK(req.Valid());
    }
    BOOST_CHECK_EQUAL(GetSyncStats().signal.wait_total, stats_before_unused.wait_total);
    BOOST_CHECK_EQUAL(GetSyncStats().signal.active_waiters, stats_before_unused.active_waiters);

    /**
     * 已通知信号快路直接完成；预取消与已过期期限优先于已通知快路，且预取消优先于过期。
     */
    auto pre_notified = CoSignal::Create();
    pre_notified->Notify();

    auto fast_cap = std::make_shared<CompletionCapture>();
    std::atomic<int> fast_reason{-1};
    auto fast_res = SubmitExternalTask(
        MakeFixedOptions(pin, fast_cap, "sig_fast"),
        FunctionalExternalContext([pre_notified, &fast_reason](const ExternalResumeInput& in) {
            if (in.reason == ExternalResumeReason::FirstRun)
                return ExternalAction::Wait(ExternalWaitSignal(pre_notified));
            fast_reason.store(static_cast<int>(in.reason), std::memory_order_release);
            return ExternalAction::Complete();
        }));
    BOOST_REQUIRE(fast_res.ok);
    BOOST_REQUIRE(fast_cap->Wait());
    BOOST_CHECK_EQUAL(
        fast_reason.load(std::memory_order_acquire), static_cast<int>(ExternalResumeReason::WaitCompleted));

    auto exp_cap = std::make_shared<CompletionCapture>();
    std::atomic<int> exp_reason{-1};
    auto exp_res = SubmitExternalTask(
        MakeFixedOptions(pin, exp_cap, "sig_expired_vs_notified"),
        FunctionalExternalContext([pre_notified, &exp_reason](const ExternalResumeInput& in) {
            if (in.reason == ExternalResumeReason::FirstRun) {
                WaitOptions opt{};
                opt.deadline = Clock::now() - 10ms;
                return ExternalAction::Wait(ExternalWaitSignal(pre_notified, opt));
            }
            exp_reason.store(static_cast<int>(in.reason), std::memory_order_release);
            return ExternalAction::Complete();
        }));
    BOOST_REQUIRE(exp_res.ok);
    BOOST_REQUIRE(exp_cap->Wait());
    BOOST_CHECK_EQUAL(exp_reason.load(std::memory_order_acquire), static_cast<int>(ExternalResumeReason::WaitTimedOut));

    /**
     * 先让外部任务进入首次执行并等待一个闸门，再请求取消，从而在第二轮稳定验证
     * 预取消同时压过已过期期限和已通知快路。
     */
    auto cancel_cap = std::make_shared<CompletionCapture>();
    std::atomic<int> cancel_reason{-1};
    auto step_gate = CoSignal::Create();
    ExternalCancelToken cancel_tok{};
    auto cancel_res = SubmitExternalTask(
        MakeFixedOptions(pin, cancel_cap, "sig_precancel_vs_notified"),
        FunctionalExternalContext([pre_notified, step_gate, &cancel_reason](const ExternalResumeInput& in) {
            if (in.reason == ExternalResumeReason::FirstRun)
                return ExternalAction::Wait(ExternalWaitSignal(step_gate));
            if (cancel_reason.load(std::memory_order_acquire) == -1) {
                WaitOptions opt{};
                opt.deadline = Clock::now() - 10ms;
                cancel_reason.store(-2, std::memory_order_release);
                return ExternalAction::Wait(ExternalWaitSignal(pre_notified, opt));
            }
            cancel_reason.store(static_cast<int>(in.reason), std::memory_order_release);
            return ExternalAction::Complete();
        }));
    BOOST_REQUIRE(cancel_res.ok);
    cancel_tok = cancel_res.cancel_token;
    BOOST_REQUIRE(WaitUntil([&] { return GetSyncStats().signal.active_waiters >= 1; }));
    BOOST_CHECK(cancel_tok.RequestCancel());
    BOOST_REQUIRE(cancel_cap->Wait());
    BOOST_CHECK_EQUAL(
        cancel_reason.load(std::memory_order_acquire), static_cast<int>(ExternalResumeReason::WaitCancelled));

    /**
     * 空信号指针在快路显式失败，不挂起。
     */
    auto null_cap = std::make_shared<CompletionCapture>();
    std::atomic<int> null_reason{-1};
    auto null_res = SubmitExternalTask(
        MakeFixedOptions(pin, null_cap, "sig_null"),
        FunctionalExternalContext([&null_reason](const ExternalResumeInput& in) {
            if (in.reason == ExternalResumeReason::FirstRun)
                return ExternalAction::Wait(ExternalWaitSignal(nullptr));
            null_reason.store(static_cast<int>(in.reason), std::memory_order_release);
            return ExternalAction::Complete();
        }));
    BOOST_REQUIRE(null_res.ok);
    BOOST_REQUIRE(null_cap->Wait());
    BOOST_CHECK_EQUAL(null_reason.load(std::memory_order_acquire), static_cast<int>(ExternalResumeReason::WaitFailed));
}

void RunSignalSuite(size_t worker_count)
{
    StartFixedWorkers(worker_count);
    const auto workers = g_scheduler->GetWorkerProcesserIds();
    BOOST_REQUIRE_EQUAL(workers.size(), worker_count);

    const auto worker_a = workers.front();
    const auto worker_b = workers.back();

    ExternalWorkerPinToken pin_a{};
    BOOST_REQUIRE(AcquireExternalWorkerPin(worker_a, pin_a) == ExternalWorkerPinStatus::Ok);

    /**
     * 纯外部信号等待不得向全局栈池借出或预留任何原生协程栈。
     */
    const auto stack_before = GetStackPoolStats();
    VerifySignalFastPaths(pin_a);

    auto ext_only_sig = CoSignal::Create();
    auto ext_waiter_cap = std::make_shared<CompletionCapture>();
    std::atomic<int> ext_waiter_reason{-1};
    auto ext_w = SubmitExternalTask(
        MakeFixedOptions(pin_a, ext_waiter_cap, "ext_sig_zero_stack"),
        FunctionalExternalContext([ext_only_sig, &ext_waiter_reason](const ExternalResumeInput& in) {
            if (in.reason == ExternalResumeReason::FirstRun)
                return ExternalAction::Wait(ExternalWaitSignal(ext_only_sig));
            ext_waiter_reason.store(static_cast<int>(in.reason), std::memory_order_release);
            return ExternalAction::Complete();
        }));
    BOOST_REQUIRE(ext_w.ok);
    BOOST_REQUIRE(WaitUntil([&] { return GetSyncStats().signal.active_waiters >= 1; }));

    auto ext_notifier_cap = std::make_shared<CompletionCapture>();
    auto ext_n = SubmitExternalTask(
        MakeFixedOptions(pin_a, ext_notifier_cap, "ext_sig_notify"),
        FunctionalExternalContext([ext_only_sig](const ExternalResumeInput&) {
            ext_only_sig->Notify();
            ext_only_sig->Notify();
            return ExternalAction::Complete();
        }));
    BOOST_REQUIRE(ext_n.ok);
    BOOST_REQUIRE(ext_notifier_cap->Wait());
    BOOST_REQUIRE(ext_waiter_cap->Wait());
    BOOST_CHECK_EQUAL(
        ext_waiter_reason.load(std::memory_order_acquire), static_cast<int>(ExternalResumeReason::WaitCompleted));

    const auto stack_after_ext = GetStackPoolStats();
    BOOST_CHECK_EQUAL(stack_after_ext.borrowed, stack_before.borrowed);
    BOOST_CHECK_EQUAL(stack_after_ext.pending, stack_before.pending);
    BOOST_CHECK_EQUAL(stack_after_ext.live, stack_before.live);

    /**
     * 原生 C++ 协程与多个外部执行体共享同一 CoSignal：
     * 其中一个外部等待超时、一个被取消，剩余 C++ 与外部等待者仍由 C++ Notify 一次性唤醒。
     */
    auto shared_sig = CoSignal::Create();
    std::atomic<int> cpp_wait_status{-1};
    std::atomic<bool> cpp_done{false};
    std::atomic<std::thread::id> cpp_wait_tid{};
    std::atomic<std::thread::id> ext_wait_tid{};

    g_scheduler->RegistCoroutineTaskOn(worker_b, [shared_sig, &cpp_wait_status, &cpp_done, &cpp_wait_tid]() {
        cpp_wait_tid.store(std::this_thread::get_id(), std::memory_order_release);
        const auto st = shared_sig->Wait();
        cpp_wait_status.store(static_cast<int>(st), std::memory_order_release);
        cpp_done.store(true, std::memory_order_release);
    });

    auto keep1_cap = std::make_shared<CompletionCapture>();
    auto keep2_cap = std::make_shared<CompletionCapture>();
    auto timeout_cap = std::make_shared<CompletionCapture>();
    auto cancel_cap = std::make_shared<CompletionCapture>();
    std::atomic<int> keep1_reason{-1};
    std::atomic<int> keep2_reason{-1};
    std::atomic<int> timeout_reason{-1};
    std::atomic<int> cancel_reason{-1};
    std::atomic<int> keep1_wakes{0};

    BOOST_REQUIRE(SubmitExternalTask(
                      MakeFixedOptions(pin_a, keep1_cap, "sig_keep1"),
                      FunctionalExternalContext(
                          [shared_sig, &keep1_reason, &keep1_wakes, &ext_wait_tid](const ExternalResumeInput& in) {
                              ext_wait_tid.store(std::this_thread::get_id(), std::memory_order_release);
                              if (in.reason == ExternalResumeReason::FirstRun)
                                  return ExternalAction::Wait(ExternalWaitSignal(shared_sig));
                              keep1_wakes.fetch_add(1, std::memory_order_acq_rel);
                              keep1_reason.store(static_cast<int>(in.reason), std::memory_order_release);
                              return ExternalAction::Complete();
                          }))
                      .ok);

    BOOST_REQUIRE(SubmitExternalTask(
                      MakeAnyOptions(keep2_cap, "sig_keep2"),
                      FunctionalExternalContext([shared_sig, &keep2_reason](const ExternalResumeInput& in) {
                          if (in.reason == ExternalResumeReason::FirstRun)
                              return ExternalAction::Wait(ExternalWaitSignal(shared_sig));
                          keep2_reason.store(static_cast<int>(in.reason), std::memory_order_release);
                          return ExternalAction::Complete();
                      }))
                      .ok);

    BOOST_REQUIRE(SubmitExternalTask(
                      MakeFixedOptions(pin_a, timeout_cap, "sig_timeout"),
                      FunctionalExternalContext([shared_sig, &timeout_reason](const ExternalResumeInput& in) {
                          if (in.reason == ExternalResumeReason::FirstRun) {
                              WaitOptions opt{};
                              opt.deadline = Clock::now() + 25ms;
                              return ExternalAction::Wait(ExternalWaitSignal(shared_sig, opt));
                          }
                          timeout_reason.store(static_cast<int>(in.reason), std::memory_order_release);
                          return ExternalAction::Complete();
                      }))
                      .ok);

    auto cancelled_sub = SubmitExternalTask(
        MakeFixedOptions(pin_a, cancel_cap, "sig_cancel"),
        FunctionalExternalContext([shared_sig, &cancel_reason](const ExternalResumeInput& in) {
            if (in.reason == ExternalResumeReason::FirstRun)
                return ExternalAction::Wait(ExternalWaitSignal(shared_sig));
            cancel_reason.store(static_cast<int>(in.reason), std::memory_order_release);
            return ExternalAction::Complete();
        }));
    BOOST_REQUIRE(cancelled_sub.ok);

    BOOST_REQUIRE(WaitUntil([&] { return GetSyncStats().signal.active_waiters >= 5; }));
    BOOST_CHECK(cancelled_sub.cancel_token.RequestCancel());
    BOOST_REQUIRE(cancel_cap->Wait());
    BOOST_REQUIRE(timeout_cap->Wait());
    BOOST_CHECK_EQUAL(
        cancel_reason.load(std::memory_order_acquire), static_cast<int>(ExternalResumeReason::WaitCancelled));
    BOOST_CHECK_EQUAL(
        timeout_reason.load(std::memory_order_acquire), static_cast<int>(ExternalResumeReason::WaitTimedOut));

    /**
     * 取消与超时摘除各自节点后，其余三个等待者仍保持挂起，直至 C++ 协程广播通知。
     */
    BOOST_CHECK(!cpp_done.load(std::memory_order_acquire));
    BOOST_CHECK_EQUAL(keep1_wakes.load(std::memory_order_acquire), 0);

    std::atomic<bool> cpp_notified{false};
    g_scheduler->RegistCoroutineTaskOn(worker_b, [shared_sig, &cpp_notified]() {
        shared_sig->Notify();
        shared_sig->Notify();
        cpp_notified.store(true, std::memory_order_release);
    });

    BOOST_REQUIRE(WaitUntil([&] { return cpp_notified.load(std::memory_order_acquire); }));
    BOOST_REQUIRE(WaitUntil([&] { return cpp_done.load(std::memory_order_acquire); }));
    BOOST_REQUIRE(keep1_cap->Wait());
    BOOST_REQUIRE(keep2_cap->Wait());

    BOOST_CHECK_EQUAL(cpp_wait_status.load(std::memory_order_acquire), static_cast<int>(WaitStatus::Completed));
    BOOST_CHECK_EQUAL(keep1_wakes.load(std::memory_order_acquire), 1);
    BOOST_CHECK_EQUAL(
        keep1_reason.load(std::memory_order_acquire), static_cast<int>(ExternalResumeReason::WaitCompleted));
    BOOST_CHECK_EQUAL(
        keep2_reason.load(std::memory_order_acquire), static_cast<int>(ExternalResumeReason::WaitCompleted));

    /**
     * 反向路径：原生 C++ 协程等待由外部切片 Notify 的 CoSignal。
     */
    auto rev_sig = CoSignal::Create();
    std::atomic<int> rev_cpp_status{-1};
    std::atomic<bool> rev_cpp_done{false};
    std::atomic<std::thread::id> rev_cpp_tid{};
    std::atomic<std::thread::id> rev_ext_tid{};

    g_scheduler->RegistCoroutineTaskOn(worker_b, [rev_sig, &rev_cpp_status, &rev_cpp_done, &rev_cpp_tid]() {
        rev_cpp_tid.store(std::this_thread::get_id(), std::memory_order_release);
        rev_cpp_status.store(static_cast<int>(rev_sig->Wait()), std::memory_order_release);
        rev_cpp_done.store(true, std::memory_order_release);
    });
    BOOST_REQUIRE(WaitUntil([&] { return GetSyncStats().signal.active_waiters >= 1; }));

    auto rev_ext_cap = std::make_shared<CompletionCapture>();
    BOOST_REQUIRE(SubmitExternalTask(
                      MakeFixedOptions(pin_a, rev_ext_cap, "sig_rev_notify"),
                      FunctionalExternalContext([rev_sig, &rev_ext_tid](const ExternalResumeInput&) {
                          rev_ext_tid.store(std::this_thread::get_id(), std::memory_order_release);
                          rev_sig->Notify();
                          return ExternalAction::Complete();
                      }))
                      .ok);
    BOOST_REQUIRE(rev_ext_cap->Wait());
    BOOST_REQUIRE(WaitUntil([&] { return rev_cpp_done.load(std::memory_order_acquire); }));
    BOOST_CHECK_EQUAL(rev_cpp_status.load(std::memory_order_acquire), static_cast<int>(WaitStatus::Completed));
    if (worker_count >= 2) {
        BOOST_CHECK(rev_cpp_tid.load(std::memory_order_acquire) != rev_ext_tid.load(std::memory_order_acquire));
    }

    /**
     * 并发竞态抽压：多轮外部取消、超时与广播并发，验证活动等待计数归零。
     */
    for (int round = 0; round < 16; ++round) {
        auto sig = CoSignal::Create();
        auto c1 = std::make_shared<CompletionCapture>();
        auto c2 = std::make_shared<CompletionCapture>();
        auto sub1 = SubmitExternalTask(
            MakeFixedOptions(pin_a, c1, "sig_race_cancel"),
            FunctionalExternalContext([sig](const ExternalResumeInput& in) {
                if (in.reason == ExternalResumeReason::FirstRun)
                    return ExternalAction::Wait(ExternalWaitSignal(sig));
                return ExternalAction::Complete();
            }));
        auto sub2 = SubmitExternalTask(
            MakeAnyOptions(c2, "sig_race_timeout"), FunctionalExternalContext([sig](const ExternalResumeInput& in) {
                if (in.reason == ExternalResumeReason::FirstRun) {
                    WaitOptions opt{};
                    opt.deadline = Clock::now() + 5ms;
                    return ExternalAction::Wait(ExternalWaitSignal(sig, opt));
                }
                return ExternalAction::Complete();
            }));
        BOOST_REQUIRE(sub1.ok && sub2.ok);
        if (round % 2 == 0) {
            sub1.cancel_token.RequestCancel();
            sig->Notify();
        } else {
            sig->Notify();
            sub1.cancel_token.RequestCancel();
        }
        BOOST_REQUIRE(c1->Wait());
        BOOST_REQUIRE(c2->Wait());
    }

    BOOST_REQUIRE(WaitUntil([&] { return GetSyncStats().signal.active_waiters == 0; }));
    BOOST_CHECK(ReleaseExternalWorkerPin(pin_a) == ExternalWorkerPinStatus::Ok);
}

} // namespace

#if defined(__linux__)
void* operator new(std::size_t n)
{
    if (tl_alloc_watch_armed) {
        const int ordinal = ++tl_alloc_watch_count;
        if (tl_alloc_fail_on > 0 && ordinal == tl_alloc_fail_on) {
            ++tl_alloc_oom_hits;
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

BOOST_AUTO_TEST_SUITE(external_sync)

BOOST_AUTO_TEST_CASE(signal_w1)
{
    RunSignalSuite(1);
}

BOOST_AUTO_TEST_CASE(signal_w2)
{
    RunSignalSuite(2);
}

BOOST_AUTO_TEST_CASE(mutex_contention)
{
    StartFixedWorkers(2);
    const auto workers = g_scheduler->GetWorkerProcesserIds();
    BOOST_REQUIRE_EQUAL(workers.size(), 2u);
    const auto worker_a = workers[0];
    const auto worker_b = workers[1];

    ExternalWorkerPinToken pin_a{};
    BOOST_REQUIRE(AcquireExternalWorkerPin(worker_a, pin_a) == ExternalWorkerPinStatus::Ok);

    /**
     * 1. TryLockExternalMutex 上下文与非法参数边界，以及导出 DSO 类型标签校验。
     */
    const void* mutex_tag = detail::ExternalWaitResultTypeTag<ExternalMutexLease>::Tag();
    const void* write_tag = detail::ExternalWaitResultTypeTag<ExternalChannelWriteResult>::Tag();
    const void* select_tag = detail::ExternalWaitResultTypeTag<ExternalSelectResult>::Tag();
    BOOST_CHECK(mutex_tag != nullptr);
    BOOST_CHECK(write_tag != nullptr);
    BOOST_CHECK(select_tag != nullptr);
    BOOST_CHECK(mutex_tag == detail::ExternalMutexLeaseTypeTag());
    BOOST_CHECK(write_tag == detail::ExternalChannelWriteResultTypeTag());
    BOOST_CHECK(select_tag == detail::ExternalSelectResultTypeTag());
    BOOST_CHECK(mutex_tag != write_tag);
    BOOST_CHECK(mutex_tag != select_tag);
    BOOST_CHECK(write_tag != select_tag);

    auto mutex = CoMutex::Create();
    {
        ExternalMutexLease lease;
        BOOST_CHECK(TryLockExternalMutex(mutex, lease) == ExternalMutexTryStatus::InvalidContext);
        BOOST_CHECK(!lease.Valid());
        BOOST_CHECK(lease.Unlock() == ExternalMutexUnlockStatus::InvalidLease);
    }

    std::atomic<int> native_try_status{-1};
    std::atomic<bool> native_try_done{false};
    g_scheduler->RegistCoroutineTaskOn(worker_b, [mutex, &native_try_status, &native_try_done]() {
        ExternalMutexLease lease;
        native_try_status.store(static_cast<int>(TryLockExternalMutex(mutex, lease)), std::memory_order_release);
        native_try_done.store(true, std::memory_order_release);
    });
    BOOST_REQUIRE(WaitUntil([&] { return native_try_done.load(std::memory_order_acquire); }));
    BOOST_CHECK_EQUAL(
        native_try_status.load(std::memory_order_acquire), static_cast<int>(ExternalMutexTryStatus::InvalidContext));

    /**
     * 2. 同任务重入、空锁、错协程释放、重复释放、活跃 lease 复用与 Timed/Blocking 校验。
     */
    auto mutex_b = CoMutex::Create();
    auto lease_holder = std::make_shared<ExternalMutexLease>();
    auto api_cap = std::make_shared<CompletionCapture>();
    std::atomic<bool> api_ok{false};
    auto wrong_cap = std::make_shared<CompletionCapture>();
    std::atomic<int> wrong_unlock_status{-1};
    auto hold_gate = CoSignal::Create();
    auto release_gate = CoSignal::Create();

    BOOST_REQUIRE(SubmitExternalTask(
                      MakeFixedOptions(pin_a, api_cap, "mutex_api_owner"),
                      FunctionalExternalContext([mutex, mutex_b, lease_holder, hold_gate, release_gate, &api_ok](
                                                    const ExternalResumeInput& in) {
                          if (in.reason == ExternalResumeReason::FirstRun) {
                              ExternalMutexLease dummy;
                              if (TryLockExternalMutex(nullptr, dummy) != ExternalMutexTryStatus::InvalidMutex)
                                  return ExternalAction::Fail("null mutex should return InvalidMutex");
                              if (TryLockExternalMutex(mutex, *lease_holder) != ExternalMutexTryStatus::Acquired)
                                  return ExternalAction::Fail("first TryLock should acquire");
                              if (!lease_holder->Valid() || lease_holder->OwnerId() != in.id
                                  || lease_holder->Generation() == 0)
                                  return ExternalAction::Fail("lease metadata invalid");
                              ExternalMutexLease dup;
                              if (TryLockExternalMutex(mutex, dup) != ExternalMutexTryStatus::ReentryRejected)
                                  return ExternalAction::Fail("same coroutine TryLock should reject reentry");
                              hold_gate->Notify();
                              return ExternalAction::Wait(ExternalWaitMutexLock(mutex));
                          }

                          /**
                 * 上一轮是同任务阻塞重入：必须以 WaitFailed(-2) 拒绝，且原锁仍由本任务持有。
                 */
                          if (in.reason == ExternalResumeReason::WaitFailed && in.error_code == -2) {
                              return ExternalAction::Wait(ExternalWaitSignal(release_gate));
                          }
                          if (in.reason == ExternalResumeReason::WaitCompleted) {
                              if (lease_holder->Unlock() != ExternalMutexUnlockStatus::Ok)
                                  return ExternalAction::Fail("owner Unlock failed");
                              if (lease_holder->Unlock() != ExternalMutexUnlockStatus::AlreadyReleased)
                                  return ExternalAction::Fail("second Unlock should return AlreadyReleased");

                              /**
                     * 验证 TryLock 复用非空 lease 时能安全释放旧锁并持有新锁。
                     */
                              ExternalMutexLease reusable;
                              if (TryLockExternalMutex(mutex, reusable) != ExternalMutexTryStatus::Acquired)
                                  return ExternalAction::Fail("reacquire mutex failed");
                              if (TryLockExternalMutex(mutex_b, reusable) != ExternalMutexTryStatus::Acquired)
                                  return ExternalAction::Fail("reuse lease for mutex_b failed");
                              ExternalMutexLease check_a;
                              if (TryLockExternalMutex(mutex, check_a) != ExternalMutexTryStatus::Acquired)
                                  return ExternalAction::Fail("old mutex should be released after lease overwrite");
                              if (check_a.Unlock() != ExternalMutexUnlockStatus::Ok
                                  || reusable.Unlock() != ExternalMutexUnlockStatus::Ok)
                                  return ExternalAction::Fail("cleanup unlock failed");
                              api_ok.store(true, std::memory_order_release);
                              return ExternalAction::Complete();
                          }
                          return ExternalAction::Fail("unexpected resume state in mutex_api_owner");
                      }))
                      .ok);

    BOOST_REQUIRE(SubmitExternalTask(
                      MakeFixedOptions(pin_a, wrong_cap, "mutex_wrong_unlocker"),
                      FunctionalExternalContext([mutex, lease_holder, hold_gate, release_gate, &wrong_unlock_status](
                                                    const ExternalResumeInput& in) {
                          if (in.reason == ExternalResumeReason::FirstRun)
                              return ExternalAction::Wait(ExternalWaitSignal(hold_gate));
                          ExternalMutexLease other_try;
                          if (TryLockExternalMutex(mutex, other_try) != ExternalMutexTryStatus::Busy)
                              return ExternalAction::Fail("other coroutine TryLock should observe Busy");
                          const auto st = lease_holder->Unlock();
                          wrong_unlock_status.store(static_cast<int>(st), std::memory_order_release);

                          /**
                               * 错协程 Unlock 不得释放锁：再次 TryLock 仍必须返回 Busy。
                               */
                          if (TryLockExternalMutex(mutex, other_try) != ExternalMutexTryStatus::Busy)
                              return ExternalAction::Fail("wrong coroutine unlock must not release mutex");
                          release_gate->Notify();
                          return ExternalAction::Complete();
                      }))
                      .ok);

    BOOST_REQUIRE(wrong_cap->Wait());
    BOOST_REQUIRE(api_cap->Wait());
    BOOST_CHECK_EQUAL(
        wrong_unlock_status.load(std::memory_order_acquire),
        static_cast<int>(ExternalMutexUnlockStatus::WrongCoroutine));
    BOOST_CHECK(api_ok.load(std::memory_order_acquire));

    /**
     * 3. 跨 Worker 真实竞争：Worker B 的 C++ 协程与固定在 Worker A 的两个外部协程
     *    跨让出竞争同一 CoMutex，校验严格互斥与物理线程分离。
     */
    constexpr int kRoundsPerActor = 24;
    std::atomic<int> in_cs{0};
    std::atomic<int> overlap_detected{0};
    std::atomic<int> total_entries{0};
    std::atomic<std::thread::id> cpp_tid{};
    std::atomic<std::thread::id> ext1_tid{};
    std::atomic<std::thread::id> ext2_tid{};
    std::atomic<bool> cpp_contend_done{false};

    g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
        cpp_tid.store(std::this_thread::get_id(), std::memory_order_release);
        for (int i = 0; i < kRoundsPerActor; ++i) {
            mutex->Lock();
            if (in_cs.fetch_add(1, std::memory_order_acq_rel) != 0)
                overlap_detected.fetch_add(1, std::memory_order_relaxed);
            total_entries.fetch_add(1, std::memory_order_relaxed);
            bbtco_yield;
            if (in_cs.fetch_sub(1, std::memory_order_acq_rel) != 1)
                overlap_detected.fetch_add(1, std::memory_order_relaxed);
            mutex->UnLock();
            bbtco_yield;
        }
        cpp_contend_done.store(true, std::memory_order_release);
    });

    auto make_contender = [&](std::atomic<std::thread::id>& out_tid, const std::shared_ptr<CompletionCapture>& cap) {
        struct State {
            int round{0};
            bool holding{false};
            ExternalMutexLease lease;
        };
        auto st = std::make_shared<State>();
        return SubmitExternalTask(
            MakeFixedOptions(pin_a, cap, "mutex_ext_contender"),
            FunctionalExternalContext(
                [mutex, st, &out_tid, &in_cs, &overlap_detected, &total_entries](const ExternalResumeInput& in) {
                    out_tid.store(std::this_thread::get_id(), std::memory_order_release);
                    if (in.reason == ExternalResumeReason::FirstRun)
                        return ExternalAction::Wait(ExternalWaitMutexLock(mutex));
                    if (!st->holding) {
                        if (in.reason != ExternalResumeReason::WaitCompleted)
                            return ExternalAction::Fail("expected lock acquisition");
                        auto* lease = in.wait_result.TryGet<ExternalMutexLease>();
                        if (!lease || !lease->Valid())
                            return ExternalAction::Fail("missing lease in wait_result");
                        st->lease = std::move(*lease);
                        st->holding = true;
                        if (in_cs.fetch_add(1, std::memory_order_acq_rel) != 0)
                            overlap_detected.fetch_add(1, std::memory_order_relaxed);
                        total_entries.fetch_add(1, std::memory_order_relaxed);
                        return ExternalAction::Ready();
                    }
                    if (in_cs.fetch_sub(1, std::memory_order_acq_rel) != 1)
                        overlap_detected.fetch_add(1, std::memory_order_relaxed);
                    if (st->lease.Unlock() != ExternalMutexUnlockStatus::Ok)
                        return ExternalAction::Fail("unlock failed in contender");
                    st->holding = false;
                    if (++st->round >= kRoundsPerActor)
                        return ExternalAction::Complete();
                    return ExternalAction::Wait(ExternalWaitMutexLock(mutex));
                }));
    };

    auto ext_c1_cap = std::make_shared<CompletionCapture>();
    auto ext_c2_cap = std::make_shared<CompletionCapture>();
    BOOST_REQUIRE(make_contender(ext1_tid, ext_c1_cap).ok);
    BOOST_REQUIRE(make_contender(ext2_tid, ext_c2_cap).ok);
    BOOST_REQUIRE(WaitUntil([&] { return cpp_contend_done.load(std::memory_order_acquire); }));
    BOOST_REQUIRE(ext_c1_cap->Wait());
    BOOST_REQUIRE(ext_c2_cap->Wait());

    BOOST_CHECK_EQUAL(overlap_detected.load(std::memory_order_acquire), 0);
    BOOST_CHECK_EQUAL(total_entries.load(std::memory_order_acquire), kRoundsPerActor * 3);
    BOOST_CHECK(ext1_tid.load(std::memory_order_acquire) == ext2_tid.load(std::memory_order_acquire));
    BOOST_CHECK(cpp_tid.load(std::memory_order_acquire) != ext1_tid.load(std::memory_order_acquire));

    /**
     * 4. 限时加锁：已过期期限与忙等超时返回 WaitTimedOut，空锁返回 WaitFailed，期限前释放则获锁。
     */
    auto null_mutex_cap = std::make_shared<CompletionCapture>();
    std::atomic<int> null_mutex_step{0};
    std::atomic<bool> null_and_past_ok{false};
    BOOST_REQUIRE(
        SubmitExternalTask(
            MakeFixedOptions(pin_a, null_mutex_cap, "mutex_null_and_past"),
            FunctionalExternalContext([mutex, &null_mutex_step, &null_and_past_ok](const ExternalResumeInput& in) {
                const int s = null_mutex_step.fetch_add(1, std::memory_order_acq_rel);
                if (s == 0)
                    return ExternalAction::Wait(ExternalWaitMutexLock(nullptr));
                if (s == 1) {
                    if (in.reason != ExternalResumeReason::WaitFailed)
                        return ExternalAction::Fail("null mutex wait must fail");
                    return ExternalAction::Wait(ExternalWaitMutexTryLock(mutex, Clock::now() - 10ms));
                }
                if (in.reason == ExternalResumeReason::WaitTimedOut)
                    null_and_past_ok.store(true, std::memory_order_release);
                return ExternalAction::Complete();
            }))
            .ok);
    BOOST_REQUIRE(null_mutex_cap->Wait());
    BOOST_CHECK(null_and_past_ok.load(std::memory_order_acquire));

    auto timed_mutex = CoMutex::Create();
    auto holder_release = CoSignal::Create();
    auto holder_acquired = CoSignal::Create();
    std::atomic<bool> timed_holder_done{false};

    g_scheduler->RegistCoroutineTaskOn(worker_b, [timed_mutex, holder_acquired, holder_release, &timed_holder_done]() {
        timed_mutex->Lock();
        holder_acquired->Notify();
        holder_release->Wait();
        timed_mutex->UnLock();
        timed_holder_done.store(true, std::memory_order_release);
    });

    auto timed_cap = std::make_shared<CompletionCapture>();
    std::atomic<int> timed_stage{0};
    std::atomic<bool> timed_ok{false};
    BOOST_REQUIRE(SubmitExternalTask(
                      MakeFixedOptions(pin_a, timed_cap, "mutex_timed"),
                      FunctionalExternalContext([timed_mutex, holder_acquired, holder_release, &timed_stage, &timed_ok](
                                                    const ExternalResumeInput& in) {
                          const int step = timed_stage.load(std::memory_order_acquire);
                          if (step == 0) {
                              timed_stage.store(1, std::memory_order_release);
                              return ExternalAction::Wait(ExternalWaitSignal(holder_acquired));
                          }
                          if (step == 1) {
                              timed_stage.store(2, std::memory_order_release);
                              return ExternalAction::Wait(ExternalWaitMutexTryLock(timed_mutex, Clock::now() + 25ms));
                          }
                          if (step == 2) {
                              if (in.reason != ExternalResumeReason::WaitTimedOut)
                                  return ExternalAction::Fail("expected timeout while mutex held");
                              timed_stage.store(3, std::memory_order_release);
                              holder_release->Notify();
                              return ExternalAction::Wait(ExternalWaitMutexTryLock(timed_mutex, Clock::now() + 2000ms));
                          }
                          if (in.reason != ExternalResumeReason::WaitCompleted)
                              return ExternalAction::Fail("expected acquire before deadline");
                          auto* lease = in.wait_result.TryGet<ExternalMutexLease>();
                          if (!lease || !lease->Valid() || lease->Unlock() != ExternalMutexUnlockStatus::Ok)
                              return ExternalAction::Fail("timed acquire lease invalid");
                          timed_ok.store(true, std::memory_order_release);
                          return ExternalAction::Complete();
                      }))
                      .ok);
    BOOST_REQUIRE(timed_cap->Wait());
    BOOST_REQUIRE(WaitUntil([&] { return timed_holder_done.load(std::memory_order_acquire); }));
    BOOST_CHECK(timed_ok.load(std::memory_order_acquire));

    /**
     * 5. 唤醒后被抢占自动重入：用固定在 Worker A 的闸门任务挡住 E1 的恢复，
     *    让 Worker B 释放后立刻重抢，确认 E1 不向执行体暴露虚假唤醒，待锁真正空闲后才获锁。
     */
    auto preempt_mutex = CoMutex::Create();
    auto preempt_gate = std::make_shared<ThreadGate>();
    auto preempt_step1 = CoSignal::Create();
    auto preempt_step2 = CoSignal::Create();
    auto preempt_step3 = CoSignal::Create();
    std::atomic<int> preempt_resumes{0};
    std::atomic<bool> preempt_got_lock{false};
    auto preempt_waiter_cap = std::make_shared<CompletionCapture>();
    auto preempt_blocker_cap = std::make_shared<CompletionCapture>();
    std::atomic<bool> preempt_cpp_done{false};

    g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
        preempt_mutex->Lock();
        preempt_step1->Notify();
        preempt_step2->Wait();

        /**
         * 此时 Worker A 正被 blocker 挡在闸门上；UnLock 唤醒 E1 后立即重锁，
         * 构造确定的「已唤醒但锁已被抢占」窗口。
         */
        preempt_mutex->UnLock();
        preempt_mutex->Lock();
        preempt_gate->Open();
        preempt_step3->Wait();
        preempt_mutex->UnLock();
        preempt_cpp_done.store(true, std::memory_order_release);
    });

    BOOST_REQUIRE(SubmitExternalTask(
                      MakeFixedOptions(pin_a, preempt_waiter_cap, "mutex_preempt_waiter"),
                      FunctionalExternalContext([preempt_mutex, preempt_step1, &preempt_resumes, &preempt_got_lock](
                                                    const ExternalResumeInput& in) {
                          preempt_resumes.fetch_add(1, std::memory_order_acq_rel);
                          if (in.reason == ExternalResumeReason::FirstRun)
                              return ExternalAction::Wait(ExternalWaitSignal(preempt_step1));
                          if (preempt_resumes.load(std::memory_order_acquire) == 2)
                              return ExternalAction::Wait(ExternalWaitMutexLock(preempt_mutex));
                          auto* lease = in.wait_result.TryGet<ExternalMutexLease>();
                          if (in.reason == ExternalResumeReason::WaitCompleted && lease && lease->Valid()) {
                              preempt_got_lock.store(
                                  lease->Unlock() == ExternalMutexUnlockStatus::Ok, std::memory_order_release);
                          }
                          return ExternalAction::Complete();
                      }))
                      .ok);

    BOOST_REQUIRE(WaitUntil([&] {
        return preempt_resumes.load(std::memory_order_acquire) == 2 && GetSyncStats().mutex.active_waiters >= 1;
    }));
    BOOST_REQUIRE(SubmitExternalTask(
                      MakeFixedOptions(pin_a, preempt_blocker_cap, "mutex_preempt_blocker"),
                      FunctionalExternalContext([preempt_gate](const ExternalResumeInput&) {
                          preempt_gate->Pass();
                          return ExternalAction::Complete();
                      }))
                      .ok);
    BOOST_REQUIRE(preempt_gate->WaitEntered());
    preempt_step2->Notify();
    BOOST_REQUIRE(preempt_blocker_cap->Wait());

    /**
     * blocker 已放开 Worker A，E1 完成了 OnWake -> Rearm，但锁仍由 C++ 持有，
     * 因此 E1 的 Resume 次数必须停在 2（绝不向脚本吐出中间唤醒）。
     */
    std::this_thread::sleep_for(25ms);
    BOOST_CHECK_EQUAL(preempt_resumes.load(std::memory_order_acquire), 2);
    preempt_step3->Notify();
    BOOST_REQUIRE(preempt_waiter_cap->Wait());
    BOOST_REQUIRE(WaitUntil([&] { return preempt_cpp_done.load(std::memory_order_acquire); }));
    BOOST_CHECK_EQUAL(preempt_resumes.load(std::memory_order_acquire), 3);
    BOOST_CHECK(preempt_got_lock.load(std::memory_order_acquire));

    /**
     * 6. 接力棒移交（取消与超时）：A 拿到唤醒后在进入 OnWake 前取消或到期，
     *    必须补发唤醒，让队尾原生 C++ 后继 B 顺利获锁而不悬挂。
     */
    auto run_baton_case = [&](bool test_timeout) {
        auto baton_mutex = CoMutex::Create();
        auto blocker_gate = std::make_shared<ThreadGate>();
        auto locked_sig = CoSignal::Create();
        auto unlock_sig = CoSignal::Create();
        std::atomic<bool> c2_entered{false};
        std::atomic<bool> c2_acquired{false};
        std::atomic<bool> holder_done{false};
        std::atomic<int> ext_a_reason{-1};
        auto ext_a_cap = std::make_shared<CompletionCapture>();
        auto blocker_cap = std::make_shared<CompletionCapture>();

        g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
            baton_mutex->Lock();
            locked_sig->Notify();
            unlock_sig->Wait();
            baton_mutex->UnLock();
            holder_done.store(true, std::memory_order_release);
        });

        auto sub_a = SubmitExternalTask(
            MakeFixedOptions(pin_a, ext_a_cap, "mutex_baton_a"),
            FunctionalExternalContext(
                [baton_mutex, locked_sig, test_timeout, &ext_a_reason](const ExternalResumeInput& in) {
                    if (in.reason == ExternalResumeReason::FirstRun)
                        return ExternalAction::Wait(ExternalWaitSignal(locked_sig));
                    if (ext_a_reason.load(std::memory_order_acquire) == -1) {
                        ext_a_reason.store(-2, std::memory_order_release);
                        if (test_timeout)
                            return ExternalAction::Wait(ExternalWaitMutexTryLock(baton_mutex, Clock::now() + 30ms));
                        return ExternalAction::Wait(ExternalWaitMutexLock(baton_mutex));
                    }
                    ext_a_reason.store(static_cast<int>(in.reason), std::memory_order_release);
                    return ExternalAction::Complete();
                }));
        BOOST_REQUIRE(sub_a.ok);
        BOOST_REQUIRE(WaitUntil([&] {
            return ext_a_reason.load(std::memory_order_acquire) == -2 && GetSyncStats().mutex.active_waiters >= 1;
        }));

        /**
         * 后继 C++ 协程在 A 之后入队，确保 UnLock 的唤醒先命中 A。
         */
        const auto active_before_c2 = GetSyncStats().mutex.active_waiters;
        g_scheduler->RegistCoroutineTaskOn(worker_b, [baton_mutex, &c2_entered, &c2_acquired]() {
            c2_entered.store(true, std::memory_order_release);
            baton_mutex->Lock();
            c2_acquired.store(true, std::memory_order_release);
            baton_mutex->UnLock();
        });
        BOOST_REQUIRE(WaitUntil([&] {
            return c2_entered.load(std::memory_order_acquire)
                   && GetSyncStats().mutex.active_waiters >= active_before_c2 + 1;
        }));

        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, blocker_cap, "mutex_baton_blocker"),
                          FunctionalExternalContext([blocker_gate](const ExternalResumeInput&) {
                              blocker_gate->Pass();
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(blocker_gate->WaitEntered());

        unlock_sig->Notify();
        BOOST_REQUIRE(WaitUntil([&] { return holder_done.load(std::memory_order_acquire); }));
        if (test_timeout)
            std::this_thread::sleep_for(45ms);
        else
            BOOST_CHECK(sub_a.cancel_token.RequestCancel());

        blocker_gate->Open();
        BOOST_REQUIRE(blocker_cap->Wait());
        BOOST_REQUIRE(ext_a_cap->Wait());
        BOOST_REQUIRE(WaitUntil([&] { return c2_acquired.load(std::memory_order_acquire); }));
        BOOST_CHECK_EQUAL(
            ext_a_reason.load(std::memory_order_acquire),
            static_cast<int>(test_timeout ? ExternalResumeReason::WaitTimedOut : ExternalResumeReason::WaitCancelled));
    };

    run_baton_case(false);
    run_baton_case(true);

    /**
     * 7. 未显式释放的 lease 在 Fail、未捕获异常与丢弃 wait_result 时自动释放，
     *    且必须在 Resume 返回时立即回收（不滞留到 on_complete 或下一轮 Wait）。
     */
    auto auto_release_mutex = CoMutex::Create();
    for (int mode = 0; mode < 3; ++mode) {
        auto cap = std::make_shared<CompletionCapture>();
        std::atomic<bool> observed_free_in_on_complete{false};
        ExternalTaskOptions opts = MakeFixedOptions(pin_a, nullptr, "mutex_auto_release");
        opts.on_complete =
            [cap, auto_release_mutex, &observed_free_in_on_complete](const ExternalCompletionInfo& info) {
                ExternalMutexLease probe_lease;
                if (TryLockExternalMutex(auto_release_mutex, probe_lease) == ExternalMutexTryStatus::Acquired
                    && probe_lease.Unlock() == ExternalMutexUnlockStatus::Ok) {
                    observed_free_in_on_complete.store(true, std::memory_order_release);
                }
                cap->Record(info);
            };

        auto sub = SubmitExternalTask(
            opts, FunctionalExternalContext([auto_release_mutex, mode](const ExternalResumeInput& in) {
                if (in.reason == ExternalResumeReason::FirstRun)
                    return ExternalAction::Wait(ExternalWaitMutexLock(auto_release_mutex));
                auto* lease = in.wait_result.TryGet<ExternalMutexLease>();
                if (!lease || !lease->Valid())
                    return ExternalAction::Fail("missing lease");
                if (mode == 0)
                    return ExternalAction::Fail("simulated task fail with held lease");
                if (mode == 1)
                    throw std::runtime_error("simulated exception with held lease");
                return ExternalAction::Complete();
            }));
        BOOST_REQUIRE(sub.ok);
        BOOST_REQUIRE(cap->Wait());

        std::atomic<bool> cpp_got{false};
        g_scheduler->RegistCoroutineTaskOn(worker_b, [auto_release_mutex, &cpp_got]() {
            auto_release_mutex->Lock();
            cpp_got.store(true, std::memory_order_release);
            auto_release_mutex->UnLock();
        });
        BOOST_REQUIRE(WaitUntil([&] { return cpp_got.load(std::memory_order_acquire); }));
        BOOST_CHECK_MESSAGE(
            observed_free_in_on_complete.load(std::memory_order_acquire),
            "mode=" << mode << ": unmoved lease in wait_result must release before on_complete");
    }

    /**
     * 丢弃 wait_result 中的 lease 后立刻在下一轮重新等待同一把锁：
     * wait_result 寿命只覆盖单次 Resume，下一轮加锁不应误判为重入。
     */
    auto drop_reacquire_cap = std::make_shared<CompletionCapture>();
    std::atomic<int> drop_step{0};
    std::atomic<int> drop_second_reason{-1};
    BOOST_REQUIRE(SubmitExternalTask(
                      MakeFixedOptions(pin_a, drop_reacquire_cap, "mutex_drop_then_reacquire"),
                      FunctionalExternalContext(
                          [auto_release_mutex, &drop_step, &drop_second_reason](const ExternalResumeInput& in) {
                              const int s = drop_step.fetch_add(1, std::memory_order_acq_rel);
                              if (s == 0)
                                  return ExternalAction::Wait(ExternalWaitMutexLock(auto_release_mutex));
                              if (s == 1)
                                  return ExternalAction::Wait(ExternalWaitMutexLock(auto_release_mutex));
                              drop_second_reason.store(static_cast<int>(in.reason), std::memory_order_release);
                              if (auto* lease = in.wait_result.TryGet<ExternalMutexLease>(); lease && lease->Valid())
                                  lease->Unlock();
                              return ExternalAction::Complete();
                          }))
                      .ok);
    BOOST_REQUIRE(drop_reacquire_cap->Wait());
    BOOST_CHECK_EQUAL(
        drop_second_reason.load(std::memory_order_acquire), static_cast<int>(ExternalResumeReason::WaitCompleted));

    /**
     * 8. 覆盖活跃 lease 释放旧锁唤醒等待者：复用持有 m1 的 lease 对 m2 执行 TryLockExternalMutex，
     *    确认 m1 锁外释放并唤醒排队中的原生 C++ 协程，同时 m2 正常获锁无死锁。
     */
    {
        auto m1 = CoMutex::Create();
        auto m2 = CoMutex::Create();
        auto m1_locked_sig = CoSignal::Create();
        auto m1_waiter_queued_sig = CoSignal::Create();
        std::atomic<bool> cpp_m1_acquired{false};
        std::atomic<bool> overwrite_ok{false};
        auto ov_cap = std::make_shared<CompletionCapture>();
        auto ov_lease = std::make_shared<ExternalMutexLease>();

        BOOST_REQUIRE(
            SubmitExternalTask(
                MakeFixedOptions(pin_a, ov_cap, "mutex_lease_overwrite_wake"),
                FunctionalExternalContext([m1, m2, m1_locked_sig, m1_waiter_queued_sig, ov_lease, &overwrite_ok](
                                              const ExternalResumeInput& in) {
                    if (in.reason == ExternalResumeReason::FirstRun) {
                        if (TryLockExternalMutex(m1, *ov_lease) != ExternalMutexTryStatus::Acquired)
                            return ExternalAction::Fail("acquire m1 failed");
                        m1_locked_sig->Notify();
                        return ExternalAction::Wait(ExternalWaitSignal(m1_waiter_queued_sig));
                    }
                    if (TryLockExternalMutex(m2, *ov_lease) != ExternalMutexTryStatus::Acquired)
                        return ExternalAction::Fail("overwrite lease with m2 failed");
                    if (!ov_lease->Valid() || ov_lease->Unlock() != ExternalMutexUnlockStatus::Ok)
                        return ExternalAction::Fail("unlock m2 failed");
                    overwrite_ok.store(true, std::memory_order_release);
                    return ExternalAction::Complete();
                }))
                .ok);

        const auto active_before_m1_wait = GetSyncStats().mutex.active_waiters;
        g_scheduler->RegistCoroutineTaskOn(worker_b, [m1, m1_locked_sig, &cpp_m1_acquired]() {
            m1_locked_sig->Wait();
            m1->Lock();
            cpp_m1_acquired.store(true, std::memory_order_release);
            m1->UnLock();
        });
        BOOST_REQUIRE(WaitUntil([&] { return GetSyncStats().mutex.active_waiters >= active_before_m1_wait + 1; }));
        m1_waiter_queued_sig->Notify();
        BOOST_REQUIRE(ov_cap->Wait());
        BOOST_REQUIRE(WaitUntil([&] { return cpp_m1_acquired.load(std::memory_order_acquire); }));
        BOOST_CHECK(overwrite_ok.load(std::memory_order_acquire));
    }

    BOOST_REQUIRE(WaitUntil([&] { return GetSyncStats().mutex.active_waiters == 0; }));
    BOOST_CHECK(ReleaseExternalWorkerPin(pin_a) == ExternalWorkerPinStatus::Ok);
}

BOOST_AUTO_TEST_CASE(chan_zero)
{
    StartFixedWorkers(2);
    const auto workers = g_scheduler->GetWorkerProcesserIds();
    BOOST_REQUIRE_EQUAL(workers.size(), 2u);
    const auto worker_a = workers[0];
    const auto worker_b = workers[1];

    ExternalWorkerPinToken pin_a{};
    BOOST_REQUIRE(AcquireExternalWorkerPin(worker_a, pin_a) == ExternalWorkerPinStatus::Ok);

    /**
     * 1. 双向跨 Worker 往返（Chan<int, 0> 与 Chan<std::string, 0>）：校验零缓冲与线程分离。
     */
    auto ch_req = Chan<int, 0>::Create();
    auto ch_rsp = Chan<std::string, 0>::Create();
    constexpr int kRounds = 24;
    std::atomic<std::thread::id> cpp_tid{};
    std::atomic<std::thread::id> ext_tid{};
    std::atomic<bool> cpp_rr_ok{false};
    auto ext_rr_cap = std::make_shared<CompletionCapture>();

    g_scheduler->RegistCoroutineTaskOn(worker_b, [ch_req, ch_rsp, &cpp_tid, &cpp_rr_ok]() {
        cpp_tid.store(std::this_thread::get_id(), std::memory_order_release);
        for (int i = 0; i < kRounds; ++i) {
            if (ch_req->Write(i) != 0)
                return;
            if (ch_req->Stats().buffered != 0)
                return;
            std::string reply;
            if (ch_rsp->Read(reply) != 0)
                return;
            if (reply != "ack:" + std::to_string(i))
                return;
            if (ch_rsp->Stats().buffered != 0)
                return;
        }
        cpp_rr_ok.store(true, std::memory_order_release);
    });

    struct EchoState {
        int seen{0};
        bool writing{false};
        int last_val{-1};
    };

    auto echo_st = std::make_shared<EchoState>();
    BOOST_REQUIRE(SubmitExternalTask(
                      MakeFixedOptions(pin_a, ext_rr_cap, "chan0_echo"),
                      FunctionalExternalContext([ch_req, ch_rsp, echo_st, &ext_tid](const ExternalResumeInput& in) {
                          ext_tid.store(std::this_thread::get_id(), std::memory_order_release);
                          if (in.reason == ExternalResumeReason::FirstRun)
                              return ExternalAction::Wait(ExternalWaitChanRead(ch_req));
                          if (!echo_st->writing) {
                              auto* rr = in.wait_result.TryGet<ExternalChannelReadResult<int, 0>>();
                              if (!rr || rr->status != ExternalChannelStatus::Ok || !rr->delivery
                                  || !rr->delivery->Valid())
                                  return ExternalAction::Fail("chan0 read failed");
                              echo_st->last_val = rr->delivery->TakeValue();
                              rr->delivery->Confirm();
                              if (ch_req->Stats().buffered != 0)
                                  return ExternalAction::Fail("chan0 must never buffer");
                              echo_st->writing = true;
                              return ExternalAction::Wait(
                                  ExternalWaitChanWrite(ch_rsp, "ack:" + std::to_string(echo_st->last_val)));
                          }
                          auto* wr = in.wait_result.TryGet<ExternalChannelWriteResult>();
                          if (!wr || wr->status != ExternalChannelStatus::Ok)
                              return ExternalAction::Fail("chan0 write failed");
                          echo_st->writing = false;
                          if (++echo_st->seen >= kRounds)
                              return ExternalAction::Complete();
                          return ExternalAction::Wait(ExternalWaitChanRead(ch_req));
                      }))
                      .ok);
    BOOST_REQUIRE(ext_rr_cap->Wait());
    BOOST_REQUIRE(WaitUntil([&] { return cpp_rr_ok.load(std::memory_order_acquire); }));
    BOOST_CHECK(cpp_tid.load(std::memory_order_acquire) != ext_tid.load(std::memory_order_acquire));

    /**
     * 2. 即时 TryRead/TryWrite 不挂起；无对端返回 Unavailable，有对端立即配对。
     */
    auto imm_ch = Chan<int, 0>::Create();
    auto imm_cap = std::make_shared<CompletionCapture>();
    std::atomic<bool> imm_ok{false};
    BOOST_REQUIRE(SubmitExternalTask(
                      MakeFixedOptions(pin_a, imm_cap, "chan0_try_empty"),
                      FunctionalExternalContext([imm_ch, &imm_ok](const ExternalResumeInput&) {
                          auto r = TryReadExternalChan(imm_ch);
                          auto w = TryWriteExternalChan(imm_ch, 10);
                          auto nr = TryReadExternalChan(std::shared_ptr<Chan<int, 0>>{});
                          auto nw = TryWriteExternalChan(std::shared_ptr<Chan<int, 0>>{}, 10);
                          if (r.status == ExternalChannelStatus::Unavailable && !r.delivery.has_value()
                              && w.status == ExternalChannelStatus::Unavailable
                              && nr.status == ExternalChannelStatus::Failed
                              && nw.status == ExternalChannelStatus::Failed) {
                              imm_ok.store(true, std::memory_order_release);
                          }
                          return ExternalAction::Complete();
                      }))
                      .ok);
    BOOST_REQUIRE(imm_cap->Wait());
    BOOST_CHECK(imm_ok.load(std::memory_order_acquire));

    std::atomic<int> peer_write_rc{-99};
    g_scheduler->RegistCoroutineTaskOn(
        worker_b, [imm_ch, &peer_write_rc]() { peer_write_rc.store(imm_ch->Write(777), std::memory_order_release); });
    BOOST_REQUIRE(WaitUntil([&] { return imm_ch->Stats().send_waiters == 1; }));
    auto imm_hit_cap = std::make_shared<CompletionCapture>();
    std::atomic<int> imm_hit_val{-1};
    BOOST_REQUIRE(SubmitExternalTask(
                      MakeFixedOptions(pin_a, imm_hit_cap, "chan0_try_hit"),
                      FunctionalExternalContext([imm_ch, &imm_hit_val](const ExternalResumeInput&) {
                          auto r = TryReadExternalChan(imm_ch);
                          if (r.status != ExternalChannelStatus::Ok || !r.delivery || !r.delivery->Valid())
                              return ExternalAction::Fail("TryRead should match waiting sender");
                          imm_hit_val.store(r.delivery->ValueRef(), std::memory_order_release);
                          r.delivery->Confirm();
                          r.delivery->Fail();
                          bool threw_after_confirm = false;
                          try {
                              (void)r.delivery->ValueRef();
                          } catch (const std::logic_error&) {
                              threw_after_confirm = true;
                          }
                          if (!threw_after_confirm)
                              return ExternalAction::Fail("ValueRef after Confirm must throw");
                          return ExternalAction::Complete();
                      }))
                      .ok);
    BOOST_REQUIRE(imm_hit_cap->Wait());
    BOOST_REQUIRE(WaitUntil([&] { return peer_write_rc.load(std::memory_order_acquire) != -99; }));
    BOOST_CHECK_EQUAL(imm_hit_val.load(std::memory_order_acquire), 777);
    BOOST_CHECK_EQUAL(peer_write_rc.load(std::memory_order_acquire), 0);

    /**
     * TryWriteExternalChan 命中零缓冲等待读者：立即成功且不等待读回执。
     */
    {
        auto tw_ch = Chan<int, 0>::Create();
        auto tw_release = CoSignal::Create();
        auto tw_r_cap = std::make_shared<CompletionCapture>();
        auto tw_held = std::make_shared<std::optional<ExternalChannelDelivery<int, 0>>>();
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeAnyOptions(tw_r_cap, "chan0_trywrite_reader"),
                          FunctionalExternalContext([tw_ch, tw_release, tw_held](const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun)
                                  return ExternalAction::Wait(ExternalWaitChanRead(tw_ch));
                              if (!tw_held->has_value()) {
                                  auto* rr = in.wait_result.TryGet<ExternalChannelReadResult<int, 0>>();
                                  if (!rr || !rr->delivery)
                                      return ExternalAction::Fail("missing delivery");
                                  *tw_held = std::move(rr->delivery);
                                  return ExternalAction::Wait(ExternalWaitSignal(tw_release));
                              }
                              (*tw_held)->Fail();
                              tw_held->reset();
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(WaitUntil([&] { return tw_ch->Stats().recv_waiters == 1; }));
        auto tw_w_cap = std::make_shared<CompletionCapture>();
        std::atomic<int> tw_w_st{-1};
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, tw_w_cap, "chan0_trywrite_writer"),
                          FunctionalExternalContext([tw_ch, &tw_w_st](const ExternalResumeInput&) {
                              tw_w_st.store(
                                  static_cast<int>(TryWriteExternalChan(tw_ch, 616).status), std::memory_order_release);
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(tw_w_cap->Wait());
        BOOST_CHECK_EQUAL(tw_w_st.load(std::memory_order_acquire), static_cast<int>(ExternalChannelStatus::Ok));
        tw_release->Notify();
        BOOST_REQUIRE(tw_r_cap->Wait());
    }

    /**
     * 3. 限时 0ms / 负 ms 与正超时：无对端按期限超时，有对端成功配对。
     */
    auto zero_ms_cap = std::make_shared<CompletionCapture>();
    std::atomic<bool> zero_ms_ok{false};
    std::atomic<int> zero_ms_step{0};
    BOOST_REQUIRE(SubmitExternalTask(
                      MakeFixedOptions(pin_a, zero_ms_cap, "chan0_timeout_zero"),
                      FunctionalExternalContext([imm_ch, &zero_ms_step, &zero_ms_ok](const ExternalResumeInput& in) {
                          const int s = zero_ms_step.fetch_add(1, std::memory_order_acq_rel);
                          if (s == 0)
                              return ExternalAction::Wait(ExternalWaitChanTryRead(imm_ch, 0));
                          if (s == 1) {
                              auto* rr = in.wait_result.TryGet<ExternalChannelReadResult<int, 0>>();
                              if (!rr || rr->status != ExternalChannelStatus::TimedOut)
                                  return ExternalAction::Fail("TryRead(0) without peer must TimedOut");
                              return ExternalAction::Wait(ExternalWaitChanTryWrite(imm_ch, 1, -5));
                          }
                          if (s == 2) {
                              auto* wr = in.wait_result.TryGet<ExternalChannelWriteResult>();
                              if (!wr || wr->status != ExternalChannelStatus::TimedOut)
                                  return ExternalAction::Fail("TryWrite(-5) without peer must TimedOut");
                              return ExternalAction::Wait(ExternalWaitChanTryRead(imm_ch, 20));
                          }
                          auto* rr = in.wait_result.TryGet<ExternalChannelReadResult<int, 0>>();
                          if (rr && rr->status == ExternalChannelStatus::TimedOut)
                              zero_ms_ok.store(true, std::memory_order_release);
                          return ExternalAction::Complete();
                      }))
                      .ok);
    BOOST_REQUIRE(zero_ms_cap->Wait());
    BOOST_CHECK(zero_ms_ok.load(std::memory_order_acquire));

    /**
     * 4. 配对前取消/超时不交付且不留排队者；配对后取消不得撤销已配对交接。
     */
    auto race_ch = Chan<int, 0>::Create();
    auto cancel_before_cap = std::make_shared<CompletionCapture>();
    std::atomic<int> cancel_before_status{-1};
    auto cb_sub = SubmitExternalTask(
        MakeFixedOptions(pin_a, cancel_before_cap, "chan0_cancel_before"),
        FunctionalExternalContext([race_ch, &cancel_before_status](const ExternalResumeInput& in) {
            if (in.reason == ExternalResumeReason::FirstRun)
                return ExternalAction::Wait(ExternalWaitChanRead(race_ch));
            auto* rr = in.wait_result.TryGet<ExternalChannelReadResult<int, 0>>();
            cancel_before_status.store(rr ? static_cast<int>(rr->status) : -2, std::memory_order_release);
            return ExternalAction::Complete();
        }));
    BOOST_REQUIRE(cb_sub.ok);
    BOOST_REQUIRE(WaitUntil([&] { return race_ch->Stats().recv_waiters == 1; }));
    BOOST_CHECK(cb_sub.cancel_token.RequestCancel());
    BOOST_REQUIRE(cancel_before_cap->Wait());
    BOOST_CHECK_EQUAL(
        cancel_before_status.load(std::memory_order_acquire), static_cast<int>(ExternalChannelStatus::Cancelled));
    BOOST_CHECK_EQUAL(race_ch->Stats().recv_waiters, 0u);

    auto after_pair_cap = std::make_shared<CompletionCapture>();
    auto confirm_gate = CoSignal::Create();
    auto paired_sig = CoSignal::Create();
    std::atomic<int> writer_after_cancel_status{-1};
    std::atomic<bool> writer_saw_cancel_flag{false};
    auto writer_sub = SubmitExternalTask(
        MakeFixedOptions(pin_a, after_pair_cap, "chan0_cancel_after_pair"),
        FunctionalExternalContext(
            [race_ch, &writer_after_cancel_status, &writer_saw_cancel_flag](const ExternalResumeInput& in) {
                if (in.reason == ExternalResumeReason::FirstRun)
                    return ExternalAction::Wait(ExternalWaitChanWrite(race_ch, 909));
                auto* wr = in.wait_result.TryGet<ExternalChannelWriteResult>();
                writer_after_cancel_status.store(wr ? static_cast<int>(wr->status) : -2, std::memory_order_release);
                writer_saw_cancel_flag.store(in.cancel_requested, std::memory_order_release);
                return ExternalAction::Complete();
            }));
    BOOST_REQUIRE(writer_sub.ok);
    BOOST_REQUIRE(WaitUntil([&] { return race_ch->Stats().send_waiters == 1; }));

    auto reader_hold_cap = std::make_shared<CompletionCapture>();
    auto held_delivery = std::make_shared<std::optional<ExternalChannelDelivery<int, 0>>>();
    BOOST_REQUIRE(SubmitExternalTask(
                      MakeAnyOptions(reader_hold_cap, "chan0_hold_delivery"),
                      FunctionalExternalContext(
                          [race_ch, confirm_gate, paired_sig, held_delivery](const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun)
                                  return ExternalAction::Wait(ExternalWaitChanRead(race_ch));
                              if (!held_delivery->has_value()) {
                                  auto* rr = in.wait_result.TryGet<ExternalChannelReadResult<int, 0>>();
                                  if (!rr || !rr->delivery)
                                      return ExternalAction::Fail("missing delivery");
                                  *held_delivery = std::move(rr->delivery);
                                  paired_sig->Notify();
                                  return ExternalAction::Wait(ExternalWaitSignal(confirm_gate));
                              }
                              (*held_delivery)->Confirm();
                              held_delivery->reset();
                              return ExternalAction::Complete();
                          }))
                      .ok);
    BOOST_REQUIRE(WaitUntil([&] { return race_ch->Stats().send_waiters == 0; }));
    BOOST_CHECK(writer_sub.cancel_token.RequestCancel());
    std::this_thread::sleep_for(20ms);
    confirm_gate->Notify();
    BOOST_REQUIRE(reader_hold_cap->Wait());
    BOOST_REQUIRE(after_pair_cap->Wait());
    BOOST_CHECK_EQUAL(
        writer_after_cancel_status.load(std::memory_order_acquire), static_cast<int>(ExternalChannelStatus::Ok));
    BOOST_CHECK(writer_saw_cancel_flag.load(std::memory_order_acquire));

    /**
     * 5. 交付回执语义：Fail / 丢弃 delivery 让零缓冲写者收到 Failed(-2) 且值不回队；
     *    Confirm 后脚本抛错不反判；原生 Read 赋值抛错让外部零缓冲写者收到 Failed。
     */
    auto rcpt_ch = Chan<int, 0>::Create();
    for (int fail_mode = 0; fail_mode < 2; ++fail_mode) {
        std::atomic<int> cpp_w_rc{-99};
        g_scheduler->RegistCoroutineTaskOn(
            worker_b, [rcpt_ch, &cpp_w_rc]() { cpp_w_rc.store(rcpt_ch->Write(1234), std::memory_order_release); });
        BOOST_REQUIRE(WaitUntil([&] { return rcpt_ch->Stats().send_waiters == 1; }));

        auto r_cap = std::make_shared<CompletionCapture>();
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, r_cap, "chan0_fail_receipt"),
                          FunctionalExternalContext([rcpt_ch, fail_mode](const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun)
                                  return ExternalAction::Wait(ExternalWaitChanRead(rcpt_ch));
                              auto* rr = in.wait_result.TryGet<ExternalChannelReadResult<int, 0>>();
                              if (!rr || !rr->delivery || !rr->delivery->Valid())
                                  return ExternalAction::Fail("missing delivery");
                              if (fail_mode == 0) {
                                  rr->delivery->Fail();
                              } else {
                                  auto dropped = std::move(*rr->delivery);
                                  (void)dropped;
                              }
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(r_cap->Wait());
        BOOST_REQUIRE(WaitUntil([&] { return cpp_w_rc.load(std::memory_order_acquire) != -99; }));
        BOOST_CHECK_EQUAL(cpp_w_rc.load(std::memory_order_acquire), -2);
        BOOST_CHECK_EQUAL(TryReadExternalChan(rcpt_ch).status == ExternalChannelStatus::Unavailable, true);
    }

    /**
     * 外部阻塞与限时写者在读方 Fail 时收到 ExternalChannelStatus::Failed。
     */
    for (bool timed : {false, true}) {
        auto ew_cap = std::make_shared<CompletionCapture>();
        std::atomic<int> ew_status{-1};
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, ew_cap, "chan0_ext_writer_fail"),
                          FunctionalExternalContext([rcpt_ch, timed, &ew_status](const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun) {
                                  return ExternalAction::Wait(
                                      timed ? ExternalWaitChanTryWrite(rcpt_ch, 55, 500)
                                            : ExternalWaitChanWrite(rcpt_ch, 55));
                              }
                              auto* wr = in.wait_result.TryGet<ExternalChannelWriteResult>();
                              ew_status.store(wr ? static_cast<int>(wr->status) : -2, std::memory_order_release);
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(WaitUntil([&] { return rcpt_ch->Stats().send_waiters == 1; }));

        auto er_cap = std::make_shared<CompletionCapture>();
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeAnyOptions(er_cap, "chan0_ext_reader_fail"),
                          FunctionalExternalContext([rcpt_ch](const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun)
                                  return ExternalAction::Wait(ExternalWaitChanRead(rcpt_ch));
                              auto* rr = in.wait_result.TryGet<ExternalChannelReadResult<int, 0>>();
                              if (rr && rr->delivery)
                                  rr->delivery->Fail();
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(er_cap->Wait());
        BOOST_REQUIRE(ew_cap->Wait());
        BOOST_CHECK_EQUAL(ew_status.load(std::memory_order_acquire), static_cast<int>(ExternalChannelStatus::Failed));
    }

    /**
     * Confirm 之后外部任务 Fail/抛错，零缓冲写者仍成功（0）。
     */
    {
        std::atomic<int> cpp_w_rc{-99};
        g_scheduler->RegistCoroutineTaskOn(
            worker_b, [rcpt_ch, &cpp_w_rc]() { cpp_w_rc.store(rcpt_ch->Write(4321), std::memory_order_release); });
        BOOST_REQUIRE(WaitUntil([&] { return rcpt_ch->Stats().send_waiters == 1; }));

        auto r_cap = std::make_shared<CompletionCapture>();
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, r_cap, "chan0_fail_after_confirm"),
                          FunctionalExternalContext([rcpt_ch](const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun)
                                  return ExternalAction::Wait(ExternalWaitChanRead(rcpt_ch));
                              auto* rr = in.wait_result.TryGet<ExternalChannelReadResult<int, 0>>();
                              if (!rr || !rr->delivery)
                                  return ExternalAction::Fail("missing delivery");
                              rr->delivery->Confirm();
                              throw std::runtime_error("script error after Confirm");
                          }))
                          .ok);
        BOOST_REQUIRE(r_cap->Wait());
        BOOST_REQUIRE(WaitUntil([&] { return cpp_w_rc.load(std::memory_order_acquire) != -99; }));
        BOOST_CHECK_EQUAL(cpp_w_rc.load(std::memory_order_acquire), 0);
    }

    /**
     * 对称原生方向：原生 Read 赋值抛异常，等待中的外部零缓冲写者收到 Failed。
     */
    {
        auto throw_ch = Chan<ThrowingCopyItem, 0>::Create();
        auto ew_cap = std::make_shared<CompletionCapture>();
        std::atomic<int> ew_status{-1};
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, ew_cap, "chan0_native_read_throw_writer"),
                          FunctionalExternalContext([throw_ch, &ew_status](const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun)
                                  return ExternalAction::Wait(
                                      ExternalWaitChanWrite(throw_ch, ThrowingCopyItem(9, true)));
                              auto* wr = in.wait_result.TryGet<ExternalChannelWriteResult>();
                              ew_status.store(wr ? static_cast<int>(wr->status) : -2, std::memory_order_release);
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(WaitUntil([&] { return throw_ch->Stats().send_waiters == 1; }));

        std::atomic<bool> native_caught{false};
        g_scheduler->RegistCoroutineTaskOn(worker_b, [throw_ch, &native_caught]() {
            ThrowingCopyItem out;
            try {
                (void)throw_ch->Read(out);
            } catch (const std::runtime_error&) {
                native_caught.store(true, std::memory_order_release);
            }
        });
        BOOST_REQUIRE(WaitUntil([&] { return native_caught.load(std::memory_order_acquire); }));
        BOOST_REQUIRE(ew_cap->Wait());
        BOOST_CHECK_EQUAL(ew_status.load(std::memory_order_acquire), static_cast<int>(ExternalChannelStatus::Failed));
        BOOST_CHECK_EQUAL(throw_ch->Stats().send_waiters, 0u);
        BOOST_CHECK_EQUAL(throw_ch->Stats().recv_waiters, 0u);
    }

    /**
     * 6. Close 唤醒零缓冲等待者返回 Closed。
     */
    {
        auto close_ch = Chan<int, 0>::Create();
        auto r_cap = std::make_shared<CompletionCapture>();
        std::atomic<int> r_st{-1};
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, r_cap, "chan0_close_waiter"),
                          FunctionalExternalContext([close_ch, &r_st](const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun)
                                  return ExternalAction::Wait(ExternalWaitChanRead(close_ch));
                              auto* rr = in.wait_result.TryGet<ExternalChannelReadResult<int, 0>>();
                              r_st.store(rr ? static_cast<int>(rr->status) : -2, std::memory_order_release);
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(WaitUntil([&] { return close_ch->Stats().recv_waiters == 1; }));
        close_ch->Close();
        BOOST_REQUIRE(r_cap->Wait());
        BOOST_CHECK_EQUAL(r_st.load(std::memory_order_acquire), static_cast<int>(ExternalChannelStatus::Closed));
        BOOST_CHECK(TryWriteExternalChan(close_ch, 1).status == ExternalChannelStatus::Closed);
        BOOST_CHECK(TryReadExternalChan(close_ch).status == ExternalChannelStatus::Closed);
        BOOST_CHECK_EQUAL(close_ch->Stats().send_waiters, 0u);
        BOOST_CHECK_EQUAL(close_ch->Stats().recv_waiters, 0u);
    }

    for (const auto& s : {ch_req->Stats(), ch_rsp->Stats(), imm_ch->Stats(), race_ch->Stats(), rcpt_ch->Stats()}) {
        BOOST_CHECK_EQUAL(s.send_waiters, 0u);
        BOOST_CHECK_EQUAL(s.recv_waiters, 0u);
        BOOST_CHECK_EQUAL(s.buffered, 0u);
    }
    BOOST_CHECK(ReleaseExternalWorkerPin(pin_a) == ExternalWorkerPinStatus::Ok);
}

BOOST_AUTO_TEST_CASE(chan_buffered)
{
    StartFixedWorkers(2);
    const auto workers = g_scheduler->GetWorkerProcesserIds();
    BOOST_REQUIRE_EQUAL(workers.size(), 2u);
    const auto worker_a = workers[0];
    const auto worker_b = workers[1];

    ExternalWorkerPinToken pin_a{};
    BOOST_REQUIRE(AcquireExternalWorkerPin(worker_a, pin_a) == ExternalWorkerPinStatus::Ok);

    /**
     * 1. Chan<int, 1> 与 Chan<int, 64> 双向跨 Worker 往返，校验线程分离与精确 FIFO。
     */
    auto ch1 = Chan<int, 1>::Create();
    auto ch64 = Chan<int, 64>::Create();
    constexpr int kCount = 48;
    std::atomic<std::thread::id> cpp_tid{};
    std::atomic<std::thread::id> ext_tid{};
    std::atomic<bool> cpp_ok{false};
    auto ext_cap = std::make_shared<CompletionCapture>();

    g_scheduler->RegistCoroutineTaskOn(worker_b, [ch1, ch64, &cpp_tid, &cpp_ok]() {
        cpp_tid.store(std::this_thread::get_id(), std::memory_order_release);
        for (int i = 0; i < kCount; ++i) {
            if (ch1->Write(i) != 0)
                return;
        }
        for (int i = 0; i < kCount; ++i) {
            int out = -1;
            if (ch64->Read(out) != 0 || out != i * 10 + 1)
                return;
        }
        cpp_ok.store(true, std::memory_order_release);
    });

    struct PipeState {
        int seen{0};
        bool writing{false};
        int pending_val{0};
    };

    auto pipe_st = std::make_shared<PipeState>();
    BOOST_REQUIRE(SubmitExternalTask(
                      MakeFixedOptions(pin_a, ext_cap, "chan_buf_pipe"),
                      FunctionalExternalContext([ch1, ch64, pipe_st, &ext_tid](const ExternalResumeInput& in) {
                          ext_tid.store(std::this_thread::get_id(), std::memory_order_release);
                          if (in.reason == ExternalResumeReason::FirstRun)
                              return ExternalAction::Wait(ExternalWaitChanRead(ch1));
                          if (!pipe_st->writing) {
                              auto* rr = in.wait_result.TryGet<ExternalChannelReadResult<int, 1>>();
                              if (!rr || rr->status != ExternalChannelStatus::Ok || !rr->delivery)
                                  return ExternalAction::Fail("chan1 read failed");
                              pipe_st->pending_val = rr->delivery->TakeValue();
                              rr->delivery->Confirm();
                              pipe_st->writing = true;
                              return ExternalAction::Wait(ExternalWaitChanWrite(ch64, pipe_st->pending_val * 10 + 1));
                          }
                          auto* wr = in.wait_result.TryGet<ExternalChannelWriteResult>();
                          if (!wr || wr->status != ExternalChannelStatus::Ok)
                              return ExternalAction::Fail("chan64 write failed");
                          pipe_st->writing = false;
                          if (++pipe_st->seen >= kCount)
                              return ExternalAction::Complete();
                          return ExternalAction::Wait(ExternalWaitChanRead(ch1));
                      }))
                      .ok);
    BOOST_REQUIRE(ext_cap->Wait());
    BOOST_REQUIRE(WaitUntil([&] { return cpp_ok.load(std::memory_order_acquire); }));
    BOOST_CHECK(cpp_tid.load(std::memory_order_acquire) != ext_tid.load(std::memory_order_acquire));

    /**
     * 2. 缓冲写已接纳后，读端 Fail 或丢弃 delivery 不反判写者，且值不回队。
     */
    auto buf_ch = Chan<int, 4>::Create();
    BOOST_CHECK(TryWriteExternalChan(buf_ch, 100).status == ExternalChannelStatus::Ok);
    BOOST_CHECK(TryWriteExternalChan(buf_ch, 200).status == ExternalChannelStatus::Ok);
    BOOST_CHECK_EQUAL(buf_ch->Write(300), 0);
    BOOST_CHECK_EQUAL(buf_ch->Stats().buffered, 3u);

    auto r1 = TryReadExternalChan(buf_ch);
    BOOST_REQUIRE(r1.status == ExternalChannelStatus::Ok && r1.delivery && r1.delivery->Valid());
    BOOST_CHECK_EQUAL(r1.delivery->ValueRef(), 100);
    r1.delivery->Fail();

    {
        auto r2 = TryReadExternalChan(buf_ch);
        BOOST_REQUIRE(r2.status == ExternalChannelStatus::Ok && r2.delivery && r2.delivery->Valid());
        BOOST_CHECK_EQUAL(r2.delivery->ValueRef(), 200);
    }

    auto r3 = TryReadExternalChan(buf_ch);
    BOOST_REQUIRE(r3.status == ExternalChannelStatus::Ok && r3.delivery && r3.delivery->Valid());
    BOOST_CHECK_EQUAL(r3.delivery->ValueRef(), 300);
    r3.delivery->Confirm();
    BOOST_CHECK(TryReadExternalChan(buf_ch).status == ExternalChannelStatus::Unavailable);

    /**
     * 3. 满缓冲背压、取消与 FIFO 顺序。
     */
    BOOST_CHECK(TryWriteExternalChan(buf_ch, 1).status == ExternalChannelStatus::Ok);
    BOOST_CHECK(TryWriteExternalChan(buf_ch, 2).status == ExternalChannelStatus::Ok);
    BOOST_CHECK(TryWriteExternalChan(buf_ch, 3).status == ExternalChannelStatus::Ok);
    BOOST_CHECK(TryWriteExternalChan(buf_ch, 4).status == ExternalChannelStatus::Ok);
    BOOST_CHECK(TryWriteExternalChan(buf_ch, 5).status == ExternalChannelStatus::Unavailable);

    auto bw1_cap = std::make_shared<CompletionCapture>();
    auto bw2_cap = std::make_shared<CompletionCapture>();
    std::atomic<int> bw1_status{-1};
    std::atomic<int> bw2_status{-1};
    auto bw1 = SubmitExternalTask(
        MakeFixedOptions(pin_a, bw1_cap, "chan_buf_wait_w1"),
        FunctionalExternalContext([buf_ch, &bw1_status](const ExternalResumeInput& in) {
            if (in.reason == ExternalResumeReason::FirstRun)
                return ExternalAction::Wait(ExternalWaitChanWrite(buf_ch, 5));
            auto* wr = in.wait_result.TryGet<ExternalChannelWriteResult>();
            bw1_status.store(wr ? static_cast<int>(wr->status) : -2, std::memory_order_release);
            return ExternalAction::Complete();
        }));
    BOOST_REQUIRE(bw1.ok);
    BOOST_REQUIRE(WaitUntil([&] { return buf_ch->Stats().send_waiters == 1; }));

    auto bw2 = SubmitExternalTask(
        MakeFixedOptions(pin_a, bw2_cap, "chan_buf_wait_w2_cancel"),
        FunctionalExternalContext([buf_ch, &bw2_status](const ExternalResumeInput& in) {
            if (in.reason == ExternalResumeReason::FirstRun)
                return ExternalAction::Wait(ExternalWaitChanWrite(buf_ch, 6));
            auto* wr = in.wait_result.TryGet<ExternalChannelWriteResult>();
            bw2_status.store(wr ? static_cast<int>(wr->status) : -2, std::memory_order_release);
            return ExternalAction::Complete();
        }));
    BOOST_REQUIRE(bw2.ok);
    BOOST_REQUIRE(WaitUntil([&] { return buf_ch->Stats().send_waiters == 2; }));
    BOOST_CHECK(bw2.cancel_token.RequestCancel());
    BOOST_REQUIRE(bw2_cap->Wait());
    BOOST_CHECK_EQUAL(bw2_status.load(std::memory_order_acquire), static_cast<int>(ExternalChannelStatus::Cancelled));

    std::vector<int> drained;
    for (int i = 0; i < 5; ++i) {
        int val = -1;
        BOOST_REQUIRE(WaitUntil([&] { return buf_ch->TryRead(val) == 0; }));
        drained.push_back(val);
    }
    BOOST_REQUIRE(bw1_cap->Wait());
    BOOST_CHECK_EQUAL(bw1_status.load(std::memory_order_acquire), static_cast<int>(ExternalChannelStatus::Ok));
    const std::vector<int> expected_fifo{1, 2, 3, 4, 5};
    BOOST_CHECK_EQUAL_COLLECTIONS(drained.begin(), drained.end(), expected_fifo.begin(), expected_fifo.end());

    /**
     * 4. Close 语义：拒绝新写，即时 TryRead 与定时 TryRead 均立即返回 Closed（不吞残留），
     *    阻塞 Read 按 FIFO 排空残留后再返回 Closed。
     */
    auto close_buf = Chan<int, 8>::Create();
    BOOST_CHECK(TryWriteExternalChan(close_buf, 11).status == ExternalChannelStatus::Ok);
    BOOST_CHECK(TryWriteExternalChan(close_buf, 22).status == ExternalChannelStatus::Ok);
    BOOST_CHECK(TryWriteExternalChan(close_buf, 33).status == ExternalChannelStatus::Ok);
    close_buf->Close();

    BOOST_CHECK(TryWriteExternalChan(close_buf, 44).status == ExternalChannelStatus::Closed);
    BOOST_CHECK(TryReadExternalChan(close_buf).status == ExternalChannelStatus::Closed);
    BOOST_CHECK_EQUAL(close_buf->Stats().buffered, 3u);

    auto close_read_cap = std::make_shared<CompletionCapture>();
    std::vector<int> close_drained;
    std::atomic<bool> close_semantics_ok{false};
    std::atomic<int> close_step{0};
    BOOST_REQUIRE(SubmitExternalTask(
                      MakeFixedOptions(pin_a, close_read_cap, "chan_buf_close_drain"),
                      FunctionalExternalContext([close_buf, &close_drained, &close_step, &close_semantics_ok](
                                                    const ExternalResumeInput& in) {
                          const int step = close_step.fetch_add(1, std::memory_order_acq_rel);
                          if (step == 0)
                              return ExternalAction::Wait(ExternalWaitChanTryRead(close_buf, 50));
                          if (step == 1) {
                              auto* rr = in.wait_result.TryGet<ExternalChannelReadResult<int, 8>>();
                              if (!rr || rr->status != ExternalChannelStatus::Closed)
                                  return ExternalAction::Fail("timed TryRead(50) on closed chan must return Closed");
                              return ExternalAction::Wait(ExternalWaitChanTryRead(close_buf, 0));
                          }
                          if (step == 2) {
                              auto* rr = in.wait_result.TryGet<ExternalChannelReadResult<int, 8>>();
                              if (!rr || rr->status != ExternalChannelStatus::Closed)
                                  return ExternalAction::Fail("timed TryRead(0) on closed chan must return Closed");
                              return ExternalAction::Wait(ExternalWaitChanWrite(close_buf, 99));
                          }
                          if (step == 3) {
                              auto* wr = in.wait_result.TryGet<ExternalChannelWriteResult>();
                              if (!wr || wr->status != ExternalChannelStatus::Closed)
                                  return ExternalAction::Fail("blocking Write on closed chan must return Closed");
                              return ExternalAction::Wait(ExternalWaitChanRead(close_buf));
                          }
                          auto* rr = in.wait_result.TryGet<ExternalChannelReadResult<int, 8>>();
                          if (!rr)
                              return ExternalAction::Fail("missing read result");
                          if (rr->status == ExternalChannelStatus::Ok && rr->delivery) {
                              close_drained.push_back(rr->delivery->TakeValue());
                              rr->delivery->Confirm();
                              return ExternalAction::Wait(ExternalWaitChanRead(close_buf));
                          }
                          if (rr->status == ExternalChannelStatus::Closed) {
                              close_semantics_ok.store(true, std::memory_order_release);
                              return ExternalAction::Complete();
                          }
                          return ExternalAction::Fail("unexpected status draining closed chan");
                      }))
                      .ok);
    BOOST_REQUIRE(close_read_cap->Wait());
    BOOST_CHECK(close_semantics_ok.load(std::memory_order_acquire));
    const std::vector<int> expected_close{11, 22, 33};
    BOOST_CHECK_EQUAL_COLLECTIONS(
        close_drained.begin(), close_drained.end(), expected_close.begin(), expected_close.end());

    for (const auto& s : {ch1->Stats(), ch64->Stats(), buf_ch->Stats(), close_buf->Stats()}) {
        BOOST_CHECK_EQUAL(s.send_waiters, 0u);
        BOOST_CHECK_EQUAL(s.recv_waiters, 0u);
        BOOST_CHECK_EQUAL(s.buffered, 0u);
    }

    /**
     * 5. 缓冲写预分配结果载体校验：ChanAdmit 提交后直至交付 Resume 期间零额外堆分配，
     *    在快路与挂起唤醒两条路径上分别验证结果类型匹配、OOM 防护与值准确交付。
     */
    {
        auto ch_pre = Chan<int, 1>::Create();
        auto fast_cap = std::make_shared<CompletionCapture>();
        std::atomic<int> fast_status{-1};
        std::atomic<bool> fast_wrong_tags_null{false};
        std::atomic<int> fast_allocs{-1};
        std::atomic<int> fast_oom_hits{-1};

        BOOST_REQUIRE(
            SubmitExternalTask(
                MakeFixedOptions(pin_a, fast_cap, "chan1_prealloc_fast"),
                FunctionalExternalContext([ch_pre, &fast_status, &fast_wrong_tags_null, &fast_allocs, &fast_oom_hits](
                                              const ExternalResumeInput& in) {
                    if (in.reason == ExternalResumeReason::FirstRun) {
                        auto req = ExternalWaitChanWrite(ch_pre, 777);
#if defined(__linux__)
                        /* 构造期已完成结果载体分配；快路 ChanAdmit->PopulateResult 期间绝不触发新分配。 */
                        ArmPostAdmitAllocWatch(kPostAdmitExpectedWorkerAllocs + 1);
#endif
                        return ExternalAction::Wait(std::move(req));
                    }
#if defined(__linux__)
                    const auto snap = DisarmPostAdmitAllocWatch();
                    fast_allocs.store(snap.allocs, std::memory_order_release);
                    fast_oom_hits.store(snap.oom_hits, std::memory_order_release);
#else
                    fast_allocs.store(0, std::memory_order_release);
                    fast_oom_hits.store(0, std::memory_order_release);
#endif
                    auto* wr = in.wait_result.TryGet<ExternalChannelWriteResult>();
                    const bool wrong_null = in.wait_result.TryGet<ExternalMutexLease>() == nullptr
                                            && in.wait_result.TryGet<ExternalSelectResult>() == nullptr;
                    fast_wrong_tags_null.store(wrong_null, std::memory_order_release);
                    fast_status.store(wr ? static_cast<int>(wr->status) : -2, std::memory_order_release);
                    return ExternalAction::Complete();
                }))
                .ok);

        BOOST_REQUIRE(fast_cap->Wait());
        BOOST_CHECK_EQUAL(fast_status.load(std::memory_order_acquire), static_cast<int>(ExternalChannelStatus::Ok));
        BOOST_CHECK(fast_wrong_tags_null.load(std::memory_order_acquire));
#if defined(__linux__)
        BOOST_CHECK_EQUAL(fast_allocs.load(std::memory_order_acquire), kPostAdmitExpectedWorkerAllocs);
        BOOST_CHECK_EQUAL(fast_oom_hits.load(std::memory_order_acquire), 0);
#endif

        /* 挂起唤醒路径：通道满时挂起写入 888，对端腾出槽位并提交 888 后，唤醒封装结果零堆分配。 */
        auto parked_cap = std::make_shared<CompletionCapture>();
        std::atomic<int> parked_status{-1};
        std::atomic<int> parked_allocs{-1};
        std::atomic<int> parked_oom_hits{-1};
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, parked_cap, "chan1_prealloc_parked"),
                          FunctionalExternalContext([ch_pre, &parked_status, &parked_allocs, &parked_oom_hits](
                                                        const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun)
                                  return ExternalAction::Wait(ExternalWaitChanWrite(ch_pre, 888));
#if defined(__linux__)
                              const auto snap = DisarmPostAdmitAllocWatch();
                              parked_allocs.store(snap.allocs, std::memory_order_release);
                              parked_oom_hits.store(snap.oom_hits, std::memory_order_release);
#else
                              parked_allocs.store(0, std::memory_order_release);
                              parked_oom_hits.store(0, std::memory_order_release);
#endif
                              auto* wr = in.wait_result.TryGet<ExternalChannelWriteResult>();
                              parked_status.store(wr ? static_cast<int>(wr->status) : -2, std::memory_order_release);
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(WaitUntil([&] { return ch_pre->Stats().send_waiters == 1; }));

        auto gate = std::make_shared<ThreadGate>();
        std::atomic<bool> blocker_done{false};
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, nullptr, "chan1_prealloc_blocker"),
                          FunctionalExternalContext(
                              [gate](const ExternalResumeInput&) {
                                  gate->Pass();
                                  return ExternalAction::Complete();
                              },
                              [&blocker_done](ExternalDestroyReason) {
                                  blocker_done.store(true, std::memory_order_release);
#if defined(__linux__)
                                  ArmPostAdmitAllocWatch(kPostAdmitExpectedWorkerAllocs + 1);
#endif
                              }))
                          .ok);
        BOOST_REQUIRE(gate->WaitEntered());

        std::atomic<int> first_val{-1};
        g_scheduler->RegistCoroutineTaskOn(worker_b, [ch_pre, &first_val]() {
            int out = -1;
            if (ch_pre->Read(out) == 0)
                first_val.store(out, std::memory_order_release);
        });
        BOOST_REQUIRE(WaitUntil(
            [&] { return first_val.load(std::memory_order_acquire) == 777 && ch_pre->Stats().send_waiters == 0; }));
        gate->Open();

        BOOST_REQUIRE(parked_cap->Wait());
        BOOST_REQUIRE(WaitUntil([&] { return blocker_done.load(std::memory_order_acquire); }));
        BOOST_CHECK_EQUAL(parked_status.load(std::memory_order_acquire), static_cast<int>(ExternalChannelStatus::Ok));
#if defined(__linux__)
        BOOST_CHECK_EQUAL(parked_allocs.load(std::memory_order_acquire), kPostAdmitExpectedWorkerAllocs);
        BOOST_CHECK_EQUAL(parked_oom_hits.load(std::memory_order_acquire), 0);
#endif
        int second_val = -1;
        BOOST_CHECK_EQUAL(ch_pre->TryRead(second_val), 0);
        BOOST_CHECK_EQUAL(second_val, 888);
    }

    BOOST_CHECK(ReleaseExternalWorkerPin(pin_a) == ExternalWorkerPinStatus::Ok);
}

BOOST_AUTO_TEST_CASE(select_interop)
{
    StartFixedWorkers(2);
    const auto workers = g_scheduler->GetWorkerProcesserIds();
    BOOST_REQUIRE_EQUAL(workers.size(), 2u);
    const auto worker_a = workers[0];
    const auto worker_b = workers[1];

    ExternalWorkerPinToken pin_a{};
    BOOST_REQUIRE(AcquireExternalWorkerPin(worker_a, pin_a) == ExternalWorkerPinStatus::Ok);

    /**
     * 1. 混合规格通道（Chan<int,0> / Chan<int,1> / Chan<std::string,64>）与原生读写互操作，
     *    并校验落败分支干净撤销。
     */
    auto ch0 = Chan<int, 0>::Create();
    auto ch1 = Chan<int, 1>::Create();
    auto ch64 = Chan<std::string, 64>::Create();

    {
        auto cap = std::make_shared<CompletionCapture>();
        std::atomic<int> sel_idx{-1};
        std::string sel_str;
        BOOST_REQUIRE(
            SubmitExternalTask(
                MakeFixedOptions(pin_a, cap, "select_vs_native"),
                FunctionalExternalContext([ch0, ch1, ch64, &sel_idx, &sel_str](const ExternalResumeInput& in) {
                    if (in.reason == ExternalResumeReason::FirstRun) {
                        ExternalSelectBuilder builder;
                        builder.CaseRead(ch0).CaseRead(ch1).CaseRead(ch64);
                        return ExternalAction::Wait(builder.BuildWaitRequest());
                    }
                    auto* sr = in.wait_result.TryGet<ExternalSelectResult>();
                    if (!sr || sr->status != ExternalSelectStatus::Selected || sr->closed || !sr->has_value)
                        return ExternalAction::Fail("select_vs_native expected value");
                    sel_idx.store(sr->index, std::memory_order_release);
                    auto* del = sr->delivery.TryGet<ExternalChannelDelivery<std::string, 64>>();
                    if (!del || !del->Valid())
                        return ExternalAction::Fail("missing string delivery");
                    sel_str = del->TakeValue();
                    del->Confirm();
                    return ExternalAction::Complete();
                }))
                .ok);

        BOOST_REQUIRE(WaitUntil([&] {
            return ch0->Stats().recv_waiters == 1 && ch1->Stats().recv_waiters == 1 && ch64->Stats().recv_waiters == 1;
        }));
        g_scheduler->RegistCoroutineTaskOn(worker_b, [ch64]() { (void)ch64->Write("from-native"); });
        BOOST_REQUIRE(cap->Wait());
        BOOST_CHECK_EQUAL(sel_idx.load(std::memory_order_acquire), 2);
        BOOST_CHECK_EQUAL(sel_str, "from-native");
        BOOST_CHECK_EQUAL(ch0->Stats().recv_waiters, 0u);
        BOOST_CHECK_EQUAL(ch1->Stats().recv_waiters, 0u);
        BOOST_CHECK_EQUAL(ch64->Stats().recv_waiters, 0u);
    }

    /**
     * 2. ExternalSelect <-> 原生 CoSelect 双向配对（零缓冲）。
     */
    {
        auto ch_ext_to_cpp = Chan<int, 0>::Create();
        auto ch_dummy = Chan<int, 0>::Create();
        std::atomic<int> cpp_sel_idx{-99};
        std::atomic<int> cpp_val{-1};

        g_scheduler->RegistCoroutineTaskOn(worker_b, [ch_ext_to_cpp, ch_dummy, &cpp_sel_idx, &cpp_val]() {
            int dummy_out = 0;
            int out = 0;
            const int idx = CoSelect().CaseRead(ch_dummy, dummy_out).CaseRead(ch_ext_to_cpp, out).Run();
            cpp_val.store(out, std::memory_order_release);
            cpp_sel_idx.store(idx, std::memory_order_release);
        });
        BOOST_REQUIRE(WaitUntil([&] { return ch_ext_to_cpp->Stats().recv_waiters == 1; }));

        auto cap = std::make_shared<CompletionCapture>();
        std::atomic<int> ext_idx{-1};
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, cap, "select_ext_write_to_native_select"),
                          FunctionalExternalContext([ch_dummy, ch_ext_to_cpp, &ext_idx](const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun) {
                                  ExternalSelectBuilder b;
                                  b.CaseRead(ch_dummy).CaseWrite(ch_ext_to_cpp, 2026);
                                  return ExternalAction::Wait(b.BuildWaitRequest());
                              }
                              auto* sr = in.wait_result.TryGet<ExternalSelectResult>();
                              if (sr && sr->status == ExternalSelectStatus::Selected && !sr->closed && !sr->has_value)
                                  ext_idx.store(sr->index, std::memory_order_release);
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(cap->Wait());
        BOOST_REQUIRE(WaitUntil([&] { return cpp_sel_idx.load(std::memory_order_acquire) != -99; }));
        BOOST_CHECK_EQUAL(ext_idx.load(std::memory_order_acquire), 1);
        BOOST_CHECK_EQUAL(cpp_sel_idx.load(std::memory_order_acquire), 1);
        BOOST_CHECK_EQUAL(cpp_val.load(std::memory_order_acquire), 2026);
        BOOST_CHECK_EQUAL(ch_dummy->Stats().recv_waiters, 0u);
        BOOST_CHECK_EQUAL(ch_ext_to_cpp->Stats().recv_waiters, 0u);
        BOOST_CHECK_EQUAL(ch_ext_to_cpp->Stats().send_waiters, 0u);
    }

    {
        auto ch_cpp_to_ext = Chan<int, 0>::Create();
        auto ch_dummy = Chan<int, 0>::Create();
        auto cap = std::make_shared<CompletionCapture>();
        std::atomic<int> ext_idx{-1};
        std::atomic<int> ext_val{-1};

        BOOST_REQUIRE(
            SubmitExternalTask(
                MakeFixedOptions(pin_a, cap, "select_ext_read_from_native_select"),
                FunctionalExternalContext([ch_dummy, ch_cpp_to_ext, &ext_idx, &ext_val](const ExternalResumeInput& in) {
                    if (in.reason == ExternalResumeReason::FirstRun) {
                        ExternalSelectBuilder b;
                        b.CaseRead(ch_dummy).CaseRead(ch_cpp_to_ext);
                        return ExternalAction::Wait(b.BuildWaitRequest());
                    }
                    auto* sr = in.wait_result.TryGet<ExternalSelectResult>();
                    if (!sr || sr->status != ExternalSelectStatus::Selected || !sr->has_value)
                        return ExternalAction::Fail("expected read from native select");
                    auto* del = sr->delivery.TryGet<ExternalChannelDelivery<int, 0>>();
                    if (!del || !del->Valid())
                        return ExternalAction::Fail("missing delivery");
                    ext_val.store(del->TakeValue(), std::memory_order_release);
                    ext_idx.store(sr->index, std::memory_order_release);
                    del->Confirm();
                    return ExternalAction::Complete();
                }))
                .ok);
        BOOST_REQUIRE(WaitUntil([&] { return ch_cpp_to_ext->Stats().recv_waiters == 1; }));

        std::atomic<int> cpp_idx{-99};
        g_scheduler->RegistCoroutineTaskOn(worker_b, [ch_dummy, ch_cpp_to_ext, &cpp_idx]() {
            int dummy_out = 0;
            const int idx = CoSelect().CaseRead(ch_dummy, dummy_out).CaseWrite(ch_cpp_to_ext, 4096).Run();
            cpp_idx.store(idx, std::memory_order_release);
        });
        BOOST_REQUIRE(cap->Wait());
        BOOST_REQUIRE(WaitUntil([&] { return cpp_idx.load(std::memory_order_acquire) != -99; }));
        BOOST_CHECK_EQUAL(ext_idx.load(std::memory_order_acquire), 1);
        BOOST_CHECK_EQUAL(ext_val.load(std::memory_order_acquire), 4096);
        BOOST_CHECK_EQUAL(cpp_idx.load(std::memory_order_acquire), 1);
        BOOST_CHECK_EQUAL(ch_dummy->Stats().recv_waiters, 0u);
        BOOST_CHECK_EQUAL(ch_cpp_to_ext->Stats().recv_waiters, 0u);
        BOOST_CHECK_EQUAL(ch_cpp_to_ext->Stats().send_waiters, 0u);
    }

    /**
     * 3. ExternalSelect <-> ExternalSelect 互相配对（零缓冲）。
     */
    {
        auto ch_ee = Chan<int, 0>::Create();
        auto ch_unused = Chan<int, 0>::Create();
        auto cap_r = std::make_shared<CompletionCapture>();
        auto cap_w = std::make_shared<CompletionCapture>();
        std::atomic<int> r_val{-1};
        std::atomic<int> w_idx{-1};

        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, cap_r, "select_ext_ext_r"),
                          FunctionalExternalContext([ch_ee, ch_unused, &r_val](const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun) {
                                  ExternalSelectBuilder b;
                                  b.CaseRead(ch_unused).CaseRead(ch_ee);
                                  return ExternalAction::Wait(b.BuildWaitRequest());
                              }
                              auto* sr = in.wait_result.TryGet<ExternalSelectResult>();
                              if (!sr || sr->status != ExternalSelectStatus::Selected || sr->index != 1
                                  || !sr->has_value)
                                  return ExternalAction::Fail("ext-ext read failed");
                              auto* del = sr->delivery.TryGet<ExternalChannelDelivery<int, 0>>();
                              r_val.store(del->TakeValue(), std::memory_order_release);
                              del->Confirm();
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(WaitUntil([&] { return ch_ee->Stats().recv_waiters == 1; }));

        BOOST_REQUIRE(SubmitExternalTask(
                          MakeAnyOptions(cap_w, "select_ext_ext_w"),
                          FunctionalExternalContext([ch_ee, ch_unused, &w_idx](const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun) {
                                  ExternalSelectBuilder b;
                                  b.CaseRead(ch_unused).CaseWrite(ch_ee, 8192);
                                  return ExternalAction::Wait(b.BuildWaitRequest());
                              }
                              auto* sr = in.wait_result.TryGet<ExternalSelectResult>();
                              if (sr && sr->status == ExternalSelectStatus::Selected)
                                  w_idx.store(sr->index, std::memory_order_release);
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(cap_r->Wait());
        BOOST_REQUIRE(cap_w->Wait());
        BOOST_CHECK_EQUAL(r_val.load(std::memory_order_acquire), 8192);
        BOOST_CHECK_EQUAL(w_idx.load(std::memory_order_acquire), 1);
        BOOST_CHECK_EQUAL(ch_ee->Stats().send_waiters, 0u);
        BOOST_CHECK_EQUAL(ch_ee->Stats().recv_waiters, 0u);
        BOOST_CHECK_EQUAL(ch_unused->Stats().recv_waiters, 0u);
    }

    /**
     * 4. 随机探测顺序保留原始注册下标。
     */
    {
        auto b0 = Chan<int, 1>::Create();
        auto b1 = Chan<int, 1>::Create();
        auto b2 = Chan<int, 1>::Create();
        std::set<int> chosen_indices;
        auto rand_cap = std::make_shared<CompletionCapture>();
        std::atomic<int> round{0};
        std::atomic<bool> mapping_ok{true};

        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, rand_cap, "select_random_index"),
                          FunctionalExternalContext(
                              [b0, b1, b2, &chosen_indices, &round, &mapping_ok](const ExternalResumeInput& in) {
                                  if (in.reason != ExternalResumeReason::FirstRun) {
                                      auto* sr = in.wait_result.TryGet<ExternalSelectResult>();
                                      if (!sr || sr->status != ExternalSelectStatus::Selected || !sr->has_value) {
                                          mapping_ok.store(false, std::memory_order_release);
                                          return ExternalAction::Complete();
                                      }
                                      auto* del = sr->delivery.TryGet<ExternalChannelDelivery<int, 1>>();
                                      const int v = del->TakeValue();
                                      del->Confirm();
                                      if (v != (sr->index + 1) * 100)
                                          mapping_ok.store(false, std::memory_order_release);
                                      chosen_indices.insert(sr->index);
                                      int sink = 0;
                                      while (b0->TryRead(sink) == 0) {
                                      }
                                      while (b1->TryRead(sink) == 0) {
                                      }
                                      while (b2->TryRead(sink) == 0) {
                                      }
                                  }
                                  if (round.fetch_add(1, std::memory_order_acq_rel) >= 60)
                                      return ExternalAction::Complete();
                                  (void)b0->TryWrite(100);
                                  (void)b1->TryWrite(200);
                                  (void)b2->TryWrite(300);
                                  ExternalSelectBuilder b;
                                  b.CaseRead(b0).CaseRead(b1).CaseRead(b2);
                                  return ExternalAction::Wait(b.BuildWaitRequest());
                              }))
                          .ok);
        BOOST_REQUIRE(rand_cap->Wait());
        BOOST_CHECK(mapping_ok.load(std::memory_order_acquire));
        BOOST_CHECK_GE(chosen_indices.size(), 2u);
    }

    /**
     * 5. 同通道读写分支不得自配对；超时后全部撤销。
     */
    {
        auto self_ch = Chan<int, 0>::Create();
        auto self_cap = std::make_shared<CompletionCapture>();
        std::atomic<int> self_status{-1};
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, self_cap, "select_no_self_pair"),
                          FunctionalExternalContext([self_ch, &self_status](const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun) {
                                  ExternalSelectBuilder b;
                                  b.CaseRead(self_ch).CaseWrite(self_ch, 77).CaseTimeout(25);
                                  return ExternalAction::Wait(b.BuildWaitRequest());
                              }
                              auto* sr = in.wait_result.TryGet<ExternalSelectResult>();
                              self_status.store(sr ? static_cast<int>(sr->status) : -2, std::memory_order_release);
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(self_cap->Wait());
        BOOST_CHECK_EQUAL(
            self_status.load(std::memory_order_acquire), static_cast<int>(ExternalSelectStatus::TimedOut));
        BOOST_CHECK_EQUAL(self_ch->Stats().send_waiters, 0u);
        BOOST_CHECK_EQUAL(self_ch->Stats().recv_waiters, 0u);
    }

    /**
     * 6. 关闭分支可选中（closed=true, has_value=false）且不消费缓冲残留；
     *    Default 优先于 CaseTimeout，且零缓冲写配对时不等待读回执。
     */
    {
        auto closed_buf = Chan<int, 4>::Create();
        BOOST_CHECK_EQUAL(closed_buf->TryWrite(42), 0);
        closed_buf->Close();
        auto open_empty = Chan<int, 0>::Create();

        auto closed_cap = std::make_shared<CompletionCapture>();
        std::atomic<bool> closed_ok{false};
        BOOST_REQUIRE(
            SubmitExternalTask(
                MakeFixedOptions(pin_a, closed_cap, "select_closed_branch"),
                FunctionalExternalContext([open_empty, closed_buf, &closed_ok](const ExternalResumeInput& in) {
                    if (in.reason == ExternalResumeReason::FirstRun) {
                        ExternalSelectBuilder b;
                        b.CaseRead(open_empty).CaseRead(closed_buf).Default();
                        return ExternalAction::Wait(b.BuildWaitRequest());
                    }
                    auto* sr = in.wait_result.TryGet<ExternalSelectResult>();
                    if (sr && sr->status == ExternalSelectStatus::Selected && sr->index == 1 && sr->closed
                        && !sr->has_value && closed_buf->Stats().buffered == 1) {
                        closed_ok.store(true, std::memory_order_release);
                    }
                    return ExternalAction::Complete();
                }))
                .ok);
        BOOST_REQUIRE(closed_cap->Wait());
        BOOST_CHECK(closed_ok.load(std::memory_order_acquire));

        auto def_cap = std::make_shared<CompletionCapture>();
        std::atomic<int> def_st{-1};
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, def_cap, "select_default_beats_timeout"),
                          FunctionalExternalContext([open_empty, &def_st](const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun) {
                                  ExternalSelectBuilder b;
                                  b.CaseRead(open_empty).CaseTimeout(0).Default();
                                  return ExternalAction::Wait(b.BuildWaitRequest());
                              }
                              auto* sr = in.wait_result.TryGet<ExternalSelectResult>();
                              def_st.store(sr ? static_cast<int>(sr->status) : -2, std::memory_order_release);
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(def_cap->Wait());
        BOOST_CHECK_EQUAL(def_st.load(std::memory_order_acquire), static_cast<int>(ExternalSelectStatus::Default));

        /**
         * Default + 零缓冲写命中等待读者：写者不等回执即返回 Selected，
         * 即使读者稍后才调用 Fail 也不反判。
         */
        auto def_zero = Chan<int, 0>::Create();
        auto reader_release = CoSignal::Create();
        auto reader_cap = std::make_shared<CompletionCapture>();
        auto held_del = std::make_shared<std::optional<ExternalChannelDelivery<int, 0>>>();
        BOOST_REQUIRE(
            SubmitExternalTask(
                MakeAnyOptions(reader_cap, "select_default_zero_reader"),
                FunctionalExternalContext([def_zero, reader_release, held_del](const ExternalResumeInput& in) {
                    if (in.reason == ExternalResumeReason::FirstRun)
                        return ExternalAction::Wait(ExternalWaitChanRead(def_zero));
                    if (!held_del->has_value()) {
                        auto* rr = in.wait_result.TryGet<ExternalChannelReadResult<int, 0>>();
                        if (!rr || !rr->delivery)
                            return ExternalAction::Fail("missing delivery");
                        *held_del = std::move(rr->delivery);
                        return ExternalAction::Wait(ExternalWaitSignal(reader_release));
                    }
                    (*held_del)->Fail();
                    held_del->reset();
                    return ExternalAction::Complete();
                }))
                .ok);
        BOOST_REQUIRE(WaitUntil([&] { return def_zero->Stats().recv_waiters == 1; }));

        auto def_w_cap = std::make_shared<CompletionCapture>();
        std::atomic<int> def_w_st{-1};
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, def_w_cap, "select_default_zero_writer"),
                          FunctionalExternalContext([def_zero, &def_w_st](const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun) {
                                  ExternalSelectBuilder b;
                                  b.CaseWrite(def_zero, 55).Default();
                                  return ExternalAction::Wait(b.BuildWaitRequest());
                              }
                              auto* sr = in.wait_result.TryGet<ExternalSelectResult>();
                              def_w_st.store(sr ? static_cast<int>(sr->status) : -2, std::memory_order_release);
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(def_w_cap->Wait());
        BOOST_CHECK_EQUAL(def_w_st.load(std::memory_order_acquire), static_cast<int>(ExternalSelectStatus::Selected));
        reader_release->Notify();
        BOOST_REQUIRE(reader_cap->Wait());
    }

    /**
     * 7. CaseTimeout 只约束配对阶段，不约束配对后的零缓冲交付回执。
     */
    {
        auto rcpt_sel_ch = Chan<int, 0>::Create();
        auto slow_confirm_sig = CoSignal::Create();
        auto reader_paired_sig = CoSignal::Create();
        auto reader_cap = std::make_shared<CompletionCapture>();
        auto held_del = std::make_shared<std::optional<ExternalChannelDelivery<int, 0>>>();

        BOOST_REQUIRE(SubmitExternalTask(
                          MakeAnyOptions(reader_cap, "select_slow_receipt_reader"),
                          FunctionalExternalContext([rcpt_sel_ch, slow_confirm_sig, reader_paired_sig, held_del](
                                                        const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun)
                                  return ExternalAction::Wait(ExternalWaitChanRead(rcpt_sel_ch));
                              if (!held_del->has_value()) {
                                  auto* rr = in.wait_result.TryGet<ExternalChannelReadResult<int, 0>>();
                                  if (!rr || !rr->delivery)
                                      return ExternalAction::Fail("missing delivery");
                                  *held_del = std::move(rr->delivery);
                                  reader_paired_sig->Notify();
                                  return ExternalAction::Wait(ExternalWaitSignal(slow_confirm_sig));
                              }
                              (*held_del)->Confirm();
                              held_del->reset();
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(WaitUntil([&] { return rcpt_sel_ch->Stats().recv_waiters == 1; }));

        auto writer_cap = std::make_shared<CompletionCapture>();
        std::atomic<int> writer_st{-1};
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, writer_cap, "select_timeout_vs_receipt_writer"),
                          FunctionalExternalContext([rcpt_sel_ch, &writer_st](const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun) {
                                  ExternalSelectBuilder b;
                                  b.CaseWrite(rcpt_sel_ch, 888).CaseTimeout(20);
                                  return ExternalAction::Wait(b.BuildWaitRequest());
                              }
                              auto* sr = in.wait_result.TryGet<ExternalSelectResult>();
                              writer_st.store(sr ? static_cast<int>(sr->status) : -2, std::memory_order_release);
                              return ExternalAction::Complete();
                          }))
                          .ok);

        /**
         * 读者配对后超过 20ms 超时窗再确认：写者必须仍以 Selected 成功。
         */
        BOOST_REQUIRE(WaitUntil([&] { return rcpt_sel_ch->Stats().recv_waiters == 0; }));
        std::this_thread::sleep_for(50ms);
        slow_confirm_sig->Notify();
        BOOST_REQUIRE(reader_cap->Wait());
        BOOST_REQUIRE(writer_cap->Wait());
        BOOST_CHECK_EQUAL(writer_st.load(std::memory_order_acquire), static_cast<int>(ExternalSelectStatus::Selected));
    }

    /**
     * 8. 放弃已匹配的 select 读交付对象（显式 Fail 与未确认丢弃）自动结算失败回执（零缓冲原生写者得 -2）；
     *    挂起中取消、空选择以及并发取消/超时与配对竞争均干净收口。
     */
    for (bool explicit_fail : {false, true}) {
        auto abandon_ch = Chan<int, 0>::Create();
        std::atomic<int> cpp_w_rc{-99};
        g_scheduler->RegistCoroutineTaskOn(
            worker_b, [abandon_ch, &cpp_w_rc]() { cpp_w_rc.store(abandon_ch->Write(314), std::memory_order_release); });
        BOOST_REQUIRE(WaitUntil([&] { return abandon_ch->Stats().send_waiters == 1; }));

        auto abandon_cap = std::make_shared<CompletionCapture>();
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, abandon_cap, "select_abandon_read_delivery"),
                          FunctionalExternalContext([abandon_ch, explicit_fail](const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun) {
                                  ExternalSelectBuilder b;
                                  b.CaseRead(abandon_ch);
                                  return ExternalAction::Wait(b.BuildWaitRequest());
                              }
                              if (explicit_fail) {
                                  auto* sr = in.wait_result.TryGet<ExternalSelectResult>();
                                  auto* del = sr ? sr->delivery.TryGet<ExternalChannelDelivery<int, 0>>() : nullptr;
                                  if (del)
                                      del->Fail();
                              }
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(abandon_cap->Wait());
        BOOST_REQUIRE(WaitUntil([&] { return cpp_w_rc.load(std::memory_order_acquire) != -99; }));
        BOOST_CHECK_EQUAL(cpp_w_rc.load(std::memory_order_acquire), -2);
        BOOST_CHECK_EQUAL(abandon_ch->Stats().send_waiters, 0u);
        BOOST_CHECK_EQUAL(abandon_ch->Stats().recv_waiters, 0u);
    }

    /**
     * 并发 Probe/PairWithReceipt/取消/超时竞争抽压：验证无悬挂与零残留等待者。
     */
    {
        auto churn_ch = Chan<int, 0>::Create();
        for (int round = 0; round < 16; ++round) {
            auto r_cap = std::make_shared<CompletionCapture>();
            auto w_cap = std::make_shared<CompletionCapture>();
            auto r_sub = SubmitExternalTask(
                MakeAnyOptions(r_cap, "select_churn_reader"),
                FunctionalExternalContext([churn_ch](const ExternalResumeInput& in) {
                    if (in.reason == ExternalResumeReason::FirstRun)
                        return ExternalAction::Wait(ExternalWaitChanTryRead(churn_ch, 15));
                    auto* rr = in.wait_result.TryGet<ExternalChannelReadResult<int, 0>>();
                    if (rr && rr->status == ExternalChannelStatus::Ok && rr->delivery)
                        rr->delivery->Confirm();
                    return ExternalAction::Complete();
                }));
            auto w_sub = SubmitExternalTask(
                MakeFixedOptions(pin_a, w_cap, "select_churn_writer"),
                FunctionalExternalContext([churn_ch, round](const ExternalResumeInput& in) {
                    if (in.reason == ExternalResumeReason::FirstRun) {
                        ExternalSelectBuilder b;
                        b.CaseWrite(churn_ch, round).CaseTimeout(20);
                        return ExternalAction::Wait(b.BuildWaitRequest());
                    }
                    return ExternalAction::Complete();
                }));
            BOOST_REQUIRE(r_sub.ok && w_sub.ok);
            if (round % 3 == 0)
                r_sub.cancel_token.RequestCancel();
            else if (round % 3 == 1)
                w_sub.cancel_token.RequestCancel();
            BOOST_REQUIRE(r_cap->Wait());
            BOOST_REQUIRE(w_cap->Wait());
        }
        BOOST_CHECK_EQUAL(churn_ch->Stats().send_waiters, 0u);
        BOOST_CHECK_EQUAL(churn_ch->Stats().recv_waiters, 0u);
    }

    /**
     * 空选择请求与含空通道分支的选择请求均须快速失败，不得永久挂起。
     */
    {
        auto empty_cap = std::make_shared<CompletionCapture>();
        std::atomic<int> empty_st{-1};
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, empty_cap, "select_empty"),
                          FunctionalExternalContext([&empty_st](const ExternalResumeInput& in) {
                              if (in.reason == ExternalResumeReason::FirstRun) {
                                  ExternalSelectBuilder b;
                                  return ExternalAction::Wait(b.BuildWaitRequest());
                              }
                              auto* sr = in.wait_result.TryGet<ExternalSelectResult>();
                              empty_st.store(sr ? static_cast<int>(sr->status) : -2, std::memory_order_release);
                              return ExternalAction::Complete();
                          }))
                          .ok);
        BOOST_REQUIRE(empty_cap->Wait());
        BOOST_CHECK_EQUAL(empty_st.load(std::memory_order_acquire), static_cast<int>(ExternalSelectStatus::Failed));

        auto valid_ch = Chan<int, 0>::Create();
        for (bool mixed : {false, true}) {
            auto null_sel_cap = std::make_shared<CompletionCapture>();
            std::atomic<int> null_sel_st{-1};
            std::atomic<int> null_sel_reason{-1};
            BOOST_REQUIRE(SubmitExternalTask(
                              MakeFixedOptions(pin_a, null_sel_cap, "select_null_chan"),
                              FunctionalExternalContext([valid_ch, mixed, &null_sel_st, &null_sel_reason](
                                                            const ExternalResumeInput& in) {
                                  if (in.reason == ExternalResumeReason::FirstRun) {
                                      ExternalSelectBuilder b;
                                      if (mixed)
                                          b.CaseRead(valid_ch);
                                      b.CaseRead(std::shared_ptr<Chan<int, 0>>{});
                                      return ExternalAction::Wait(b.BuildWaitRequest());
                                  }
                                  auto* sr = in.wait_result.TryGet<ExternalSelectResult>();
                                  null_sel_st.store(sr ? static_cast<int>(sr->status) : -2, std::memory_order_release);
                                  null_sel_reason.store(static_cast<int>(in.reason), std::memory_order_release);
                                  return ExternalAction::Complete();
                              }))
                              .ok);
            BOOST_REQUIRE(null_sel_cap->Wait());
            BOOST_CHECK_EQUAL(
                null_sel_st.load(std::memory_order_acquire), static_cast<int>(ExternalSelectStatus::Failed));
            BOOST_CHECK_EQUAL(
                null_sel_reason.load(std::memory_order_acquire), static_cast<int>(ExternalResumeReason::WaitFailed));
        }
        BOOST_CHECK_EQUAL(valid_ch->Stats().recv_waiters, 0u);
    }

    {
        auto c1 = Chan<int, 0>::Create();
        auto c2 = Chan<int, 1>::Create();
        auto cancel_cap = std::make_shared<CompletionCapture>();
        std::atomic<int> cancel_st{-1};
        auto sub = SubmitExternalTask(
            MakeFixedOptions(pin_a, cancel_cap, "select_cancel_parked"),
            FunctionalExternalContext([c1, c2, &cancel_st](const ExternalResumeInput& in) {
                if (in.reason == ExternalResumeReason::FirstRun) {
                    ExternalSelectBuilder b;
                    b.CaseRead(c1).CaseRead(c2);
                    return ExternalAction::Wait(b.BuildWaitRequest());
                }
                auto* sr = in.wait_result.TryGet<ExternalSelectResult>();
                cancel_st.store(sr ? static_cast<int>(sr->status) : -2, std::memory_order_release);
                return ExternalAction::Complete();
            }));
        BOOST_REQUIRE(sub.ok);
        BOOST_REQUIRE(WaitUntil([&] { return c1->Stats().recv_waiters == 1 && c2->Stats().recv_waiters == 1; }));
        BOOST_CHECK(sub.cancel_token.RequestCancel());
        BOOST_REQUIRE(cancel_cap->Wait());
        BOOST_CHECK_EQUAL(cancel_st.load(std::memory_order_acquire), static_cast<int>(ExternalSelectStatus::Cancelled));
        BOOST_CHECK_EQUAL(c1->Stats().recv_waiters, 0u);
        BOOST_CHECK_EQUAL(c2->Stats().recv_waiters, 0u);
    }

    /**
     * 9. Select 读写选胜后零堆分配结算校验（验证预分配结果载体与交付载体生效，且跨类型 TryGet 隔离）。
     */
    {
        auto sel_pre_w = Chan<int, 0>::Create();
        auto sel_pre_r = Chan<int, 0>::Create();
        auto sel_pre_idle = Chan<int, 1>::Create();

        /* 9a. Select 写分支选胜后 OnWake->SettleWinner 零堆分配。 */
        auto sw_cap = std::make_shared<CompletionCapture>();
        std::atomic<int> sw_status{-1};
        std::atomic<int> sw_idx{-1};
        std::atomic<bool> sw_tags_ok{false};
        std::atomic<int> sw_allocs{-1};
        std::atomic<int> sw_oom_hits{-1};
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, sw_cap, "select_prealloc_write"),
                          FunctionalExternalContext(
                              [sel_pre_idle, sel_pre_w, &sw_status, &sw_idx, &sw_tags_ok, &sw_allocs, &sw_oom_hits](
                                  const ExternalResumeInput& in) {
                                  if (in.reason == ExternalResumeReason::FirstRun) {
                                      ExternalSelectBuilder b;
                                      b.CaseRead(sel_pre_idle).CaseWrite(sel_pre_w, 9191);
                                      return ExternalAction::Wait(b.BuildWaitRequest());
                                  }
#if defined(__linux__)
                                  const auto snap = DisarmPostAdmitAllocWatch();
                                  sw_allocs.store(snap.allocs, std::memory_order_release);
                                  sw_oom_hits.store(snap.oom_hits, std::memory_order_release);
#else
                                  sw_allocs.store(0, std::memory_order_release);
                                  sw_oom_hits.store(0, std::memory_order_release);
#endif
                                  auto* sr = in.wait_result.TryGet<ExternalSelectResult>();
                                  const bool tags_ok =
                                      in.wait_result.TryGet<ExternalMutexLease>() == nullptr
                                      && in.wait_result.TryGet<ExternalChannelWriteResult>() == nullptr;
                                  sw_tags_ok.store(tags_ok, std::memory_order_release);
                                  if (sr) {
                                      sw_status.store(static_cast<int>(sr->status), std::memory_order_release);
                                      sw_idx.store(sr->index, std::memory_order_release);
                                  }
                                  return ExternalAction::Complete();
                              }))
                          .ok);
        BOOST_REQUIRE(WaitUntil([&] { return sel_pre_w->Stats().send_waiters == 1; }));

        auto gate_w = std::make_shared<ThreadGate>();
        std::atomic<bool> blocker_w_done{false};
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, nullptr, "select_prealloc_w_blocker"),
                          FunctionalExternalContext(
                              [gate_w](const ExternalResumeInput&) {
                                  gate_w->Pass();
                                  return ExternalAction::Complete();
                              },
                              [&blocker_w_done](ExternalDestroyReason) {
                                  blocker_w_done.store(true, std::memory_order_release);
#if defined(__linux__)
                                  ArmPostAdmitAllocWatch(kPostAdmitExpectedWorkerAllocs + 1);
#endif
                              }))
                          .ok);
        BOOST_REQUIRE(gate_w->WaitEntered());

        std::atomic<int> cpp_read_val{-1};
        g_scheduler->RegistCoroutineTaskOn(worker_b, [sel_pre_w, &cpp_read_val]() {
            int out = -1;
            if (sel_pre_w->Read(out) == 0)
                cpp_read_val.store(out, std::memory_order_release);
        });
        BOOST_REQUIRE(WaitUntil([&] { return cpp_read_val.load(std::memory_order_acquire) == 9191; }));
        gate_w->Open();

        BOOST_REQUIRE(sw_cap->Wait());
        BOOST_REQUIRE(WaitUntil([&] { return blocker_w_done.load(std::memory_order_acquire); }));
        BOOST_CHECK_EQUAL(sw_status.load(std::memory_order_acquire), static_cast<int>(ExternalSelectStatus::Selected));
        BOOST_CHECK_EQUAL(sw_idx.load(std::memory_order_acquire), 1);
        BOOST_CHECK(sw_tags_ok.load(std::memory_order_acquire));
#if defined(__linux__)
        BOOST_CHECK_EQUAL(sw_allocs.load(std::memory_order_acquire), kPostAdmitExpectedWorkerAllocs);
        BOOST_CHECK_EQUAL(sw_oom_hits.load(std::memory_order_acquire), 0);
#endif

        /* 9b. Select 读分支选胜后 OnWake->SettleWinner->CompleteExternal 零堆分配。 */
        auto sr_cap = std::make_shared<CompletionCapture>();
        std::atomic<int> sr_status{-1};
        std::atomic<int> sr_val{-1};
        std::atomic<int> sr_allocs{-1};
        std::atomic<int> sr_oom_hits{-1};
        BOOST_REQUIRE(
            SubmitExternalTask(
                MakeFixedOptions(pin_a, sr_cap, "select_prealloc_read"),
                FunctionalExternalContext([sel_pre_idle, sel_pre_r, &sr_status, &sr_val, &sr_allocs, &sr_oom_hits](
                                              const ExternalResumeInput& in) {
                    if (in.reason == ExternalResumeReason::FirstRun) {
                        ExternalSelectBuilder b;
                        b.CaseRead(sel_pre_idle).CaseRead(sel_pre_r);
                        return ExternalAction::Wait(b.BuildWaitRequest());
                    }
#if defined(__linux__)
                    const auto snap = DisarmPostAdmitAllocWatch();
                    sr_allocs.store(snap.allocs, std::memory_order_release);
                    sr_oom_hits.store(snap.oom_hits, std::memory_order_release);
#else
                    sr_allocs.store(0, std::memory_order_release);
                    sr_oom_hits.store(0, std::memory_order_release);
#endif
                    auto* sr = in.wait_result.TryGet<ExternalSelectResult>();
                    if (sr && sr->status == ExternalSelectStatus::Selected && sr->has_value && sr->index == 1) {
                        auto* del = sr->delivery.TryGet<ExternalChannelDelivery<int, 0>>();
                        if (del && del->Valid()) {
                            sr_val.store(del->TakeValue(), std::memory_order_release);
                            del->Confirm();
                            sr_status.store(static_cast<int>(sr->status), std::memory_order_release);
                        }
                    }
                    return ExternalAction::Complete();
                }))
                .ok);
        BOOST_REQUIRE(WaitUntil([&] { return sel_pre_r->Stats().recv_waiters == 1; }));

        auto gate_r = std::make_shared<ThreadGate>();
        std::atomic<bool> blocker_r_done{false};
        BOOST_REQUIRE(SubmitExternalTask(
                          MakeFixedOptions(pin_a, nullptr, "select_prealloc_r_blocker"),
                          FunctionalExternalContext(
                              [gate_r](const ExternalResumeInput&) {
                                  gate_r->Pass();
                                  return ExternalAction::Complete();
                              },
                              [&blocker_r_done](ExternalDestroyReason) {
                                  blocker_r_done.store(true, std::memory_order_release);
#if defined(__linux__)
                                  ArmPostAdmitAllocWatch(kPostAdmitExpectedWorkerAllocs + 1);
#endif
                              }))
                          .ok);
        BOOST_REQUIRE(gate_r->WaitEntered());

        std::atomic<int> cpp_write_rc{-99};
        g_scheduler->RegistCoroutineTaskOn(worker_b, [sel_pre_r, &cpp_write_rc]() {
            cpp_write_rc.store(sel_pre_r->Write(4242), std::memory_order_release);
        });
        BOOST_REQUIRE(WaitUntil([&] { return sel_pre_r->Stats().recv_waiters == 0; }));
        gate_r->Open();

        BOOST_REQUIRE(sr_cap->Wait());
        BOOST_REQUIRE(WaitUntil([&] { return blocker_r_done.load(std::memory_order_acquire); }));
        BOOST_REQUIRE(WaitUntil([&] { return cpp_write_rc.load(std::memory_order_acquire) != -99; }));
        BOOST_CHECK_EQUAL(cpp_write_rc.load(std::memory_order_acquire), 0);
        BOOST_CHECK_EQUAL(sr_status.load(std::memory_order_acquire), static_cast<int>(ExternalSelectStatus::Selected));
        BOOST_CHECK_EQUAL(sr_val.load(std::memory_order_acquire), 4242);
#if defined(__linux__)
        BOOST_CHECK_EQUAL(sr_allocs.load(std::memory_order_acquire), kPostAdmitExpectedWorkerAllocs);
        BOOST_CHECK_EQUAL(sr_oom_hits.load(std::memory_order_acquire), 0);
#endif
        BOOST_CHECK_EQUAL(sel_pre_idle->Stats().recv_waiters, 0u);
        BOOST_CHECK_EQUAL(sel_pre_w->Stats().send_waiters, 0u);
        BOOST_CHECK_EQUAL(sel_pre_r->Stats().recv_waiters, 0u);
    }

    /**
     * 10. 原生 CoSelect::Run 既有返回码契约保持不变，且 select 统计收支平衡。
     */
    {
        auto native_ch = Chan<int, 0>::Create();
        std::atomic<int> native_def_rc{-99};
        std::atomic<int> native_to_rc{-99};
        std::atomic<bool> native_done{false};
        g_scheduler->RegistCoroutineTaskOn(worker_b, [native_ch, &native_def_rc, &native_to_rc, &native_done]() {
            int out = 0;
            native_def_rc.store(CoSelect().CaseRead(native_ch, out).Default().Run(), std::memory_order_release);
            native_to_rc.store(CoSelect().CaseRead(native_ch, out).CaseTimeout(10).Run(), std::memory_order_release);
            native_done.store(true, std::memory_order_release);
        });
        BOOST_REQUIRE(WaitUntil([&] { return native_done.load(std::memory_order_acquire); }));
        BOOST_CHECK_EQUAL(native_def_rc.load(std::memory_order_acquire), -1);
        BOOST_CHECK_EQUAL(native_to_rc.load(std::memory_order_acquire), -1);
    }

    const auto sel_stats = GetChanSelectStats();
    BOOST_CHECK_EQUAL(
        sel_stats.select_total,
        sel_stats.select_completed_total + sel_stats.select_default_total + sel_stats.select_timed_out_total
            + sel_stats.select_cancelled_total + sel_stats.select_failed_total);

    BOOST_CHECK(ReleaseExternalWorkerPin(pin_a) == ExternalWorkerPinStatus::Ok);
}

BOOST_AUTO_TEST_SUITE_END()
