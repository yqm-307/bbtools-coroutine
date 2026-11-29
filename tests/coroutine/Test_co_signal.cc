/**
 * @file Test_co_signal.cc
 * @brief CoSignal 广播信号最小确定性回归：持久广播置位、wait-any
 *        首胜与摘除收口。
 *
 * 进程模型：每 CTest 模式一个独立进程，worker 数经环境变量
 * BBT_CO_SIGNAL_WORKERS 传入（1=单 Processer 确定性交错，2=跨 Processer
 * 广播），在首次提交协程任务前的 EnsureRuntime/call_once 内固定。
 *
 * 确定性手段：挂起成功回调（on_registered）即「事件与信号均已登记」屏障；
 * 屏障统一走 RequireCount —— 超时时打印诊断并 std::_Exit(EXIT_FAILURE)，
 * 绝不带着悬挂在途协程的栈对象退回用例；禁止 sleep 凑时序。
 */
#define BOOST_TEST_DYN_LINK
#define BOOST_TEST_MAIN
#include <boost/test/included/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include <unistd.h>

#include <bbt/core/thread/Lock.hpp>
#include <bbt/coroutine/coroutine.hpp>
#include <bbt/coroutine/detail/Coroutine.hpp>
#include <bbt/coroutine/detail/GlobalConfig.hpp>
#include <bbt/coroutine/detail/Scheduler.hpp>
#include <bbt/coroutine/sync/CoSignal.hpp>
#include <bbt/coroutine/sync/CoWaiter.hpp>

using namespace bbt::coroutine;
using namespace bbt::coroutine::sync;
using bbt::coroutine::detail::Coroutine;

namespace {

constexpr int kBudgetMs = 10000;

/**
 * 与 Test_combined_wait 同款进程寿命模型：runtime 只初始化一次，
 * 在第一个 bbtco 提交前固定 worker 数；重复 Start 会抛 std::logic_error。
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
        bbt::coroutine::detail::Scheduler::GetInstance()->Start();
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

struct PipeFds {
    int rfd{-1};
    int wfd{-1};

    PipeFds()
    {
        int fds[2];
        if (::pipe(fds) == 0) {
            rfd = fds[0];
            wfd = fds[1];
        }
    }

    ~PipeFds()
    {
        if (rfd >= 0)
            ::close(rfd);
        if (wfd >= 0)
            ::close(wfd);
    }
};

/**
 * 共享 fixture：同一真实 FD 场景（pipe 读端 interest + 远 deadline）下
 * 订阅一次信号并挂起。reged 计数即 on_registered 屏障；fin 计数在协程
 * 退出前递增，作为真实完成证据。
 */
struct SignalFdCase {
    CoSignal sig;
    PipeFds pipe;
    std::shared_ptr<CoWaiter> waiter{std::make_shared<CoWaiter>()};
    std::atomic<int> reged{0}, fin{0};
    std::atomic<CombinedWaitStatus> st{};
    std::atomic<bool> has_payload{true};
    std::atomic<int64_t> payload{-1};

    /**
     * 起一轮带信号 + fd interest + 5s deadline 的等待。调用方随后必须先
     * WaitRegistered() 再注入胜者。round_sig 为本轮订阅的信号对象。
     */
    void SpawnArmedRound(CoSignal& round_sig)
    {
        /* 上一轮已 fin 收口才会走到这里：重置计数屏障供本轮使用 */
        reged.store(0);
        fin.store(0);
        st.store(CombinedWaitStatus::Completed);
        has_payload.store(true);
        payload.store(-1);
        bbtco [&]() {
            CoEventValue out;
            CombinedWaitOptions opt{};
            opt.want_readable = true;
            opt.fd = pipe.rfd;
            opt.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
            st.store(waiter->WaitWithSignal(
                round_sig,
                opt,
                [&]() {
                    reged.fetch_add(1);
                    return true;
                },
                &out));
            int64_t v = -1;
            has_payload.store(out.Get(v));
            payload.store(v);
            fin.fetch_add(1);
        };
    }

    void WaitRegistered() { RequireCount(reged, 1, "fd-case round registered"); }

    void WaitFinished() { RequireCount(fin, 1, "fd-case round finished"); }

    /**
     * 跨轮负控制：新一轮先登记到全新信号 sig_fresh、再触发旧信号 sig。
     * 若上一轮在旧信号上的句柄未摘除，这次 Set 经泄漏句柄惊扰新一轮；
     * 断言旧信号触发后仍由 Notify 以 Completed+载荷 11 收口即可检出。
     */
    void CheckNoCrossRound()
    {
        SpawnArmedRound(sig_fresh);
        WaitRegistered();
        sig.Set();
        BOOST_CHECK_EQUAL(waiter->Notify(CoEventValue::From(std::int64_t{11})), 0);
        WaitFinished();
        BOOST_CHECK(st.load() == CombinedWaitStatus::Completed);
        BOOST_CHECK(has_payload.load());
        BOOST_CHECK_EQUAL(payload.load(), 11);
    }

    CoSignal sig_fresh;
};

} // namespace

BOOST_AUTO_TEST_SUITE(CoSignalTest)

/**
 * 1. 多等待者多轮广播：每轮 6 个协程挂同一信号，Set 后全部以 Signaled 收口；
 *    重复 Set 幂等；置位后晚到等待立即完成且 on_registered 不执行、无载荷。
 */
BOOST_AUTO_TEST_CASE(t_broadcast_multi_waiters_multi_rounds)
{
    EnsureRuntime();
    constexpr int kRounds = 3;
    constexpr int kWaiters = 6;

    for (int round = 0; round < kRounds; ++round) {
        CoSignal sig;
        std::atomic<int> reged{0}, signaled{0}, other{0}, fin{0};

        for (int i = 0; i < kWaiters; ++i) {
            bbtco [&, i]() {
                auto waiter = std::make_shared<CoWaiter>();
                auto st = waiter->WaitWithSignal(sig, CombinedWaitOptions{}, [&]() {
                    reged.fetch_add(1);
                    return true;
                });
                if (st == CombinedWaitStatus::Signaled)
                    signaled.fetch_add(1);
                else
                    other.fetch_add(1);
                fin.fetch_add(1);
            };
        }
        /* 回调即「登记完成」屏障：全部入队后再置位，落点确定 */
        RequireCount(reged, kWaiters, "broadcast round registered");

        sig.Set();
        RequireCount(fin, kWaiters, "broadcast round finished");
        BOOST_CHECK_EQUAL(signaled.load(), kWaiters);
        BOOST_CHECK_EQUAL(other.load(), 0);

        /* 幂等：第二轮 Set 不得产生新结果 */
        sig.Set();
        BOOST_CHECK(sig.IsSet());

        /* 晚到等待：已置位入口立即 Signaled，不登记、不跑回调、无载荷 */
        std::atomic<int> late_cb{0}, late_fin{0};
        std::atomic<CombinedWaitStatus> late_st{};
        std::atomic<WaitStatus> late_direct{};
        std::atomic<bool> late_has{true};
        bbtco [&]() {
            auto waiter = std::make_shared<CoWaiter>();
            CoEventValue out;
            late_st.store(waiter->WaitWithSignal(
                sig,
                CombinedWaitOptions{},
                [&]() {
                    late_cb.fetch_add(1);
                    return true;
                },
                &out));
            int64_t v = -1;
            late_has.store(out.Get(v));
            /* 便捷接口：已置位信号的直接等待须立即映射为 Completed */
            late_direct.store(sig.Wait());
            late_fin.fetch_add(1);
        };
        RequireCount(late_fin, 1, "late waiter finished");
        BOOST_CHECK(late_st.load() == CombinedWaitStatus::Signaled);
        BOOST_CHECK_EQUAL(late_cb.load(), 0);
        BOOST_CHECK(!late_has.load());
        BOOST_CHECK(late_direct.load() == WaitStatus::Completed);
    }
}

/**
 * 2. 同一真实 FD 场景 · 信号胜出臂：fd interest + 远 deadline 下由广播
 *    Set 收口为 Signaled、无载荷。随后验证同一 waiter 在全新信号上可复用
 *    （信号臂没有跨轮负控制：一次性信号已永久置位，晚到走即返快路径，
 *    「先登记再触发旧信号」不可构造）。
 */
BOOST_AUTO_TEST_CASE(t_signal_arm_wins_over_fd_interest)
{
    EnsureRuntime();
    SignalFdCase c;
    BOOST_REQUIRE(c.pipe.rfd >= 0);

    /* 登记屏障后广播置位：fd 未就绪、deadline 尚远，Signaled 唯一合法结果 */
    c.SpawnArmedRound(c.sig);
    c.WaitRegistered();
    c.sig.Set();
    c.WaitFinished();
    BOOST_CHECK(c.st.load() == CombinedWaitStatus::Signaled);
    BOOST_CHECK(!c.has_payload.load());

    /* 复用正确性：同一 waiter 在新信号上重新登记，Notify 首胜载荷无损。
       分辨率路径的句柄摘除缺陷（重复摘除/未摘除）在复用时暴露。 */
    CoSignal sig2;
    std::atomic<int> reged2{0}, fin2{0};
    std::atomic<CombinedWaitStatus> st2{};
    std::atomic<int64_t> payload2{-1};
    bbtco [&]() {
        CoEventValue out;
        CombinedWaitOptions opt{};
        opt.want_readable = true;
        opt.fd = c.pipe.rfd;
        st2.store(c.waiter->WaitWithSignal(
            sig2,
            opt,
            [&]() {
                reged2.fetch_add(1);
                return true;
            },
            &out));
        int64_t v = -1;
        out.Get(v);
        payload2.store(v);
        fin2.fetch_add(1);
    };
    RequireCount(reged2, 1, "signal-arm reuse round registered");
    BOOST_CHECK_EQUAL(c.waiter->Notify(CoEventValue::From(std::int64_t{11})), 0);
    RequireCount(fin2, 1, "signal-arm reuse round finished");
    BOOST_CHECK(st2.load() == CombinedWaitStatus::Completed);
    BOOST_CHECK_EQUAL(payload2.load(), 11);
}

/**
 * 3. 同一真实 FD 场景 · fd 就绪胜出臂：登记屏障后写 pipe，FdReadable 收口、
 *    无载荷；跨轮负控制验证摘除。
 */
BOOST_AUTO_TEST_CASE(t_fd_arm_wins_over_signal)
{
    EnsureRuntime();
    SignalFdCase c;
    BOOST_REQUIRE(c.pipe.rfd >= 0);

    c.SpawnArmedRound(c.sig);
    c.WaitRegistered();
    /* write 结果先存下：此处 REQUIRE 退栈会留下仍引用本用例栈对象的在途
       协程；写失败时等待由 5s deadline 收口，WaitFinished 后再断言。 */
    char ch = 'x';
    ssize_t written = ::write(c.pipe.wfd, &ch, 1);
    c.WaitFinished();
    BOOST_REQUIRE_EQUAL(written, 1);
    BOOST_CHECK(c.st.load() == CombinedWaitStatus::FdReadable);
    BOOST_CHECK(!c.has_payload.load());
    BOOST_CHECK(!c.sig.IsSet());

    /* 排空 pipe：残留字节会让下一轮 fd 立即就绪，负控制失去意义 */
    char drain[16];
    ssize_t drained = ::read(c.pipe.rfd, drain, sizeof(drain));
    BOOST_REQUIRE(drained >= 1);

    c.CheckNoCrossRound();
}

/**
 * 4. deadline 首胜：fd 不就绪、信号不置位，真实定时器到点收口 TimedOut；
 *    跨轮负控制验证摘除。
 */
BOOST_AUTO_TEST_CASE(t_deadline_wins_broadcast_removed)
{
    EnsureRuntime();
    CoSignal sig;
    PipeFds pipe;
    BOOST_REQUIRE(pipe.rfd >= 0);
    auto waiter = std::make_shared<CoWaiter>();

    std::atomic<int> reged{0}, fin1{0};
    std::atomic<CombinedWaitStatus> st1{};
    std::atomic<bool> has1{true};

    bbtco [&]() {
        CoEventValue out;
        CombinedWaitOptions opt{};
        opt.want_readable = true;
        opt.fd = pipe.rfd;
        opt.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
        st1.store(waiter->WaitWithSignal(
            sig,
            opt,
            [&]() {
                reged.fetch_add(1);
                return true;
            },
            &out));
        int64_t v = -1;
        has1.store(out.Get(v));
        fin1.fetch_add(1);
    };
    RequireCount(reged, 1, "deadline round registered");
    RequireCount(fin1, 1, "deadline round finished");
    BOOST_CHECK(st1.load() == CombinedWaitStatus::TimedOut);
    BOOST_CHECK(!has1.load());
    BOOST_CHECK(!sig.IsSet());

    /* 跨轮负控制：新一轮先登记到全新信号，再触发旧信号，Notify 首胜须不受惊扰；
       若上一轮在旧信号上的句柄未摘除，这次 Set 经泄漏句柄惊扰新一轮。 */
    CoSignal sig2_fresh;
    std::atomic<int> reged2{0}, fin2{0};
    std::atomic<CombinedWaitStatus> st2{};
    std::atomic<int64_t> payload2{-1};
    bbtco [&]() {
        CoEventValue out;
        st2.store(waiter->WaitWithSignal(
            sig2_fresh,
            CombinedWaitOptions{},
            [&]() {
                reged2.fetch_add(1);
                return true;
            },
            &out));
        int64_t v = -1;
        out.Get(v);
        payload2.store(v);
        fin2.fetch_add(1);
    };
    RequireCount(reged2, 1, "deadline negative round registered");
    sig.Set();
    BOOST_CHECK_EQUAL(waiter->Notify(CoEventValue::From(std::int64_t{5})), 0);
    RequireCount(fin2, 1, "deadline negative round finished");
    BOOST_CHECK(st2.load() == CombinedWaitStatus::Completed);
    BOOST_CHECK_EQUAL(payload2.load(), 5);
}

/**
 * 5. Notify 首胜保留载荷；下一轮先登记、再触发旧信号，广播不得跨轮惊扰。
 *    on_registered 内同步 Notify 走 PENDING 早到路径，落点确定。
 */
BOOST_AUTO_TEST_CASE(t_notify_wins_payload_kept_no_cross_round)
{
    EnsureRuntime();
    CoSignal sig;
    auto waiter = std::make_shared<CoWaiter>();

    std::atomic<CombinedWaitStatus> st1{};
    std::atomic<int64_t> payload{-1};
    std::atomic<bool> has{false};
    std::atomic<int> cb_cnt{0}, fin1{0};

    bbtco [&]() {
        CoEventValue out;
        st1.store(waiter->WaitWithSignal(
            sig,
            CombinedWaitOptions{},
            [&]() {
                cb_cnt.fetch_add(1);
                return waiter->Notify(CoEventValue::From(std::int64_t{7})) == 0;
            },
            &out));
        int64_t v = -1;
        has.store(out.Get(v));
        payload.store(v);
        fin1.fetch_add(1);
    };
    /* 第一轮协程不依赖外部触发：回调内 Notify 自收口 */
    RequireCount(fin1, 1, "notify-win round finished");
    BOOST_CHECK(st1.load() == CombinedWaitStatus::Completed);
    BOOST_CHECK(has.load());
    BOOST_CHECK_EQUAL(payload.load(), 7);
    BOOST_CHECK_EQUAL(cb_cnt.load(), 1);

    /* 下一轮先登记（回调即屏障）、再触发旧信号：若第一轮的信号注册未摘除，
     * 这次 Set 会经旧句柄惊扰第二轮，使其以 Signaled 收口而非 Completed。 */
    CoSignal sig2_fresh;
    std::atomic<CombinedWaitStatus> st2{};
    std::atomic<int64_t> payload2{-1};
    std::atomic<bool> has2{false};
    std::atomic<int> cb2{0}, fin2{0};

    bbtco [&]() {
        CoEventValue out;
        st2.store(waiter->WaitWithSignal(
            sig2_fresh,
            CombinedWaitOptions{},
            [&]() {
                cb2.fetch_add(1);
                return true;
            },
            &out));
        int64_t v = -1;
        has2.store(out.Get(v));
        payload2.store(v);
        fin2.fetch_add(1);
    };
    RequireCount(cb2, 1, "notify negative round registered");
    sig.Set();
    BOOST_CHECK_EQUAL(waiter->Notify(CoEventValue::From(std::int64_t{11})), 0);
    RequireCount(fin2, 1, "notify negative round finished");
    BOOST_CHECK(st2.load() == CombinedWaitStatus::Completed);
    BOOST_CHECK(has2.load());
    BOOST_CHECK_EQUAL(payload2.load(), 11);
}

/**
 * 6. 入口优先级：协程级取消与已过期 deadline 优先于已置位信号。
 */
BOOST_AUTO_TEST_CASE(t_cancel_and_expired_entry_preempt_set)
{
    EnsureRuntime();

    /* (a) 协程取消入口优先：挂起中取消收口后，该协程新一轮带已置位信号的
       等待入口预检须直接 Cancelled 而非 Signaled。 */
    {
        CoSignal sig;
        auto waiter = std::make_shared<CoWaiter>();
        std::atomic<Coroutine*> co_p{nullptr};
        std::atomic<CombinedWaitStatus> st_first{};
        std::atomic<CombinedWaitStatus> st_second{};
        std::atomic<int> reged{0}, fin{0};

        bbtco [&]() {
            co_p.store(g_bbt_tls_coroutine_co);
            st_first.store(waiter->WaitWithSignal(sig, CombinedWaitOptions{}, [&]() {
                reged.fetch_add(1);
                return true;
            }));
            /* 本协程已被取消：新一轮带已置位信号的等待入口预检直接 Cancelled */
            sig.Set();
            auto waiter2 = std::make_shared<CoWaiter>();
            st_second.store(waiter2->WaitWithSignal(sig, CombinedWaitOptions{}));
            fin.fetch_add(1);
        };
        RequireCount(reged, 1, "cancel-preempt round registered");
        BOOST_REQUIRE(co_p.load() != nullptr);
        co_p.load()->RequestCancel();
        RequireCount(fin, 1, "cancel-preempt round finished");
        BOOST_CHECK(st_first.load() == CombinedWaitStatus::Cancelled);
        BOOST_CHECK(st_second.load() == CombinedWaitStatus::Cancelled);
    }

    /* (b) 已过期 deadline：入口直接 TimedOut，不登记、不跑回调，即使信号已置位 */
    {
        CoSignal sig;
        sig.Set();
        std::atomic<CombinedWaitStatus> st{};
        std::atomic<int> cb_cnt{0}, fin{0};

        bbtco [&]() {
            auto waiter = std::make_shared<CoWaiter>();
            CombinedWaitOptions opt{};
            opt.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
            st.store(waiter->WaitWithSignal(sig, opt, [&]() {
                cb_cnt.fetch_add(1);
                return true;
            }));
            fin.fetch_add(1);
        };
        RequireCount(fin, 1, "expired-entry finished");
        BOOST_CHECK(st.load() == CombinedWaitStatus::TimedOut);
        BOOST_CHECK_EQUAL(cb_cnt.load(), 0);
    }
}

/**
 * 7. 超时摘除：带信号等待超时后，同一 CoWaiter 可复用且 Notify 正常首胜，
 *    信号对象保持未置位（摘除无残留影响）。
 */
BOOST_AUTO_TEST_CASE(t_timeout_removal_reusable)
{
    EnsureRuntime();
    CoSignal sig;
    auto waiter = std::make_shared<CoWaiter>();

    std::atomic<CombinedWaitStatus> st1{};
    std::atomic<int> reged{0}, fin1{0};

    bbtco [&]() {
        CombinedWaitOptions opt{};
        opt.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
        st1.store(waiter->WaitWithSignal(sig, opt, [&]() {
            reged.fetch_add(1);
            return true;
        }));
        fin1.fetch_add(1);
    };
    RequireCount(reged, 1, "timeout round registered");
    RequireCount(fin1, 1, "timeout round finished");
    BOOST_CHECK(st1.load() == CombinedWaitStatus::TimedOut);
    BOOST_CHECK(!sig.IsSet());

    /* 摘除干净：同一 waiter 下一轮不带信号的普通组合等待正常完成 */
    std::atomic<CombinedWaitStatus> st2{};
    std::atomic<int64_t> payload{-1};
    std::atomic<int> fin2{0};
    bbtco [&]() {
        CoEventValue out;
        st2.store(waiter->Wait(
            CombinedWaitOptions{}, [&]() { return waiter->Notify(CoEventValue::From(std::int64_t{5})) == 0; }, &out));
        int64_t v = -1;
        out.Get(v);
        payload.store(v);
        fin2.fetch_add(1);
    };
    RequireCount(fin2, 1, "timeout reuse round finished");
    BOOST_CHECK(st2.load() == CombinedWaitStatus::Completed);
    BOOST_CHECK_EQUAL(payload.load(), 5);
}

/**
 * 8. 取消摘除：挂起中协程级取消后，同一 CoWaiter 下一轮带信号等待正常完成。
 */
BOOST_AUTO_TEST_CASE(t_cancel_removal_reusable)
{
    EnsureRuntime();
    CoSignal sig;
    auto waiter = std::make_shared<CoWaiter>();

    std::atomic<Coroutine*> co_p{nullptr};
    std::atomic<CombinedWaitStatus> st1{};
    std::atomic<int> reged{0}, fin1{0};

    bbtco [&]() {
        co_p.store(g_bbt_tls_coroutine_co);
        st1.store(waiter->WaitWithSignal(sig, CombinedWaitOptions{}, [&]() {
            reged.fetch_add(1);
            return true;
        }));
        fin1.fetch_add(1);
    };
    RequireCount(reged, 1, "cancel round registered");
    BOOST_REQUIRE(co_p.load() != nullptr);
    co_p.load()->RequestCancel();
    RequireCount(fin1, 1, "cancel round finished");
    BOOST_CHECK(st1.load() == CombinedWaitStatus::Cancelled);

    /* 摘除干净：下一轮带信号等待由 Notify 首胜 */
    std::atomic<CombinedWaitStatus> st2{};
    std::atomic<int64_t> payload{-1};
    std::atomic<int> fin2{0};
    bbtco [&]() {
        CoEventValue out;
        st2.store(waiter->WaitWithSignal(
            sig,
            CombinedWaitOptions{},
            [&]() { return waiter->Notify(CoEventValue::From(std::int64_t{9})) == 0; },
            &out));
        int64_t v = -1;
        out.Get(v);
        payload.store(v);
        fin2.fetch_add(1);
    };
    RequireCount(fin2, 1, "cancel reuse round finished");
    BOOST_CHECK(st2.load() == CombinedWaitStatus::Completed);
    BOOST_CHECK_EQUAL(payload.load(), 9);
}

/**
 * 9. 等待位占用优先：唯一等待位被占用时，即使信号已置位也报
 *    AlreadyWaiting，不借信号完成。
 */
BOOST_AUTO_TEST_CASE(t_already_waiting_preempts_signal)
{
    EnsureRuntime();
    CoSignal sig;
    sig.Set();
    auto waiter = std::make_shared<CoWaiter>();

    /* 占位协程：无期限普通组合等待挂起，占用唯一等待位 */
    std::atomic<int> occupy_reged{0}, occupy_fin{0};
    std::atomic<CombinedWaitStatus> occupy_st{};
    bbtco [&]() {
        occupy_st.store(waiter->Wait(CombinedWaitOptions{}, [&]() {
            occupy_reged.fetch_add(1);
            return true;
        }));
        occupy_fin.fetch_add(1);
    };
    RequireCount(occupy_reged, 1, "occupy round registered");

    std::atomic<CombinedWaitStatus> st{};
    std::atomic<int> cb_cnt{0}, fin{0};
    bbtco [&]() {
        st.store(waiter->WaitWithSignal(sig, CombinedWaitOptions{}, [&]() {
            cb_cnt.fetch_add(1);
            return true;
        }));
        fin.fetch_add(1);
    };
    RequireCount(fin, 1, "challenger finished");
    BOOST_CHECK(st.load() == CombinedWaitStatus::AlreadyWaiting);
    BOOST_CHECK_EQUAL(cb_cnt.load(), 0);

    /* 释放占位协程，进程退出前收口 */
    waiter->Notify();
    RequireCount(occupy_fin, 1, "occupy round finished");
    BOOST_CHECK(occupy_st.load() == CombinedWaitStatus::Completed);
}

BOOST_AUTO_TEST_SUITE_END()
