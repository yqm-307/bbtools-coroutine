/**
 * @file Test_co_signal.cc
 * @brief CoSignal 一次性广播信号的窄接口回归：Notify() 广播、晚到完成、
 *        幂等、入口优先级、超时/取消摘除隔离与单次分配失败后的恢复。
 *
 * 只使用公开面 Notify() 与 Wait(const WaitOptions&)；CoSignal 是一次性
 * 信号无轮次复用，每个等待轮次使用独立信号对象。
 *
 * 进程模型：每 CTest 模式一个独立进程，worker 数经环境变量
 * BBT_CO_SIGNAL_WORKERS 传入（1=单 Processer 确定性交错，2=跨 Processer），
 * 在首次提交协程任务前的 EnsureRuntime/call_once 内固定。
 *
 * 确定性手段：协程内握手用 atomic 标志 + bbtco_yield 让权自旋（真实因果，
 * 不猜 sleep 窗口），主线程汇合与收口用 RequireCount——超时时打印诊断并
 * std::_Exit(EXIT_FAILURE)，绝不带着悬挂在途协程的栈对象退回用例。
 *
 * 挂起证明（仅 w1 成立）：等待者协程按提交顺序先运行，原地自旋握手期间
 * 独占唯一 worker；主线程在全部等待者完成握手后提交一个标记协程，它只有
 * 在没有任何协程继续占用 worker 时才会被调度——标记完成且等待者均未收口，
 * 即全部等待者已真实挂起。w2 下等待者可并行运行，同一形态只作同步屏障，
 * 不构成挂起证明。
 */
#define BOOST_TEST_DYN_LINK
#define BOOST_TEST_MAIN
#include <boost/test/included/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <new>
#include <thread>

#include <bbt/coroutine/coroutine.hpp>
#include <bbt/coroutine/detail/Coroutine.hpp>
#include <bbt/coroutine/detail/GlobalConfig.hpp>
#include <bbt/coroutine/detail/Scheduler.hpp>
#include <bbt/coroutine/sync/CoSignal.hpp>

using namespace bbt::co;
using namespace bbt::co::sync;

namespace {

constexpr int kBudgetMs = 10000;

/**
 * 与 Test_combined_wait 同款进程寿命模型：runtime 只初始化一次，
 * 在第一个 bbtco 提交前固定 worker 数。
 */
void EnsureRuntime()
{
    static std::once_flag once;
    std::call_once(once, []() {
        const char* env = std::getenv("BBT_CO_SIGNAL_WORKERS");
        int workers = env ? std::atoi(env) : 1;
        if (workers < 1)
            workers = 1;
        g_bbt_coroutine_config->m_cfg_static_thread_num = workers;
        bbt::co::detail::Scheduler::GetInstance()->Start();
    });
}

/**
 * 有界等待真实计数到数。超时不是用例级失败返回：在途协程仍引用本用例
 * 栈对象，带着悬挂引用退回必然悬垂——打印诊断后直接终止进程，
 * 由 CTest 以非零退出报告失败。
 */
void RequireCount(std::atomic<int>& cnt, int expect, const char* what)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kBudgetMs);
    while (cnt.load() < expect) {
        if (std::chrono::steady_clock::now() > deadline) {
            std::fprintf(
                stderr, "[co_signal] FATAL barrier timeout: %s count=%d expect=%d\n", what, cnt.load(), expect);
            std::fflush(stderr);
            std::_Exit(EXIT_FAILURE);
        }
        std::this_thread::yield();
    }
}

/**
 * 协程内因果屏障：等到 flag 为真，期间反复让权——等价「等另一协程推进到
 * 某点」，无 sleep 猜窗口。
 */
inline void CoWaitFlag(const std::atomic<bool>& flag)
{
    while (!flag.load(std::memory_order_acquire))
        bbtco_yield;
}

/**
 * 单次分配失败注入：t_fail_next 置位后本线程下一次 operator new 抛
 * bad_alloc（一次性消费）；t_count_all 打开时对本线程每次分配计数，
 * 用于与注入命中数互相印证（见 wake_fault 原型的原生线程注入形态）。
 */
inline thread_local bool t_fail_next = false;
inline thread_local bool t_count_all = false;
inline thread_local int t_alloc_count = 0;
inline std::atomic<int> t_inject_hits{0};

} // namespace

void* operator new(std::size_t n)
{
    if (t_count_all)
        ++t_alloc_count;
    if (t_fail_next) {
        t_fail_next = false;
        t_inject_hits.fetch_add(1);
        throw std::bad_alloc();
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

namespace {

/**
 * 广播等待组：n 个等待者协程原地自旋握手后进入 Wait；主线程待全部完成
 * 握手后提交标记协程。w1 下标记完成即全部等待者已挂起（见文件头），
 * w2 下仅保证等待者都已进入等待路径。
 */
struct BroadcastGroup {
    CoSignal sig;
    const int waiters;
    std::atomic<int> entry{0}, fin{0}, marker_done{0}, completed{0}, other{0}, exc{0};
    std::atomic<bool> entered{false};

    explicit BroadcastGroup(int n)
        : waiters(n)
    {
    }

    void Spawn()
    {
        for (int i = 0; i < waiters; ++i) {
            bbtco [this]() {
                try {
                    entry.fetch_add(1);
                    CoWaitFlag(entered);
                    const WaitOptions opt{};
                    if (sig.Wait(opt) == WaitStatus::Completed)
                        completed.fetch_add(1);
                    else
                        other.fetch_add(1);
                } catch (...) {
                    exc.fetch_add(1);
                }
                fin.fetch_add(1);
            };
        }
    }

    /** 全部等待者完成握手后放行，并以标记协程建立挂起证据（w1）/屏障（w2） */
    void ArmAndProve()
    {
        RequireCount(entry, waiters, "broadcast waiters entered");
        entered.store(true, std::memory_order_release);
        bbtco [this]() {
            marker_done.fetch_add(1);
        };
        RequireCount(marker_done, 1, "park marker finished");
    }
};

} // namespace

BOOST_AUTO_TEST_SUITE(CoSignalTest)

/**
 * 1. 非协程上下文：主线程直接 Wait 返回 InvalidContext，即使信号已通知——
 *    入口上下文校验先于已通知快路径，不建立等待。
 */
BOOST_AUTO_TEST_CASE(t_invalid_context_preempts_notified)
{
    CoSignal sig;
    sig.Notify();
    WaitOptions opt{};
    BOOST_CHECK(sig.Wait(opt) == WaitStatus::InvalidContext);
}

/**
 * 2. 广播核心：Notify 唤醒已挂起的全部等待者；重复 Notify 幂等。
 *    w1 下标记协程证明 Notify 必在全部等待者真实挂起后到达（晚到路径）。
 */
BOOST_AUTO_TEST_CASE(t_notify_wakes_all_parked_waiters_idempotent)
{
    EnsureRuntime();
    BroadcastGroup g(3);
    g.Spawn();
    g.ArmAndProve();
    BOOST_CHECK_EQUAL(g.fin.load(), 0);

    g.sig.Notify();
    /* 幂等：重复 Notify 无副作用，不产生新结果 */
    g.sig.Notify();
    RequireCount(g.fin, g.waiters, "parked waiters finished");
    BOOST_CHECK_EQUAL(g.exc.load(), 0);
    BOOST_CHECK_EQUAL(g.completed.load(), g.waiters);
    BOOST_CHECK_EQUAL(g.other.load(), 0);
}

/**
 * 3. 一次性持久：通知先于 Wait 到达不丢失（早到路径），同一协程内连续
 *    两个晚到等待都立即 Completed——等待不消耗通知。
 */
BOOST_AUTO_TEST_CASE(t_late_wait_completes_and_does_not_consume)
{
    EnsureRuntime();
    CoSignal sig;
    sig.Notify();
    std::atomic<int> fin{0}, completed{0}, other{0}, exc{0};

    bbtco [&]() {
        try {
            const WaitOptions opt{};
            for (int i = 0; i < 2; ++i) {
                if (sig.Wait(opt) == WaitStatus::Completed)
                    completed.fetch_add(1);
                else
                    other.fetch_add(1);
            }
        } catch (...) {
            exc.fetch_add(1);
        }
        fin.fetch_add(1);
    };
    RequireCount(fin, 1, "late waiter finished");
    BOOST_CHECK_EQUAL(exc.load(), 0);
    BOOST_CHECK_EQUAL(completed.load(), 2);
    BOOST_CHECK_EQUAL(other.load(), 0);
}

/**
 * 4. 超时摘除隔离：一个等待者真实超时收口 TimedOut 后摘除自身注册，
 *    不得中断其余等待者——无期限 control 仍须由 Notify 以 Completed 收口。
 *    若 victim 的摘除误伤 control 的注册，control 永不收口，
 *    由 RequireCount 致命超时检出。
 */
BOOST_AUTO_TEST_CASE(t_timeout_waiter_removed_without_disturbing_others)
{
    EnsureRuntime();
    CoSignal sig;
    std::atomic<bool> control_entry{false};
    std::atomic<int> control_fin{0}, victim_fin{0};
    std::atomic<int> control_done{0}, victim_timeout{0}, other{0}, exc{0};

    bbtco [&]() {
        try {
            control_entry.store(true, std::memory_order_release);
            const WaitOptions opt{};
            if (sig.Wait(opt) == WaitStatus::Completed)
                control_done.fetch_add(1);
            else
                other.fetch_add(1);
        } catch (...) {
            exc.fetch_add(1);
        }
        control_fin.fetch_add(1);
    };
    bbtco [&]() {
        try {
            /* control 已进入 Wait 路径后再进入自己的限时等待（因果屏障） */
            CoWaitFlag(control_entry);
            WaitOptions opt{};
            opt.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
            if (sig.Wait(opt) == WaitStatus::TimedOut)
                victim_timeout.fetch_add(1);
            else
                other.fetch_add(1);
        } catch (...) {
            exc.fetch_add(1);
        }
        victim_fin.fetch_add(1);
    };

    /* victim 的收口只依赖自身真实定时器，不需要外部触发 */
    RequireCount(victim_fin, 1, "timed-out waiter finished");
    sig.Notify();
    RequireCount(control_fin, 1, "control waiter finished");
    BOOST_CHECK_EQUAL(exc.load(), 0);
    BOOST_CHECK_EQUAL(victim_timeout.load(), 1);
    BOOST_CHECK_EQUAL(control_done.load(), 1);
    BOOST_CHECK_EQUAL(other.load(), 0);
}

/**
 * 5. 取消摘除隔离：挂起中的等待者被协程级取消收口 Cancelled 后，
 *    不得中断其余等待者——control 仍由 Notify 以 Completed 收口。
 *    裸指针寿命：无限等待没有其它决议源，victim 收口必先于本次取消，
 *    故取消前对象必然存活；w1 下标记协程另证明其确已挂起。
 */
BOOST_AUTO_TEST_CASE(t_cancel_waiter_removed_without_disturbing_others)
{
    EnsureRuntime();
    CoSignal sig;
    std::atomic<int> victim_entered{0};
    std::atomic<bool> spin{false};
    std::atomic<int> control_fin{0}, victim_fin{0}, marker_done{0};
    std::atomic<int> control_done{0}, victim_cancelled{0}, other{0}, exc{0};
    std::atomic<detail::Coroutine*> victim_co{nullptr};

    bbtco [&]() {
        try {
            const WaitOptions opt{};
            if (sig.Wait(opt) == WaitStatus::Completed)
                control_done.fetch_add(1);
            else
                other.fetch_add(1);
        } catch (...) {
            exc.fetch_add(1);
        }
        control_fin.fetch_add(1);
    };
    bbtco [&]() {
        try {
            victim_entered.fetch_add(1);
            CoWaitFlag(spin);
            victim_co.store(g_bbt_tls_coroutine_co, std::memory_order_release);
            const WaitOptions opt{};
            if (sig.Wait(opt) == WaitStatus::Cancelled)
                victim_cancelled.fetch_add(1);
            else
                other.fetch_add(1);
        } catch (...) {
            exc.fetch_add(1);
        }
        victim_fin.fetch_add(1);
    };

    /* victim 完成握手后放行并提交标记协程：w1 下其完成即 victim 已挂起 */
    RequireCount(victim_entered, 1, "victim entered");
    spin.store(true, std::memory_order_release);
    bbtco [&]() {
        marker_done.fetch_add(1);
    };
    RequireCount(marker_done, 1, "park marker finished");

    /* 无限等待只能由取消收口：取消发生时 victim 必然存活 */
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kBudgetMs);
        while (victim_co.load(std::memory_order_acquire) == nullptr) {
            if (std::chrono::steady_clock::now() > deadline) {
                std::fprintf(stderr, "[co_signal] FATAL barrier timeout: victim coroutine captured\n");
                std::fflush(stderr);
                std::_Exit(EXIT_FAILURE);
            }
            std::this_thread::yield();
        }
    }
    victim_co.load()->RequestCancel();
    RequireCount(victim_fin, 1, "cancelled waiter finished");
    sig.Notify();
    RequireCount(control_fin, 1, "control waiter finished");
    BOOST_CHECK_EQUAL(exc.load(), 0);
    BOOST_CHECK_EQUAL(victim_cancelled.load(), 1);
    BOOST_CHECK_EQUAL(control_done.load(), 1);
    BOOST_CHECK_EQUAL(other.load(), 0);
}

/**
 * 6. 预取消入口优先：协程在进入等待前已带取消请求时，Wait 直接返回
 *    Cancelled 不建立等待；即使信号已通知，预取消仍先于已通知快路径。
 *    取消在进入前已锁存，与 Notify 时序无关，落点确定。
 */
BOOST_AUTO_TEST_CASE(t_precancelled_entry_preempts_notified)
{
    EnsureRuntime();
    CoSignal sig;
    std::atomic<int> fin{0}, cancelled{0}, other{0}, exc{0};

    bbtco [&]() {
        try {
            g_bbt_tls_coroutine_co->RequestCancel();
            const WaitOptions opt{};
            if (sig.Wait(opt) == WaitStatus::Cancelled)
                cancelled.fetch_add(1);
            else
                other.fetch_add(1);
            /* 已通知后再次进入：预取消仍优先于已通知快路径 */
            sig.Notify();
            if (sig.Wait(opt) == WaitStatus::Cancelled)
                cancelled.fetch_add(1);
            else
                other.fetch_add(1);
        } catch (...) {
            exc.fetch_add(1);
        }
        fin.fetch_add(1);
    };
    RequireCount(fin, 1, "pre-cancelled waiter finished");
    BOOST_CHECK_EQUAL(exc.load(), 0);
    BOOST_CHECK_EQUAL(cancelled.load(), 2);
    BOOST_CHECK_EQUAL(other.load(), 0);
}

/**
 * 7. 已过期 deadline 入口优先：进入时 deadline 已过期的等待直接返回
 *    TimedOut 不建立等待，即使信号已通知。
 */
BOOST_AUTO_TEST_CASE(t_expired_entry_preempts_notified)
{
    EnsureRuntime();
    CoSignal sig;
    sig.Notify();
    std::atomic<int> fin{0}, timedout{0}, other{0}, exc{0};

    bbtco [&]() {
        try {
            WaitOptions opt{};
            opt.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
            if (sig.Wait(opt) == WaitStatus::TimedOut)
                timedout.fetch_add(1);
            else
                other.fetch_add(1);
        } catch (...) {
            exc.fetch_add(1);
        }
        fin.fetch_add(1);
    };
    RequireCount(fin, 1, "expired-entry waiter finished");
    BOOST_CHECK_EQUAL(exc.load(), 0);
    BOOST_CHECK_EQUAL(timedout.load(), 1);
    BOOST_CHECK_EQUAL(other.load(), 0);
}

/**
 * 8a. 通知线程单次分配失败：两个真实挂起的等待者（w1 有挂起证明）在一次
 *     Notify 注入单次底层 bad_alloc 后仍须全部以 Completed 恢复。
 *     命中数与另一组同形态等待者上未注入 Notify 的真实分配计数互相印证：
 *     Notify 真实零分配时命中为 0，本用例只证明零分配广播路径，
 *     不伪称故障覆盖。
 */
BOOST_AUTO_TEST_CASE(t_notify_single_alloc_failure_waiters_recover)
{
    EnsureRuntime();

    /* 同形态参照组：量出真实双等待者广播的 Notify 线程分配数 */
    int baseline_allocs = 0;
    {
        BroadcastGroup ref(2);
        ref.Spawn();
        ref.ArmAndProve();
        t_alloc_count = 0;
        t_count_all = true;
        ref.sig.Notify();
        t_count_all = false;
        baseline_allocs = t_alloc_count;
        RequireCount(ref.fin, ref.waiters, "reference broadcast finished");
    }

    BroadcastGroup g(2);
    g.Spawn();
    g.ArmAndProve();
    BOOST_CHECK_EQUAL(g.fin.load(), 0);

    t_fail_next = true;
    g.sig.Notify();
    const int hits = t_inject_hits.exchange(0);
    /* 零分配路径下注入未消费：显式复位，防止后续测试主线分配吃到残留注入 */
    t_fail_next = false;

    RequireCount(g.fin, g.waiters, "waiters recovered after injected failure");
    BOOST_CHECK_EQUAL(g.exc.load(), 0);
    BOOST_CHECK_EQUAL(g.completed.load(), g.waiters);
    BOOST_CHECK_EQUAL(g.other.load(), 0);
    /* 注入命中数不得超过通知路径真实分配数；两者同时为 0 即零分配证明 */
    BOOST_TEST_INFO("notify-path allocations=" << baseline_allocs << " inject_hits=" << hits);
    BOOST_CHECK(hits <= baseline_allocs);
}

/**
 * 8b. 等待建立单次分配失败：注入在 victim 协程线程内生效（建链分配全部
 *     发生在 Wait 内、协程未曾挂起，线程局部注入不受 worker 迁移影响）。
 *     bad_alloc 传播或 RuntimeUnavailable 均为契约允许的收口；
 *     之后原信号上新的等待者仍须真实挂起并由 Notify 完成，
 *     同一协程继续等待已通知信号也须正常。
 */
BOOST_AUTO_TEST_CASE(t_wait_setup_single_alloc_failure_reusable)
{
    EnsureRuntime();
    CoSignal sig;
    std::atomic<int> victim_fin{0}, injected{0}, unexpected{0}, hits_before{0};

    bbtco [&]() {
        hits_before.store(t_inject_hits.load(), std::memory_order_relaxed);
        t_fail_next = true;
        const WaitOptions opt{};
        try {
            const WaitStatus st = sig.Wait(opt);
            if (st == WaitStatus::RuntimeUnavailable)
                injected.fetch_add(1);
            else
                unexpected.fetch_add(1);
        } catch (const std::bad_alloc&) {
            injected.fetch_add(1);
        } catch (...) {
            unexpected.fetch_add(1);
        }
        t_fail_next = false;
        victim_fin.fetch_add(1);
    };
    RequireCount(victim_fin, 1, "injected victim finished");
    const int hits = t_inject_hits.load() - hits_before.load();

    /* 注入必须真实命中一次分配，否则本用例无意义 */
    BOOST_CHECK_EQUAL(hits, 1);
    BOOST_CHECK_EQUAL(unexpected.load(), 0);
    BOOST_CHECK_EQUAL(injected.load(), 1);

    /* 原信号未被半登记污染：新等待者真实走晚到广播路径完成 */
    std::atomic<int> reuse_entered{0};
    std::atomic<bool> spin{false};
    std::atomic<int> reuse_fin{0}, reuse_done{0}, reuse_marker{0}, reuse_other{0}, reuse_exc{0};
    bbtco [&]() {
        try {
            reuse_entered.fetch_add(1);
            CoWaitFlag(spin);
            const WaitOptions opt{};
            if (sig.Wait(opt) == WaitStatus::Completed)
                reuse_done.fetch_add(1);
            else
                reuse_other.fetch_add(1);
        } catch (...) {
            reuse_exc.fetch_add(1);
        }
        reuse_fin.fetch_add(1);
    };
    RequireCount(reuse_entered, 1, "reuse waiter entered");
    spin.store(true, std::memory_order_release);
    bbtco [&]() {
        reuse_marker.fetch_add(1);
    };
    RequireCount(reuse_marker, 1, "reuse park marker finished");
    sig.Notify();
    RequireCount(reuse_fin, 1, "reuse waiter finished");
    BOOST_CHECK_EQUAL(reuse_done.load(), 1);
    BOOST_CHECK_EQUAL(reuse_other.load(), 0);
    BOOST_CHECK_EQUAL(reuse_exc.load(), 0);

    /* 同一协程语境下的晚到完成：已通知信号不消耗 */
    std::atomic<int> late_fin{0}, late_done{0};
    bbtco [&]() {
        const WaitOptions opt{};
        if (sig.Wait(opt) == WaitStatus::Completed)
            late_done.fetch_add(1);
        late_fin.fetch_add(1);
    };
    RequireCount(late_fin, 1, "late reuse waiter finished");
    BOOST_CHECK_EQUAL(late_done.load(), 1);
}

/**
 * 工厂创建入口：sync::CoSignal::Create() 返回 SPtr，语义与栈实例一致。
 */
BOOST_AUTO_TEST_CASE(t_create_factory_notify_and_wait)
{
    EnsureRuntime();
    sync::CoSignal::SPtr sig = sync::CoSignal::Create();
    BOOST_REQUIRE(sig != nullptr);

    std::atomic<int> fin{0};
    std::atomic<int> completed{0};
    bbtco [sig, &fin, &completed]() {
        if (sig->Wait(WaitOptions{}) == WaitStatus::Completed)
            completed.fetch_add(1);
        fin.fetch_add(1);
    };

    sig->Notify();
    RequireCount(fin, 1, "factory signal waiter finished");
    BOOST_CHECK_EQUAL(completed.load(), 1);
}

BOOST_AUTO_TEST_SUITE_END()
