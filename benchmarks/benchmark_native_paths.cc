#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <utility>
#include <bbt/coroutine/coroutine.hpp>
#include <bbt/coroutine/detail/GlobalConfig.hpp>
#include <bbt/coroutine/detail/Scheduler.hpp>
#include <bbt/coroutine/stats/RuntimeStats.hpp>
#include <bbt/coroutine/sync/Chan.hpp>
#include <bbt/coroutine/sync/CoMutex.hpp>
#include <bbt/coroutine/sync/CoSelect.hpp>
#include <bbt/coroutine/sync/CoSignal.hpp>
#include <bbt/coroutine/sync/CoWaiter.hpp>

namespace {
using namespace bbt::co;
using namespace bbt::co::sync;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Ns = std::chrono::nanoseconds;
constexpr int kTasks = 16, kOps = 128;

enum Mode {
    Create,
    Short,
    Yield,
    Immediate,
    Notify,
    Payload,
    Sync,
    CrossThread,
    Timeout,
    MutexFast,
    MutexContended,
    SignalFast,
    SignalMany,
    Chan0,
    Chan1,
    Chan64,
    SelectReady,
    SelectPark,
    SelectRevoke,
};

constexpr const char* kNames[] = {
    "create",       "short",   "yield",        "immediate",       "notify",        "payload",     "sync_callback",
    "cross_thread", "timeout", "mutex_fast",   "mutex_contended", "signal_fast",   "signal_many", "chan0",
    "chan1",        "chan64",  "select_ready", "select_park",     "select_revoke",
};

void Check(bool ok, const char* reason)
{
    if (!ok) {
        std::fprintf(stderr, "benchmark_native_paths: %s\n", reason);
        std::_Exit(2);
    }
}

template <class Predicate> void Await(Predicate predicate, const char* stage)
{
    const auto end = Clock::now() + 2s;
    while (!predicate()) {
        Check(Clock::now() < end, stage);
        std::this_thread::yield();
    }
}

uint64_t NsSince(Clock::time_point start)
{
    return std::chrono::duration_cast<Ns>(Clock::now() - start).count();
}

uint64_t CpuNs()
{
    timespec ts{};
    Check(clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) == 0, "process CPU clock");
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

struct Result {
    // 32 subdivisions per power of two; retain the complete distribution.
    std::array<uint64_t, 64 * 32> histogram{};
    uint64_t submitted = 0, accepted = 0, exited = 0, completed = 0, witness = 0, checksum = 0;

    void Add(uint64_t ns, uint64_t token)
    {
        ns = std::max<uint64_t>(1, ns);
        const auto exponent = 63 - __builtin_clzll(ns);
        const auto mantissa = exponent >= 5 ? (ns >> (exponent - 5)) - 32 : (ns << (5 - exponent)) - 32;
        ++histogram[32 * exponent + mantissa];
        ++completed;
        checksum += token;
    }
};

struct Sample {
    std::array<uint64_t, kOps> ns{};
    std::atomic<bool> returned{false};
    uint64_t checksum = 0;
    int n = 0;

    void Add(Clock::time_point start, uint64_t token)
    {
        Check(n < kOps, "duplicate effective completion");
        ns[n++] = NsSince(start);
        checksum += token;
    }
};

struct Batch {
    explicit Batch(Result& output)
        : out(output)
        , base(GetSchedulerStats())
    {
        Check(base.blocked_coroutines == 0 && base.live_coroutines == 0, "previous batch not drained");
    }

    template <class Work> void Spawn(Work work)
    {
        Check(tasks < kTasks + 1, "in-flight budget");
        auto* sample = &samples[tasks++];
        bool accepted = false;
        bbtco_noexcept(&accepted) [sample, work = std::move(work)]() mutable {
            work(*sample);
            sample->returned.store(true, std::memory_order_release);
        };
        Check(accepted, "task rejected");
    }

    void Park(uint64_t count)
    {
        Await([&] { return GetSchedulerStats().blocked_coroutines == count; }, "required real park not observed");
        out.witness += count;
    }

    void Finish(uint64_t n, uint64_t checksum)
    {
        for (int i = 0; i < tasks; ++i)
            Await([&] { return samples[i].returned.load(std::memory_order_acquire); }, "task return");
        SchedulerStats state;
        Await(
            [&] {
                state = GetSchedulerStats();
                return state.live_coroutines == 0 && state.completed_total == base.completed_total + tasks;
            },
            "runtime drain");
        Check(state.blocked_coroutines == 0 && state.ready_coroutines == 0, "residual queued/blocked task");
        const auto submitted = state.submitted_total - base.submitted_total;
        const auto accepted = state.admitted_total - base.admitted_total;
        Check(submitted == static_cast<unsigned>(tasks) && accepted == submitted, "runtime admission mismatch");
        uint64_t observed = 0, hash = 0;
        for (int i = 0; i < tasks; ++i) {
            const auto& sample = samples[i];
            observed += sample.n;
            hash += sample.checksum;
            for (int j = 0; j < sample.n; ++j)
                out.Add(sample.ns[j], 0);
        }
        Check(observed == n && hash == checksum, "completion count or data mismatch");
        out.checksum += hash;
        out.submitted += submitted;
        out.accepted += accepted;
        out.exited += state.completed_total - base.completed_total;
    }

    Result& out;
    const SchedulerStats base;
    std::array<Sample, kTasks + 1> samples{};
    int tasks = 0;
};

uint64_t Triangular(unsigned n)
{
    return static_cast<uint64_t>(n) * (n + 1) / 2;
}

void LocalBatch(Result& out, Mode mode)
{
    Batch batch(out);
    const bool spawn_to_exit = mode == Create || mode == Short;
    const int ops = spawn_to_exit ? 1 : kOps;
    for (int i = 0; i < kTasks; ++i) {
        const auto sent = Clock::now();
        batch.Spawn([=](Sample& s) {
            if (spawn_to_exit) {
                auto value = static_cast<unsigned>(i + 1);
                if (mode == Short) {
                    // A small, fixed task that cannot be optimized into a constant.
                    volatile unsigned v = value;
                    for (int j = 0; j < 32; ++j)
                        v = v * 33 + j;
                    value = v;
                }
                s.Add(sent, value);
                return;
            }
            Chan<int, 1> chan;
            CoSignal signal;
            const auto mutex = mode == MutexFast ? CoMutex::Create() : nullptr;
            if (mode == SignalFast)
                signal.Notify();
            for (int j = 1; j <= ops; ++j) {
                auto start = Clock::now();
                int got = 0;
                switch (mode) {
                case Yield:
                    bbtco_yield;
                    break;
                case MutexFast:
                    Check(mutex->TryLock() == 0, "uncontended lock");
                    mutex->UnLock();
                    break;
                case SignalFast:
                    Check(signal.Wait() == WaitStatus::Completed, "pre-notified signal");
                    break;
                case Immediate:
                    Check(chan.TryWrite(j) == 0 && chan.TryRead(got) == 0 && got == j, "immediate buffered read/write");
                    break;
                case SelectReady:
                    Check(chan.TryWrite(j) == 0, "prime ready select");
                    start = Clock::now();
                    Check(CoSelect().CaseRead(chan, got).Run() == 0 && got == j, "immediate selection");
                    break;
                default:
                    Check(false, "invalid local case");
                }
                s.Add(start, static_cast<unsigned>(j));
            }
        });
    }
    uint64_t sum = kTasks * Triangular(ops);
    if (spawn_to_exit) {
        sum = 0;
        for (unsigned i = 1; i <= kTasks; ++i) {
            auto v = i;
            if (mode == Short)
                for (unsigned j = 0; j < 32; ++j)
                    v = v * 33 + j;
            sum += v;
        }
    }
    batch.Finish(kTasks * ops, sum);
}

void WaitBatch(Result& out, Mode mode)
{
    Batch batch(out);
    std::array<CoWaiter, kTasks> gates;
    CoSignal signal;
    for (int i = 0; i < kTasks; ++i) {
        batch.Spawn([&, i](Sample& s) {
            const auto start = Clock::now();
            const auto deadline = start + 2ms;
            auto& gate = gates[i];
            WaitStatus status{};
            if (mode == SignalMany) {
                status = signal.Wait();
            } else if (mode == Timeout) {
                status = gate.Wait({deadline});
            } else if (mode == Sync) {
                int calls = 0;
                status = gate.WaitWithCallback({}, [&] {
                    ++calls;
                    Check(gate.Notify() == 0, "early notify was not accepted");
                    return true;
                });
                Check(calls == 1, "callback count");
            } else if (mode == Payload) {
                CoEventValue payload;
                status = gate.WaitWithCallback({}, {}, &payload);
                int data = 0;
                Check(payload.Get(data) && data == i + 1, "notification payload");
            } else {
                status = gate.Wait(WaitOptions{});
            }
            Check(status == (mode == Timeout ? WaitStatus::TimedOut : WaitStatus::Completed), "wait terminal status");
            Check(mode != Timeout || Clock::now() >= deadline, "premature timeout");
            s.Add(mode == Timeout ? deadline : start, i + 1);
        });
    }
    auto notify = [&] {
        if (mode == SignalMany) {
            signal.Notify();
        } else {
            for (int i = 0; i < kTasks; ++i) {
                const auto rc = mode == Payload ? gates[i].Notify(CoEventValue::From(i + 1)) : gates[i].Notify();
                Check(rc == 0, "parked notification accepted");
            }
        }
    };
    if (mode != Sync && mode != Timeout) {
        batch.Park(kTasks);
        if (mode == CrossThread)
            notify(); // Native controller, necessarily a different OS thread.
        else
            batch.Spawn([&](Sample&) { notify(); });
    }
    batch.Finish(kTasks, Triangular(kTasks));
}

void MutexBatch(Result& out)
{
    Batch batch(out);
    const auto mutex = CoMutex::Create();
    CoWaiter owner;
    uint64_t held_count = 0;
    batch.Spawn([&](Sample&) {
        mutex->Lock();
        Check(owner.Wait(WaitOptions{}) == WaitStatus::Completed, "release mutex owner");
        mutex->UnLock();
    });
    batch.Park(1);
    for (int i = 0; i < kTasks; ++i) {
        batch.Spawn([&](Sample& s) {
            const auto start = Clock::now();
            mutex->Lock();
            const auto token = ++held_count;
            mutex->UnLock();
            s.Add(start, token);
        });
    }
    batch.Park(kTasks + 1);
    Check(owner.Notify() == 0, "owner release was not accepted");
    batch.Finish(kTasks, Triangular(kTasks));
    Check(held_count == kTasks, "critical section count");
}

template <int Capacity> void ChanBatch(Result& out)
{
    Batch batch(out);
    Chan<int, Capacity> chan;
    batch.Spawn([&](Sample&) {
        for (int i = 1; i <= kOps; ++i)
            Check(chan.Write(i) == 0, "channel send");
    });
    batch.Spawn([&](Sample& s) {
        for (int i = 1; i <= kOps; ++i) {
            const auto start = Clock::now();
            int value = 0;
            Check(chan.Read(value) == 0 && value == i, "channel FIFO delivery");
            s.Add(start, value);
        }
    });
    batch.Finish(kOps, Triangular(kOps));
}

void SelectBatch(Result& out, bool multi)
{
    Batch batch(out);
    Chan<int, 0> ready, loser_zero;
    Chan<int, 1> loser_buffer;
    batch.Spawn([&](Sample& s) {
        const auto start = Clock::now();
        int got = 0, unused = -1;
        CoSelect select;
        if (multi)
            select.CaseRead(loser_zero, unused).CaseRead(loser_buffer, unused).CaseWrite(loser_zero, 3);
        Check(
            select.CaseRead(ready, got).Run() == (multi ? 3 : 0) && got == 42 && unused == -1,
            "selection winner, value or losing branch");
        if (multi) {
            Check(
                loser_zero.TryWrite(9) != 0 && loser_zero.TryRead(unused) != 0 && unused == -1,
                "losing zero-buffer subscription remained");
            Check(
                loser_buffer.TryWrite(9) == 0 && loser_buffer.TryRead(unused) == 0 && unused == 9,
                "losing buffered branch interfered");
        }
        s.Add(start, got);
    });
    batch.Park(1);
    batch.Spawn([&](Sample&) { Check(ready.Write(42) == 0, "selection peer delivery"); });
    batch.Finish(1, 42);
}

void RunBatch(Result& out, Mode mode)
{
    switch (mode) {
    case Create:
    case Short:
    case Yield:
    case Immediate:
    case MutexFast:
    case SignalFast:
    case SelectReady:
        LocalBatch(out, mode);
        break;
    case Notify:
    case Payload:
    case Sync:
    case CrossThread:
    case Timeout:
    case SignalMany:
        WaitBatch(out, mode);
        break;
    case MutexContended:
        MutexBatch(out);
        break;
    case Chan0:
        ChanBatch<0>(out);
        break;
    case Chan1:
        ChanBatch<1>(out);
        break;
    case Chan64:
        ChanBatch<64>(out);
        break;
    case SelectPark:
    case SelectRevoke:
        SelectBatch(out, mode == SelectRevoke);
        break;
    }
}

Result RunPhase(Mode mode, int ms)
{
    Result result;
    const auto end = Clock::now() + std::chrono::milliseconds(ms);
    do {
        RunBatch(result, mode);
    } while (Clock::now() < end);
    return result;
}
} // namespace

int main(int argc, char** argv)
{
    Check(argc == 5, "usage: benchmark_native_paths MODE WORKERS WARMUP_MS MEASURE_MS");
    int mode = 0;
    while (mode < static_cast<int>(std::size(kNames)) && std::strcmp(argv[1], kNames[mode]) != 0)
        ++mode;
    Check(mode < static_cast<int>(std::size(kNames)), "unknown mode");
    const auto workers = std::stoi(argv[2]);
    const auto warm = std::stoi(argv[3]);
    const auto measure = std::stoi(argv[4]);
    Check(
        (workers == 1 || workers == 2) && warm > 0 && warm <= 1000 && measure > 0 && measure <= 8000,
        "invalid options");
    g_bbt_coroutine_config->m_cfg_static_thread_num = workers;
    g_scheduler->Start();
    Check(GetSchedulerStats().active_workers == static_cast<unsigned>(workers), "active worker count");
    RunPhase(static_cast<Mode>(mode), warm);
    const auto start = Clock::now();
    const auto cpu = CpuNs();
    const auto result = RunPhase(static_cast<Mode>(mode), measure);
    const auto wall = NsSince(start);
    const auto cpu_ns = CpuNs() - cpu;
    const auto stats = GetSchedulerStats();
    const auto stack = GetStackPoolStats();
    Check(
        stats.active_workers == static_cast<unsigned>(workers) && stack.borrowed == 0 && stack.pending == 0,
        "configuration drift or stack not drained");
    std::printf(
        "{\"mode\":\"%s\",\"workers\":%d,\"completed\":%lu,\"submitted\":%lu,\"accepted\":%lu,"
        "\"exited\":%lu,\"park_witness\":%lu,\"checksum\":%lu,\"wall_ns\":%lu,\"cpu_ns\":%lu,\"hist\":[",
        kNames[mode],
        workers,
        result.completed,
        result.submitted,
        result.accepted,
        result.exited,
        result.witness,
        result.checksum,
        wall,
        cpu_ns);
    bool first = true;
    for (unsigned i = 0; i < result.histogram.size(); ++i) {
        if (result.histogram[i] == 0)
            continue;
        std::printf("%s[%u,%lu]", first ? "" : ",", i, result.histogram[i]);
        first = false;
    }
    std::puts("]}");
    return 0;
}
