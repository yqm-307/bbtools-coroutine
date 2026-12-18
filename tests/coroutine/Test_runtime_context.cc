#include <bbt/coroutine/object/CoRuntimeOnly.hpp>

#define BOOST_TEST_DYN_LINK
#define BOOST_TEST_MAIN
#include <boost/test/included/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>

#include <bbt/coroutine/coroutine.hpp>
#include <bbt/coroutine/detail/LocalThread.hpp>
#include <bbt/coroutine/detail/Processer.hpp>
#include <bbt/coroutine/detail/StackPool.hpp>

using namespace bbt::coroutine;

namespace {

struct OnlyApi : CoRuntimeOnly {
    void Enter()
    {
        RequireCoroutineContext();
        ++calls;
    }

    int calls{0};
};

static_assert(std::is_empty_v<CoRuntimeOnly>);
static_assert(!std::is_polymorphic_v<CoRuntimeOnly>);
static_assert(std::is_trivially_copyable_v<CoRuntimeOnly>);
static_assert(std::is_copy_constructible_v<CoRuntimeOnly>);
static_assert(std::is_move_constructible_v<CoRuntimeOnly>);
static_assert(std::is_copy_assignable_v<CoRuntimeOnly>);
static_assert(std::is_move_assignable_v<CoRuntimeOnly>);

bool RejectsNativeCall()
{
    try {
        RequireCoroutineContext();
    } catch (const std::logic_error&) {
        return true;
    }
    return false;
}

/**
 * 应用约定的普通函数，不是宏，不接管 main，也不启动 runtime。
 */
bool bbtco_main()
{
    RequireCoroutineContext();
    return IsInCoroutineContext();
}

constexpr auto kTimeout = std::chrono::seconds(3);
constexpr auto kStackSize = 128 * 1024;

void StartRuntime()
{
    static std::once_flag once;
    std::call_once(once, [] {
        g_bbt_coroutine_config->m_cfg_static_thread_num = 2;
        g_scheduler->Start();
    });
}

bool WaitForBorrowed(std::size_t expected)
{
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (g_bbt_stackpoll->Observe().borrowed != expected) {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::yield();
    }
    return true;
}

struct Destruction {
    bool in_coroutine;
    detail::CoroutineId id;
    std::thread::id thread;
    std::size_t borrowed;
};

Destruction ObserveDestruction()
{
    return {
        IsInCoroutineContext(), GetLocalCoroutineId(), std::this_thread::get_id(), g_bbt_stackpoll->Observe().borrowed};
}

struct LocalProbe : CoRuntimeOnly {
    std::promise<Destruction>& done;

    ~LocalProbe() { done.set_value(ObserveDestruction()); }
};

struct CaptureProbe {
    std::promise<Destruction> done;

    ~CaptureProbe() { done.set_value(ObserveDestruction()); }
};

enum class Exit { Return, Throw, Cancel };

struct SubmitHandshake {
    std::atomic_bool released{false};
    std::atomic_bool timed_out{false};

    void Release() { released.store(true, std::memory_order_release); }

    void Wait()
    {
        const auto deadline = std::chrono::steady_clock::now() + kTimeout;
        while (!released.load(std::memory_order_acquire)) {
            if (std::chrono::steady_clock::now() >= deadline) {
                timed_out.store(true, std::memory_order_release);
                return;
            }
            std::this_thread::yield();
        }
    }
};

struct TaskRun {
    std::promise<Destruction> entered;
    std::promise<Destruction> local_destroyed;
    SubmitHandshake handshake;
    std::atomic_bool cancel_observed{false};
};

void CheckTaskDestruction(Exit exit)
{
    BOOST_REQUIRE(WaitForBorrowed(0));
    const auto baseline = g_bbt_stackpoll->Observe().borrowed;
    auto run = std::make_shared<TaskRun>();
    auto capture = std::make_shared<CaptureProbe>();
    auto capture_done = capture->done.get_future();
    auto entered = run->entered.get_future();
    auto local_done = run->local_destroyed.get_future();

    g_scheduler->RegistCoroutineTask(kStackSize, [run, exit, capture = std::move(capture)] {
        LocalProbe local{{}, run->local_destroyed};
        run->entered.set_value(ObserveDestruction());
        run->handshake.Wait();
        if (exit == Exit::Throw)
            throw std::runtime_error("task destruction probe");
        if (exit == Exit::Cancel) {
            auto* co = detail::Processer::TryGetLocalProcesser()->GetCurrentCoroutine();
            co->RequestCancel();
            run->cancel_observed.store(co->IsCancelRequested());
        }
    });

    /**
     * 提交表达式已结束，调用侧临时回调及其副本均已析构；此后才允许任务退出，
     * 使最后一个 CaptureProbe 所有者留在 worker 管理的任务闭包中。等待超时会使测试失败。
     */
    run->handshake.Release();

    BOOST_REQUIRE(entered.wait_for(kTimeout) == std::future_status::ready);
    BOOST_REQUIRE(capture_done.wait_for(kTimeout) == std::future_status::ready);
    BOOST_REQUIRE(local_done.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
    const auto task = entered.get();
    const auto local = local_done.get();
    const auto closure = capture_done.get();
    BOOST_CHECK(!run->handshake.timed_out.load(std::memory_order_acquire));
    BOOST_CHECK_NE(task.id, 0u);
    BOOST_CHECK(local.in_coroutine);
    BOOST_CHECK_EQUAL(local.id, task.id);
    BOOST_CHECK(!closure.in_coroutine);
    BOOST_CHECK(closure.thread == task.thread);
    BOOST_CHECK(closure.thread != std::this_thread::get_id());

    /* 本次只提交一个任务，析构时仍借出的唯一栈必须属于它。 */
    BOOST_CHECK_EQUAL(closure.borrowed, baseline + 1);
    if (exit == Exit::Cancel)
        BOOST_CHECK(run->cancel_observed.load());
    BOOST_CHECK(WaitForBorrowed(baseline));
}

struct RejectedSubmission {
    Destruction submitter;
    Destruction closure;
    std::size_t borrowed_after;
    bool rejected;
    bool body_ran;
};

RejectedSubmission RejectSubmission(bool fire)
{
    const auto submitter = ObserveDestruction();
    auto body_ran = std::make_shared<std::atomic_bool>(false);
    auto capture = std::make_shared<CaptureProbe>();
    auto destroyed = capture->done.get_future();
    auto body = [body_ran, capture = std::move(capture)] {
        body_ran->store(true);
    };
    bool rejected = false;
    if (fire) {
        detail::Scheduler::_TestFailNextSubmit();
        try {
            bbt_co_fire bbt_co_bind(std::move(body));
        } catch (const std::runtime_error& error) {
            rejected = std::string_view(error.what()) == "bbt_co_fire submission failed";
        }
    } else {
        try {
            g_scheduler->RegistCoroutineTaskOn(
                std::numeric_limits<detail::ProcesserId>::max(), kStackSize, std::move(body));
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
    }
    if (destroyed.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        throw std::logic_error("rejected closure was not destroyed synchronously");
    return {submitter, destroyed.get(), g_bbt_stackpoll->Observe().borrowed, rejected, body_ran->load()};
}

void CheckRejectedSubmission(const RejectedSubmission& result, bool in_coroutine)
{
    BOOST_CHECK(result.rejected);
    BOOST_CHECK(!result.body_ran);
    BOOST_CHECK_EQUAL(result.submitter.in_coroutine, in_coroutine);
    BOOST_CHECK_EQUAL(result.closure.in_coroutine, in_coroutine);
    BOOST_CHECK_EQUAL(result.closure.id, result.submitter.id);
    BOOST_CHECK(result.closure.thread == result.submitter.thread);
    BOOST_CHECK_EQUAL(result.borrowed_after, result.submitter.borrowed);
}

} /* namespace */

BOOST_AUTO_TEST_SUITE(context_no_create)

BOOST_AUTO_TEST_CASE(native_gate_does_not_create_tls_processer_or_runtime)
{
    const auto before = detail::Processer::Create()->GetId();
    bool unchanged = false;
    std::thread thread([&]() {
        const bool cold = detail::LocalThread::TryGetTLSInst() == nullptr;
        bool rejected = true;
        for (int i = 0; i < 8; ++i) {
            rejected = rejected && !IsInCoroutineContext() && !CoRuntimeOnly::IsInCoroutineContext();
            rejected = rejected && RejectsNativeCall();
        }
        OnlyApi object;
        OnlyApi copied = object;
        OnlyApi moved = std::move(copied);
        try {
            moved.Enter();
            rejected = false;
        } catch (const std::logic_error&) {
        }
        unchanged = cold && rejected && moved.calls == 0 && detail::LocalThread::TryGetTLSInst() == nullptr;
    });
    thread.join();
    const auto after = detail::Processer::Create()->GetId();
    BOOST_CHECK(unchanged);
    BOOST_CHECK_EQUAL(after - before, 1u);
    BOOST_CHECK(!g_scheduler->IsInitialized());
}

BOOST_AUTO_TEST_CASE(released_tls_owner_clears_the_read_only_observer)
{
    bool cleared = false;
    std::thread thread([&]() {
        auto& local = detail::LocalThread::GetTLSInst();
        const bool visible = detail::LocalThread::TryGetTLSInst() == local.get();
        local.reset();
        cleared = visible && detail::LocalThread::TryGetTLSInst() == nullptr && !IsInCoroutineContext()
                  && RejectsNativeCall();
        auto& recreated = detail::LocalThread::GetTLSInst();
        cleared = cleared && detail::LocalThread::TryGetTLSInst() == recreated.get();
    });
    thread.join();
    BOOST_CHECK(cleared);
    BOOST_CHECK(!g_scheduler->IsInitialized());
}

BOOST_AUTO_TEST_CASE(enabled_idle_thread_is_not_a_coroutine)
{
    bool rejected = false;
    std::thread thread([&]() {
        auto& local = detail::LocalThread::GetTLSInst();
        local->SetEnableUseCo(true);
        const bool no_processer = detail::Processer::TryGetLocalProcesser() == nullptr;
        rejected = no_processer && !IsInCoroutineContext() && RejectsNativeCall()
                   && detail::Processer::TryGetLocalProcesser() == nullptr;
        local->SetEnableUseCo(false);
    });
    thread.join();
    BOOST_CHECK(rejected);
    BOOST_CHECK(!g_scheduler->IsInitialized());
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(context_runtime)

BOOST_AUTO_TEST_CASE(real_coroutine_gate_survives_yield_and_respects_local_enable)
{
    StartRuntime();
    BOOST_CHECK(!IsInCoroutineContext());
    BOOST_CHECK_THROW(CoRuntimeOnly::RequireCoroutineContext(), std::logic_error);

    auto done = std::make_shared<std::promise<bool>>();
    auto future = done->get_future();
    g_scheduler->RegistCoroutineTask(128 * 1024, [done]() {
        try {
            OnlyApi object;
            object.Enter();
            const auto id = GetLocalCoroutineId();
            bool valid = id != 0 && IsInCoroutineContext() && CoRuntimeOnly::IsInCoroutineContext();
            CoRuntimeOnly::RequireCoroutineContext();
            detail::LocalThread::GetTLSInst()->SetEnableUseCo(false);
            const bool disabled = !IsInCoroutineContext() && RejectsNativeCall();
            detail::LocalThread::GetTLSInst()->SetEnableUseCo(true);
            bbtco_yield;
            object.Enter();
            valid = valid && disabled && GetLocalCoroutineId() == id && CoRuntimeOnly::IsInCoroutineContext()
                    && object.calls == 2;
            done->set_value(valid);
        } catch (...) {
            detail::LocalThread::GetTLSInst()->SetEnableUseCo(true);
            done->set_exception(std::current_exception());
        }
    });
    BOOST_REQUIRE(future.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    BOOST_CHECK(future.get());

    auto main_done = std::make_shared<std::promise<bool>>();
    auto main_future = main_done->get_future();
    bbtco [main_done]() {
        try {
            main_done->set_value(bbtco_main());
        } catch (...) {
            main_done->set_exception(std::current_exception());
        }
    };
    BOOST_REQUIRE(main_future.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    BOOST_CHECK(main_future.get());
    BOOST_CHECK(!IsInCoroutineContext());
}

BOOST_AUTO_TEST_CASE(task_destruction_on_return_throw_and_cancel)
{
    StartRuntime();
    for (auto exit : {Exit::Return, Exit::Throw, Exit::Cancel}) {
        BOOST_TEST_CONTEXT("exit=" << static_cast<int>(exit))
        {
            CheckTaskDestruction(exit);
        }
    }
}

BOOST_AUTO_TEST_CASE(rejected_closure_destruction_stays_in_submitter_domain)
{
    StartRuntime();
    BOOST_REQUIRE(WaitForBorrowed(0));
    for (bool fire : {false, true}) {
        BOOST_TEST_CONTEXT("fire=" << fire)
        {
            CheckRejectedSubmission(RejectSubmission(fire), false);
            auto done = std::make_shared<std::promise<RejectedSubmission>>();
            auto future = done->get_future();
            g_scheduler->RegistCoroutineTask(kStackSize, [done, fire] {
                try {
                    done->set_value(RejectSubmission(fire));
                } catch (...) {
                    done->set_exception(std::current_exception());
                }
            });
            BOOST_REQUIRE(future.wait_for(kTimeout) == std::future_status::ready);
            CheckRejectedSubmission(future.get(), true);
            BOOST_REQUIRE(WaitForBorrowed(0));
        }
    }
}

BOOST_AUTO_TEST_SUITE_END()
