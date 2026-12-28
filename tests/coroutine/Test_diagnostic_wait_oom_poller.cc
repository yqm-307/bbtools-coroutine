// Keep a real strict diagnostic-map OOM witness on a poller-backed wait. Pure
// custom events intentionally no longer make that allocation.
#define BOOST_TEST_DYN_LINK
#define BOOST_TEST_MAIN
#include <boost/test/included/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <new>
#include <thread>
#include <unwind.h>

#include <bbt/coroutine/coroutine.hpp>
#include <bbt/coroutine/detail/CoPollEvent.hpp>
#include <bbt/coroutine/detail/Coroutine.hpp>
#include <bbt/coroutine/detail/GlobalConfig.hpp>
#include <bbt/coroutine/detail/Scheduler.hpp>
#include <bbt/coroutine/stats/RuntimeStats.hpp>
#include <bbt/coroutine/sync/CoWaiter.hpp>

using namespace bbt::co;
using namespace bbt::co::detail;
using namespace std::chrono_literals;

namespace {
using Hit = void (*)(void*);

struct Injection {
    Hit action{nullptr};
    void* data{nullptr};
    unsigned hits{0};
    std::size_t size{0};
};

thread_local Injection* injection = nullptr;

_Unwind_Reason_Code FindDiagnosticMap(_Unwind_Context* frame, void* found)
{
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(_Unwind_GetIP(frame)), &info) && info.dli_sname
        && std::strstr(info.dli_sname, "DebugMgr14TryRegistEvent")) {
        *static_cast<bool*>(found) = true;
        return _URC_END_OF_STACK;
    }
    return _URC_NO_REASON;
}

class Arm final {
public:
    explicit Arm(Injection& target) { injection = &target; }

    ~Arm() { injection = nullptr; }

    Arm(const Arm&) = delete;
    Arm& operator=(const Arm&) = delete;
};
} // namespace

void* operator new(std::size_t n)
{
    if (auto* armed = injection) {
        // Unwind/symbol lookup and the hit action cannot recursively inject.
        injection = nullptr;
        bool found = false;
        _Unwind_Backtrace(FindDiagnosticMap, &found);
        if (found) {
            ++armed->hits;
            armed->size = n;
            if (armed->action)
                armed->action(armed->data);
            throw std::bad_alloc();
        }
        injection = armed;
    }
    if (void* mem = std::malloc(n ? n : 1))
        return mem;
    throw std::bad_alloc();
}

void* operator new[](std::size_t n)
{
    return ::operator new(n);
}

void operator delete(void* mem) noexcept
{
    std::free(mem);
}

void operator delete[](void* mem) noexcept
{
    std::free(mem);
}

void operator delete(void* mem, std::size_t) noexcept
{
    std::free(mem);
}

void operator delete[](void* mem, std::size_t) noexcept
{
    std::free(mem);
}

namespace {
void Runtime()
{
    static const bool started = [] {
        g_bbt_coroutine_config->m_cfg_static_thread_num = 1;
        g_scheduler->Start();
        return true;
    }();
    BOOST_REQUIRE(started);
}

bool Until(const std::chrono::steady_clock::time_point limit, bool (*predicate)(void*), void* data)
{
    while (!predicate(data)) {
        if (std::chrono::steady_clock::now() >= limit)
            return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

struct Run {
    sync::CoWaiter::SPtr waiter;
    Coroutine* co{nullptr};
    Injection fault;
    WaitStatus status{WaitStatus::RuntimeUnavailable};
    unsigned callbacks{0};
    unsigned completions{0};
    int winner{-99};
    int duplicate{-99};
    int payload{-99};
    bool has_payload{false};
    std::atomic_bool done{false};
};

void NotifyWinner(void* data)
{
    auto& run = *static_cast<Run*>(data);
    run.winner = run.waiter->Notify(CoEventValue::From(42));
    run.duplicate = run.waiter->Notify(CoEventValue::From(999));
}

void CancelWinner(void* data)
{
    auto& run = *static_cast<Run*>(data);
    run.co->RequestCancel();
    run.duplicate = run.waiter->Notify(CoEventValue::From(999));
}

struct Drain {
    std::uint64_t completed_floor;
    std::uint64_t events;
    std::uint64_t waiters;
};

bool Drained(void* data)
{
    const auto& target = *static_cast<Drain*>(data);
    const auto sched = GetSchedulerStats();
    const auto wait = GetWaitStats();
    const auto stacks = GetStackPoolStats();
    return sched.completed_total >= target.completed_floor && wait.poll_event.active_events == target.events
           && wait.waiter.active_waiters == target.waiters && stacks.borrowed == 0 && stacks.pending == 0;
}
} // namespace

BOOST_AUTO_TEST_CASE(armed_poller_registration_retries_then_unregisters)
{
    Runtime();
    const auto events_before = GetWaitStats().poll_event.active_events;
    const auto errors_before = g_bbt_coroutine_config->m_unhandled_exception_count.load();
    auto event = CoPollEvent::Create(BBT_COROUTINE_INVALID_COROUTINE_ID, [](auto, int, int) {});
    BOOST_REQUIRE_EQUAL(event->InitCustomEvent(POLL_EVENT_CUSTOM_COND, nullptr), 0);
    BOOST_REQUIRE_EQUAL(event->InitFdEvent(-1, bbt::pollevent::EventOpt::TIMEOUT, 3000), 0);
    BOOST_REQUIRE(event->HasPollerSource());
    Injection fault;
    int result;
    {
        Arm arm(fault);
        result = event->Regist();
    }
    BOOST_REQUIRE_EQUAL(result, 0);
    BOOST_CHECK_EQUAL(fault.hits, 1);
    BOOST_CHECK_GT(fault.size, 0);
    BOOST_CHECK_EQUAL(g_bbt_coroutine_config->m_unhandled_exception_count.load(), errors_before + 1);
    BOOST_CHECK(event->IsListening());
    BOOST_CHECK_EQUAL(GetWaitStats().poll_event.active_events, events_before + 1);
    BOOST_CHECK_EQUAL(event->UnRegist(), 0);
    BOOST_CHECK_EQUAL(event->GetStatus(), CoPollEventStatus::POLLEVENT_CANNEL);
    BOOST_CHECK(event->IsFinal());
    std::weak_ptr<CoPollEvent> released = event;
    event.reset();
    BOOST_CHECK(released.expired());
    BOOST_CHECK_EQUAL(GetWaitStats().poll_event.active_events, events_before);
}

BOOST_AUTO_TEST_CASE(timed_wait_first_winner_survives_real_map_oom)
{
    Runtime();
    const auto waiter = sync::CoWaiter::Create();
    for (const auto action : {static_cast<Hit>(nullptr), &NotifyWinner, &CancelWinner, static_cast<Hit>(nullptr)}) {
        const auto sched = GetSchedulerStats();
        const auto wait = GetWaitStats();
        Drain target{sched.completed_total + 1, wait.poll_event.active_events, wait.waiter.active_waiters};
        const auto errors_before = g_bbt_coroutine_config->m_unhandled_exception_count.load();
        auto run = std::make_shared<Run>();
        run->waiter = waiter;
        run->fault.action = action;
        run->fault.data = run.get();
        bbtco [run, action]() {
            run->co = g_bbt_tls_coroutine_co;
            WaitOptions options;
            options.deadline = std::chrono::steady_clock::now() + 1500ms;
            CoEventValue value;
            CoroutineOnYieldCallback registered = [run, action] {
                ++run->callbacks;
                if (!action)
                    NotifyWinner(run.get());
                return true;
            };
            if (action) {
                Arm arm(run->fault);
                run->status = run->waiter->WaitWithCallback(options, registered, &value);
            } else {
                run->status = run->waiter->WaitWithCallback(options, registered, &value);
            }
            run->has_payload = value.Get(run->payload);
            ++run->completions;
            run->done.store(true, std::memory_order_release);
        };
        const auto limit = std::chrono::steady_clock::now() + 2500ms;
        BOOST_REQUIRE(Until(
            limit, [](void* p) { return static_cast<Run*>(p)->done.load(std::memory_order_acquire); }, run.get()));
        const auto drain_limit = std::chrono::steady_clock::now() + 1s;
        BOOST_REQUIRE(Until(drain_limit, Drained, &target));
        BOOST_REQUIRE_EQUAL(run->fault.hits, action ? 1U : 0U);
        if (action != nullptr) {
            BOOST_CHECK_GT(run->fault.size, 0);
        }
        BOOST_CHECK_EQUAL(GetWaitStats().poll_event.active_events, target.events);
        BOOST_CHECK_EQUAL(GetWaitStats().waiter.active_waiters, target.waiters);
        BOOST_CHECK_EQUAL(run->callbacks, 1);
        BOOST_CHECK_EQUAL(run->completions, 1);
        BOOST_CHECK_EQUAL(g_bbt_coroutine_config->m_unhandled_exception_count.load(), errors_before + !!action);
        BOOST_CHECK_NE(run->duplicate, 0);
        BOOST_CHECK_NE(run->waiter->Notify(CoEventValue::From(1000)), 0);
        BOOST_CHECK_EQUAL(run->callbacks, 1);
        BOOST_CHECK_EQUAL(run->completions, 1);
        if (action == nullptr) {
            BOOST_CHECK_EQUAL(run->winner, 0);
            BOOST_CHECK(run->status == WaitStatus::Completed);
            BOOST_CHECK(run->has_payload);
            BOOST_CHECK_EQUAL(run->payload, 42);
        } else if (action == &CancelWinner) {
            BOOST_CHECK(run->status == WaitStatus::Cancelled);
            BOOST_CHECK(!run->has_payload);
        } else {
            BOOST_CHECK_EQUAL(run->winner, 0);
            BOOST_CHECK(run->status == WaitStatus::Completed);
            BOOST_CHECK(run->has_payload);
            BOOST_CHECK_EQUAL(run->payload, 42);
        }
    }
}
