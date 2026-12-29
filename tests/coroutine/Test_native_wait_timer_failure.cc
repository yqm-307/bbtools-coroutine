#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <new>
#include <thread>
#include <boost/asio/steady_timer.hpp>
#include <bbt/coroutine/coroutine.hpp>
#include <bbt/coroutine/detail/CoPoller.hpp>
#include <bbt/coroutine/detail/Coroutine.hpp>
#include <bbt/coroutine/detail/GlobalConfig.hpp>
#include <bbt/coroutine/detail/Scheduler.hpp>
#include <bbt/coroutine/stats/RuntimeStats.hpp>
#include <bbt/coroutine/sync/Chan.hpp>
#include <bbt/coroutine/sync/CoSignal.hpp>
#include <bbt/pollevent/Event.hpp>

namespace {
using namespace bbt::co;
using namespace bbt::pollevent;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

enum class Fault { CreateNull, CreateOOM, StartError, StartThrow };

struct Scenario {
    Fault fault;
    bool cancel;
    unsigned create{0}, start{0}, hits{0};
    uint64_t registered_before_fault{0};
    uint64_t finished_before_fault{0};
    std::weak_ptr<Event> timer;
};

thread_local Scenario* current = nullptr;
thread_local bool fail_allocation = false;

struct StartFailure {};

[[noreturn]] void Fail(const char* phase)
{
    std::fprintf(stderr, "native timer failure: %s\n", phase);
    std::_Exit(EXIT_FAILURE);
}

void Require(bool passed, const char* phase)
{
    if (!passed)
        Fail(phase);
}

template <typename F> F Real(const char* symbol)
{
    auto* address = dlsym(RTLD_NEXT, symbol);
    Require(address != nullptr, symbol);
    return reinterpret_cast<F>(address);
}

void Inject(Scenario& row)
{
    ++row.hits;
    const auto stats = GetWaitStats().poll_event;
    row.registered_before_fault = stats.custom_registered_total;
    if (row.cancel)
        g_bbt_tls_coroutine_co->RequestCancel();
    row.finished_before_fault = GetWaitStats().poll_event.triggered_total;
    // Never leave per-thread injection state across a native stack switch.
    current = nullptr;
}

void OnEventHook(Event* event, Event::TestHookPoint point)
{
    if (current && current->fault == Fault::StartThrow && point == Event::TestHookPoint::StartListenArmedFd
        && current->timer.lock().get() == event) {
        Inject(*current);
        throw StartFailure{};
    }
}

template <typename Predicate> void Await(Predicate predicate, const char* phase)
{
    const auto deadline = Clock::now() + 2s;
    while (!predicate()) {
        if (Clock::now() >= deadline)
            Fail(phase);
        std::this_thread::yield();
    }
}
} // namespace

void* operator new(std::size_t size)
{
    if (fail_allocation && size == sizeof(boost::asio::steady_timer)) {
        fail_allocation = false;
        Inject(*current);
        throw std::bad_alloc();
    }
    if (auto* memory = std::malloc(size ? size : 1))
        return memory;
    throw std::bad_alloc();
}

void operator delete(void* memory) noexcept
{
    std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept
{
    std::free(memory);
}

// Linux ELF-only test substitutions at the DSO boundary. Null and nonzero are
// synthetic return values; the other rows run real CreateEvent/StartListen.
std::shared_ptr<Event>
bbt::co::detail::CoPoller::CreateEvent(evutil_socket_t fd, short events, const OnEventCallback& callback)
{
    using Function = std::shared_ptr<Event> (*)(CoPoller*, evutil_socket_t, short, const OnEventCallback&);
    static const auto real = Real<Function>("_ZN3bbt2co6detail8CoPoller11CreateEventEisRKSt8functionIFvislEE");
    auto* row = current;
    if (!row || fd != -1 || events != EventOpt::TIMEOUT)
        return real(this, fd, events, callback);
    ++row->create;
    if (row->fault == Fault::CreateNull) {
        Inject(*row);
        return {};
    }
    if (row->fault == Fault::CreateOOM)
        fail_allocation = true;
    auto timer = real(this, fd, events, callback);
    fail_allocation = false;
    row->timer = timer;
    return timer;
}

int bbt::pollevent::Event::StartListen(uint64_t timeout)
{
    using Function = int (*)(Event*, uint64_t);
    static const auto real = Real<Function>("_ZN3bbt9pollevent5Event11StartListenEm");
    if (current && current->timer.lock().get() == this) {
        ++current->start;
        if (current->fault == Fault::StartError) {
            Inject(*current);
            return -1;
        }
    }
    return real(this, timeout);
}

int main()
{
    g_bbt_coroutine_config->m_cfg_static_thread_num = 1;
    Event::SetTestHook(&OnEventHook);

    /**
     * Keep the worker running but hold the poll driver until after the failed
     * wait returns. A direct timer destructor would otherwise look like a drain.
     */
    g_scheduler->Start(SCHE_START_OPT_SCHE_NO_LOOP);

    const auto loop = g_bbt_poller->GetEventLoop();
    for (auto fault : {Fault::CreateNull, Fault::CreateOOM, Fault::StartError, Fault::StartThrow}) {
        for (bool cancel : {false, true}) {
            std::fprintf(stderr, "timer row: fault=%d cancel=%d\n", static_cast<int>(fault), cancel);
            Scenario row{fault, cancel};
            const auto sched = GetSchedulerStats();
            const auto poll = GetWaitStats().poll_event;
            const auto baseline_signal = GetSyncStats().signal;
            const auto objects = loop->GetEventNum();
            sync::CoSignal signal;
            std::atomic<unsigned> returned{0};
            WaitStatus status = WaitStatus::Completed;
            bool threw = false;
            bbtco [&]() {
                current = &row;
                try {
                    status = signal.Wait({Clock::now() + 1s});
                } catch (const std::bad_alloc&) {
                    Require(fault == Fault::CreateOOM, "unexpected bad_alloc");
                    threw = true;
                } catch (const StartFailure&) {
                    Require(fault == Fault::StartThrow, "unexpected StartFailure");
                    threw = true;
                }
                current = nullptr;
                fail_allocation = false;
                ++returned;
            };
            Await([&] { return returned.load() != 0; }, "failed wait returned");
            if (fault == Fault::StartError || fault == Fault::StartThrow)
                Require(!row.timer.expired(), "timer survived worker return until poll driver");
            g_scheduler->LoopOnce();
            Await(
                [&] {
                    return GetSchedulerStats().completed_total == sched.completed_total + 1
                           && GetWaitStats().poll_event.active_events == poll.active_events && row.timer.expired()
                           && loop->GetEventNum() == objects;
                },
                "failed wait drained");
            const auto ended = GetWaitStats().poll_event;
            const auto signal_stats = GetSyncStats().signal;
            Require(returned.load() == 1 && row.create == 1 && row.hits == 1, "exactly one injection and return");
            Require(row.start == (fault == Fault::StartError || fault == Fault::StartThrow), "fault boundary mismatch");
            Require(row.registered_before_fault == poll.custom_registered_total + 1, "registered before injection");
            Require(row.finished_before_fault == poll.triggered_total, "no delivery from the injection stack");
            Require(ended.triggered_total == poll.triggered_total + cancel, "unique existing event delivery");
            Require(ended.cancelled_total == poll.cancelled_total + cancel, "one cancel reason only if first");
            Require(signal_stats.active_waiters == baseline_signal.active_waiters, "no Signal subscription left");
            Require(signal_stats.failed_total == baseline_signal.failed_total + !cancel, "Signal failure accounting");
            Require(
                signal_stats.cancelled_total == baseline_signal.cancelled_total + cancel, "Signal cancel accounting");
            if (cancel) {
                Require(!threw && status == WaitStatus::Cancelled, "latched cancel not replaced by timer failure");
            } else if (fault == Fault::CreateOOM || fault == Fault::StartThrow) {
                Require(threw, "preparation exception propagated when no winner");
            } else {
                Require(!threw && status == WaitStatus::RuntimeUnavailable, "setup failure when no winner");
            }

            // Late notify sees no stale publication; same Signal can still complete a subsequent wait.
            signal.Notify();
            Require(
                GetSyncStats().signal.wakes_delivered_total == baseline_signal.wakes_delivered_total,
                "no stale subscriber");
            std::atomic<bool> reused{false};
            bbtco [&]() {
                Require(signal.Wait() == WaitStatus::Completed, "Signal reusable after fault");
                reused.store(true);
            };
            Await(
                [&] { return reused.load() && GetSchedulerStats().completed_total == sched.completed_total + 2; },
                "next wait and task exit");
            std::fprintf(stderr, "timer row passed\n");
        }
    }
    // Chan cancellation must be settled by Resolve, not overwritten by the
    // later setup error. The legacy -2 alone cannot distinguish those outcomes.
    Scenario chan_fault{Fault::StartError, true};
    sync::Chan<int, 1> chan;
    const auto sched = GetSchedulerStats();
    const auto poll = GetWaitStats().poll_event;
    const auto chan_stats = GetChanSelectStats().chan;
    const auto objects = loop->GetEventNum();
    std::atomic<bool> read_done{false};
    int value = 117;
    int result = 0;
    bbtco [&]() {
        current = &chan_fault;
        result = chan.TryRead(value, 1000);
        current = nullptr;
        read_done.store(true);
    };
    Await([&] { return read_done.load(); }, "cancelled channel read returned");
    Require(!chan_fault.timer.expired(), "channel timer survived worker return until poll driver");
    g_scheduler->LoopOnce();
    Await(
        [&] {
            return GetSchedulerStats().completed_total == sched.completed_total + 1
                   && GetWaitStats().poll_event.active_events == poll.active_events && chan_fault.timer.expired()
                   && loop->GetEventNum() == objects;
        },
        "cancelled channel drained");
    Require(
        chan_fault.hits == 1 && chan_fault.registered_before_fault == poll.custom_registered_total + 1,
        "channel registered before failure");
    const auto chan_after = chan.Stats();
    Require(result == -2 && value == 117 && chan_after.recv_waiters == 0, "no channel delivery or subscriber");
    Require(chan_after.recv_blocked_total == 0, "failed timer did not publish a channel receive");
    Require(GetChanSelectStats().chan.cancelled_total == chan_stats.cancelled_total + 1, "channel cancel counted once");
    Require(GetWaitStats().poll_event.cancelled_total == poll.cancelled_total + 1, "channel cancel delivered once");
    std::fprintf(stderr, "channel cancel row passed\n");
    Event::SetTestHook(nullptr);
    return 0;
}
