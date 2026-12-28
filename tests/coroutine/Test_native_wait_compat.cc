#define BOOST_TEST_MAIN
#include <boost/test/included/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <new>
#include <stdexcept>
#include <thread>
#include <utility>
#include <bbt/coroutine/coroutine.hpp>
#include <bbt/coroutine/detail/Coroutine.hpp>
#include <bbt/coroutine/detail/GlobalConfig.hpp>
#include <bbt/coroutine/detail/Scheduler.hpp>
#include <bbt/coroutine/stats/RuntimeStats.hpp>
#include <bbt/coroutine/sync/CoMutex.hpp>
#include <bbt/coroutine/sync/CoSignal.hpp>
#include <bbt/coroutine/sync/CoWaiter.hpp>
#if defined(__linux__)
#include <boost/asio/steady_timer.hpp>

namespace {
thread_local bool fail_timer_allocation = false;
thread_local unsigned timer_allocation_hits = 0;
thread_local bbt::co::detail::Coroutine* cancel_on_timer_allocation = nullptr;
} // namespace

void* operator new(std::size_t n)
{
    if (fail_timer_allocation && n == sizeof(boost::asio::steady_timer)) {
        ++timer_allocation_hits;
        if (auto* co = std::exchange(cancel_on_timer_allocation, nullptr))
            co->RequestCancel();
        throw std::bad_alloc();
    }
    if (auto* p = std::malloc(n ? n : 1))
        return p;
    throw std::bad_alloc();
}

void operator delete(void* p) noexcept
{
    std::free(p);
}

void operator delete(void* p, std::size_t) noexcept
{
    std::free(p);
}
#endif

namespace {
using namespace bbt::co;
using namespace bbt::co::sync;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

void Start()
{
    static const bool started = [] {
        g_bbt_coroutine_config->m_cfg_static_thread_num = 1;
        g_scheduler->Start();
        return true;
    }();
    (void)started;
}

template <class Predicate> void Await(Predicate pred, const char* phase, bool in_co = false)
{
    const auto end = Clock::now() + 3s;
    while (!pred()) {
        if (Clock::now() >= end) {
            std::fprintf(stderr, "native_wait_compat: timeout at %s\n", phase);
            std::_Exit(EXIT_FAILURE);
        }
        if (in_co) {
            bbtco_yield;
        } else {
            std::this_thread::yield();
        }
    }
}

void Drain(uint64_t completed)
{
    Await([=] { return GetSchedulerStats().completed_total >= completed; }, "task exit");
}
} // namespace

BOOST_AUTO_TEST_SUITE(NativeWaitCompat)

BOOST_AUTO_TEST_CASE(macro_evaluation_and_native_stack_identity)
{
    Start();
    const auto base = GetSchedulerStats().completed_total;
    int desc_evaluations = 0, output_evaluations = 0, sleep_evaluations = 0;
    bool submitted = false, stable = false, local_forms_agree = false;
    std::atomic<bool> task_done{false}, other_done{false};
    bbtco_desc((++desc_evaluations, "native wait compatibility")) [&]() {
        const auto before = GetLocalCoroutineId();
        const auto stack = GetLocalCoroutineStackSize();
        CoSignal direct;
        const auto factory = CoSignal::Create();
        direct.Notify();
        factory->Notify();
        CoWaiter direct_gate;
        const auto factory_gate = CoWaiter::Create();
        local_forms_agree = direct.Wait() == WaitStatus::Completed && factory->Wait() == WaitStatus::Completed
                            && direct_gate.WaitWithCallback(
                                   {},
                                   [&] {
                                       direct_gate.Notify();
                                       return true;
                                   })
                                   == WaitStatus::Completed
                            && factory_gate->WaitWithCallback({}, [&] {
                                   factory_gate->Notify();
                                   return true;
                               }) == WaitStatus::Completed;
        bbtco_yield;
        bbtco_sleep((++sleep_evaluations, 1));
        stable = before != 0 && stack > 0 && before == GetLocalCoroutineId() && stack == GetLocalCoroutineStackSize();
        task_done.store(true);
    };
    bbtco_noexcept((++output_evaluations, &submitted)) [&]() {
        other_done.store(true);
    };
    Await([&] { return task_done.load() && other_done.load(); }, "macro tasks returned");
    Drain(base + 2);
    BOOST_CHECK(submitted && stable && local_forms_agree);
    BOOST_CHECK_EQUAL(desc_evaluations, 1);
    BOOST_CHECK_EQUAL(output_evaluations, 1);
    BOOST_CHECK_EQUAL(sleep_evaluations, 1);
}

BOOST_AUTO_TEST_CASE(wait_setup_failures_never_publish_and_leave_no_wait_slot)
{
    struct CopyFails {
        int& calls;
        bool& should_throw;

        CopyFails(int& n, bool& fail)
            : calls(n)
            , should_throw(fail)
        {
        }

        CopyFails(const CopyFails& other)
            : calls(other.calls)
            , should_throw(other.should_throw)
        {
            if (should_throw)
                throw std::runtime_error("copy of registered callback");
        }

        bool operator()() const
        {
            ++calls;
            return true;
        }
    };

    Start();
    const auto base = GetSchedulerStats().completed_total;
    const auto wait_base = GetWaitStats();
    bool assembly_exception = false, reuse = false;
    int calls = 0;
    std::atomic<bool> done{false};
#if defined(__linux__)
    WaitStatus timer_result{};
    unsigned hits = 0;
#endif
    bbtco [&]() {
        CoWaiter gate;
        bool arm = false;
        const detail::CoroutineOnYieldCallback registered = CopyFails(calls, arm);
        arm = true;
        try {
            gate.WaitWithCallback({}, registered);
        } catch (const std::runtime_error& e) {
            assembly_exception = std::string_view(e.what()) == "copy of registered callback";
        }
#if defined(__linux__)
        timer_allocation_hits = 0;
        fail_timer_allocation = true;
        timer_result = gate.WaitWithCallback({Clock::now() + 1s}, [&] {
            ++calls;
            return true;
        });
        fail_timer_allocation = false;
        hits = timer_allocation_hits;
#endif
        reuse = gate.WaitWithCallback({}, [&] {
            gate.Notify();
            return true;
        }) == WaitStatus::Completed;
        done.store(true);
    };
    Await([&] { return done.load(); }, "failed setup and retry returned");
    Drain(base + 1);
    const auto after = GetWaitStats();
    BOOST_CHECK(assembly_exception);
    BOOST_CHECK_EQUAL(calls, 0);
    BOOST_CHECK(reuse);
    BOOST_CHECK_EQUAL(after.waiter.active_waiters, wait_base.waiter.active_waiters);
    BOOST_CHECK_EQUAL(after.poll_event.active_events, wait_base.poll_event.active_events);
#if defined(__linux__)
    BOOST_CHECK_GT(hits, 0u);
    BOOST_CHECK(timer_result == WaitStatus::RuntimeUnavailable);
#endif
}

#if defined(__linux__)
BOOST_AUTO_TEST_CASE(cowaiter_timer_create_failure_precedes_registration_and_preserves_cancellation)
{
    Start();
    const auto base = GetSchedulerStats().completed_total;
    const auto wait_base = GetWaitStats();
    const auto gate = CoWaiter::Create();
    std::atomic<bool> first_done{false}, reuse_done{false};
    WaitStatus first = WaitStatus::RuntimeUnavailable;
    WaitStatus next = WaitStatus::RuntimeUnavailable;
    WaitStatus reuse = WaitStatus::RuntimeUnavailable;
    int published = 0;
    unsigned hits = 0;

    bbtco [&]() {
        cancel_on_timer_allocation = g_bbt_tls_coroutine_co;
        timer_allocation_hits = 0;
        fail_timer_allocation = true;
        first = gate->WaitWithCallback({Clock::now() + 1s}, [&] {
            ++published;
            return true;
        });
        fail_timer_allocation = false;
        cancel_on_timer_allocation = nullptr;
        hits = timer_allocation_hits;
        next = gate->WaitWithCallback({}, [&] {
            ++published;
            return true;
        });
        first_done.store(true);
    };
    Await([&] { return first_done.load(); }, "failed timer setup and subsequent cancelled wait returned");

    bbtco [&]() {
        reuse = gate->WaitWithCallback({}, [&] {
            gate->Notify();
            return true;
        });
        reuse_done.store(true);
    };
    Await([&] { return reuse_done.load(); }, "wait slot reused after timer setup failure");
    Drain(base + 2);
    const auto after = GetWaitStats();

    // InitFdEvent gives up after one attempt plus three retries. This is before
    // successful registration, unlike the independent timer used by CoSignal.
    BOOST_CHECK_EQUAL(hits, 4u);
    BOOST_CHECK(first == WaitStatus::RuntimeUnavailable);
    BOOST_CHECK(next == WaitStatus::Cancelled);
    BOOST_CHECK_EQUAL(published, 0);
    BOOST_CHECK(reuse == WaitStatus::Completed);
    BOOST_CHECK_EQUAL(after.waiter.active_waiters, wait_base.waiter.active_waiters);
    BOOST_CHECK_EQUAL(after.poll_event.active_events, wait_base.poll_event.active_events);
}
#endif

BOOST_AUTO_TEST_CASE(rpc_persistent_predicate)
{
    Start();
    const auto base = GetSchedulerStats().completed_total;
    for (bool early : {true, false}) {
        std::mutex mu;
        const auto gate = CoWaiter::Create();
        int reply = 0;
        std::atomic<int> registered{0};
        std::atomic<bool> done{false};
        int early_notify = 0;
        int late_notify = -1;
        bool protected_reply = false;
        WaitStatus result = WaitStatus::RuntimeUnavailable;
        if (early) {
            std::lock_guard<std::mutex> lock(mu);
            reply = 42;
            early_notify = gate->Notify();
        }
        bbtco [&]() {
            result = gate->WaitWithCallback({Clock::now() + 2s}, [&] {
                std::lock_guard<std::mutex> lock(mu);
                registered.fetch_add(1);
                if (reply != 0)
                    late_notify = gate->Notify();
                return false; // A registered callback's boolean is not an admission result.
            });
            std::lock_guard<std::mutex> lock(mu);
            protected_reply = reply == 42 && registered.load() == 1;
            done.store(true);
        };
        if (!early) {
            Await([&] { return registered.load() != 0; }, "RPC registered before completion");
            std::lock_guard<std::mutex> lock(mu);
            reply = 42;
            late_notify = gate->Notify();
        }
        Await([&] { return done.load(); }, "RPC returned");
        Drain(base + (early ? 1 : 2));
        BOOST_CHECK(!early || early_notify != 0);
        BOOST_CHECK_EQUAL(late_notify, 0);
        BOOST_CHECK(result == WaitStatus::Completed);
        BOOST_CHECK(protected_reply);
    }
}

BOOST_AUTO_TEST_CASE(redis_synchronous_notify_and_handoff)
{
    Start();
    const auto base = GetSchedulerStats().completed_total;
    unsigned runs = 0;
    for (const int mode : {0, 1, 2, 3}) { // available, closed, overload, enqueue
        std::mutex mu;
        bool queued = false, closed = false, overloaded = false, callback_active = false;
        int slot = mode == 0 ? 73 : 0;
        int handed = 0, calls = 0, notified = -1;
        std::atomic<bool> registered{false}, done{false};
        WaitStatus result = WaitStatus::RuntimeUnavailable;
        bool drained = false;
        const auto gate = CoWaiter::Create();
        bbtco [&]() {
            result = gate->WaitWithCallback({Clock::now() + 2s}, [&] {
                std::lock_guard<std::mutex> lock(mu);
                callback_active = true;
                ++calls;
                if ((closed = mode == 1) || (slot != 0) || (overloaded = mode == 2)) {
                    handed = std::exchange(slot, 0);
                    notified = gate->Notify();
                } else {
                    queued = true;
                }
                callback_active = false;
                registered.store(true);
                return true;
            });
            std::lock_guard<std::mutex> lock(mu);
            drained = !callback_active && (queued == (mode == 3));
            queued = false;
            slot = std::exchange(handed, 0);
            done.store(true);
        };
        bool witnessed_queue = mode != 3;
        if (mode == 3) {
            Await([&] { return registered.load(); }, "Redis enqueue");
            std::lock_guard<std::mutex> lock(mu);
            witnessed_queue = queued && !callback_active;
            handed = 73;
            notified = gate->Notify();
        }
        Await([&] { return done.load(); }, "Redis returned");
        Drain(base + ++runs);
        BOOST_CHECK(result == WaitStatus::Completed);
        BOOST_CHECK_EQUAL(calls, 1);
        BOOST_CHECK_EQUAL(notified, 0);
        BOOST_CHECK(witnessed_queue && drained && !queued && handed == 0);
        BOOST_CHECK_EQUAL(closed, mode == 1);
        BOOST_CHECK_EQUAL(overloaded, mode == 2);
        BOOST_CHECK_EQUAL(slot, (mode == 0 || mode == 3) ? 73 : 0);
    }
}

BOOST_AUTO_TEST_CASE(expired_cancel_disabled_and_reuse)
{
    Start();
    const auto base = GetSchedulerStats().completed_total;
    const auto gate = CoWaiter::Create();
    std::atomic<bool> registered{false}, first_returned{false}, done{false};
    int publishes = 0;
    WaitStatus expired{}, disabled{}, reused{}, precancelled{};
    bbtco [&]() {
        expired = gate->WaitWithCallback({Clock::now()}, [&] {
            ++publishes;
            return true;
        });
        disabled = gate->WaitWithCallback({Clock::now() + 300ms}, [&] {
            registered.store(true);
            return true;
        });
        first_returned.store(true);
        reused = gate->WaitWithCallback({}, [&] {
            gate->Notify();
            return true;
        });
        g_bbt_tls_coroutine_co->RequestCancel();
        precancelled = gate->WaitWithCallback({Clock::now()}, [&] {
            ++publishes;
            return true;
        });
        done.store(true);
    };
    Await([&] { return registered.load(); }, "waiter registered");
    gate->Cancel();
    const int ignored = gate->Notify();
    BOOST_CHECK(!first_returned.load());
    Await([&] { return done.load(); }, "wait rounds returned");
    Drain(base + 1);
    BOOST_CHECK(expired == WaitStatus::TimedOut);
    BOOST_CHECK(disabled == WaitStatus::TimedOut);
    BOOST_CHECK(ignored != 0);
    BOOST_CHECK(reused == WaitStatus::Completed);
    BOOST_CHECK(precancelled == WaitStatus::Cancelled);
    BOOST_CHECK_EQUAL(publishes, 0);
}

BOOST_AUTO_TEST_CASE(notified_mutex_waiter_retries_after_barge)
{
    Start();
    const auto base = GetSchedulerStats().completed_total;
    const auto before_mutex = GetSyncStats().mutex.contended_total;
    const auto mu = CoMutex::Create();
    bool acquired = false;
    int barged = -1;
    std::atomic<bool> held{false}, owner_done{false}, waiter_done{false};
    bbtco [&]() {
        mu->Lock();
        held.store(true);
        Await([] { return GetSchedulerStats().blocked_coroutines == 1; }, "mutex initial park", true);
        mu->UnLock();
        barged = mu->TryLock(); // Same worker, no yield between wake and trying the lock.
        if (barged != 0) {
            owner_done.store(true);
            return;
        }
        Await([&] { return GetSchedulerStats().blocked_coroutines == 1; }, "mutex waiter re-park", true);
        if (acquired)
            std::_Exit(EXIT_FAILURE);
        mu->UnLock();
        owner_done.store(true);
    };
    Await([&] { return held.load(); }, "mutex held");
    bbtco [&]() {
        mu->Lock();
        acquired = true;
        mu->UnLock();
        waiter_done.store(true);
    };
    Await([&] { return owner_done.load() && waiter_done.load(); }, "both lock tasks returned");
    Drain(base + 2);
    BOOST_CHECK_EQUAL(barged, 0);
    BOOST_CHECK(acquired);
    BOOST_CHECK_GT(GetSyncStats().mutex.contended_total, before_mutex);
}

BOOST_AUTO_TEST_CASE(cancelled_mutex_wait_reports_one_and_leaves_successor_live)
{
    Start();
    const auto base = GetSchedulerStats().completed_total;
    const auto mu = CoMutex::Create();
    std::atomic<bool> held{false}, release{false}, cancel_sent{false}, loser_done{false}, winner_done{false};
    std::atomic<detail::Coroutine*> loser{nullptr};
    int cancelled = -1, acquired = -1;
    bbtco [&]() {
        mu->Lock();
        held.store(true);
        Await([&] { return release.load(); }, "mutex release gate", true);
        mu->UnLock();
    };
    Await([&] { return held.load(); }, "cancel control holds mutex");
    bbtco [&]() {
        loser.store(g_bbt_tls_coroutine_co);
        cancelled = mu->TryLock(60000);
        loser_done.store(true);
        Await([&] { return cancel_sent.load(); }, "keep cancellation target alive", true);
    };
    Await([&] { return loser.load() && GetSchedulerStats().blocked_coroutines == 1; }, "first claimant parked");
    bbtco [&]() {
        acquired = mu->TryLock(60000);
        if (acquired == 0)
            mu->UnLock();
        winner_done.store(true);
    };
    Await([] { return GetSchedulerStats().blocked_coroutines == 2; }, "successor parked behind first claimant");
    loser.load()->RequestCancel();
    cancel_sent.store(true);
    Await([&] { return loser_done.load(); }, "cancelled claimant returned without unlock");
    BOOST_CHECK_EQUAL(cancelled, 1);
    BOOST_CHECK(!winner_done.load());
    release.store(true);
    Await([&] { return winner_done.load(); }, "successor acquired after unlock");
    Drain(base + 3);
    BOOST_CHECK_EQUAL(acquired, 0);
    BOOST_CHECK_EQUAL(GetSyncStats().mutex.active_waiters, 0u);
}

BOOST_AUTO_TEST_SUITE_END()
