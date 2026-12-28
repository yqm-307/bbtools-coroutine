/**
 * @file Bench_lua_mixed_load.cc
 * @brief 同 Worker 混合负载调度对照基准与存储/分配快照工具（真实 Lua 5.4.9 适配）。
 *
 * 在 2-Worker 运行时中将 Worker 0 作为混跑目标核、Worker 1 作为跨核对端，
 * 对比 cpp_solo、cpp_plus_cpp、cpp_plus_ext 与 cpp_plus_lua 四组场景在
 * mutex、signal、chan_roundtrip 与 select 四类共享原语上的吞吐、延迟与无进展间隔，
 * 并采集恒定原生在途数下的栈池、Lua VM 与 RSS 存储快照。
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <bbt/coroutine/ExternalContext.hpp>
#include <bbt/coroutine/ExternalSync.hpp>
#include <bbt/coroutine/coroutine.hpp>

#include "LuaCoroutineHost.hpp"

using namespace bbt::co;
using namespace bbt::co::lua_host;
using namespace bbt::co::sync;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

inline int64_t NowNs() noexcept
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

/* 匹配各场景单切片 CPU 负载的轻算力循环，防止编译器整体消除。 */
void BurnCpu(int iters) noexcept
{
    volatile uint64_t acc = 0x9e3779b97f4a7c15ULL;
    for (int i = 0; i < iters; ++i)
        acc = (acc * 6364136223846793005ULL + 1442695040888963407ULL) ^ static_cast<uint64_t>(i);
    (void)acc;
}

template <class Predicate> bool WaitUntil(Predicate&& pred, std::chrono::milliseconds budget = 15000ms)
{
    const auto deadline = Clock::now() + budget;
    while (!pred()) {
        if (Clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

[[noreturn]] void FailClosedExit(const char* where, const char* reason) noexcept
{
    std::fprintf(stderr, "FATAL_FAIL_CLOSED [%s]: %s\n", where ? where : "bench", reason ? reason : "timeout");
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(1);
}

size_t ReadRssBytes() noexcept
{
    std::ifstream in("/proc/self/statm");
    size_t total_pages = 0;
    size_t resident_pages = 0;
    if (!(in >> total_pages >> resident_pages))
        return 0;
    const long page_size = ::sysconf(_SC_PAGESIZE);
    return resident_pages * static_cast<size_t>(page_size > 0 ? page_size : 4096);
}

std::thread::id ProbeWorkerTid(detail::ProcesserId worker_id)
{
    ExternalWorkerPinToken pin{};
    if (AcquireExternalWorkerPin(worker_id, pin) != ExternalWorkerPinStatus::Ok)
        return {};

    struct Probe {
        std::mutex mu;
        std::condition_variable cv;
        bool done{false};
        std::thread::id tid{};
    };

    auto st = std::make_shared<Probe>();

    struct Ctx {
        std::shared_ptr<Probe> st;

        ExternalAction Resume(const ExternalResumeInput&)
        {
            {
                std::lock_guard<std::mutex> lock(st->mu);
                st->tid = std::this_thread::get_id();
                st->done = true;
            }
            st->cv.notify_all();
            return ExternalAction::Complete();
        }

        void Destroy(ExternalDestroyReason) noexcept {}
    };

    ExternalTaskOptions opts{};
    opts.placement = ExternalPlacement::FixedWorker;
    opts.worker_pin = pin;
    opts.desc = "bench_probe_tid";
    const auto sub = SubmitExternalTask(opts, Ctx{st});
    if (!sub.ok) {
        (void)ReleaseExternalWorkerPin(pin);
        return {};
    }
    bool done = false;
    {
        std::unique_lock<std::mutex> lock(st->mu);
        done = st->cv.wait_for(lock, 5000ms, [&] { return st->done; });
    }
    const auto rel_rc = ReleaseExternalWorkerPin(pin);
    const bool pin_zero = WaitUntil([&] { return GetExternalWorkerPinCount(worker_id) == 0; });
    if (!done || rel_rc != ExternalWorkerPinStatus::Ok || !pin_zero)
        return {};
    return st->tid;
}

struct SideMetrics {
    std::atomic<uint64_t> submitted{0};
    std::atomic<uint64_t> admitted{0};
    std::atomic<uint64_t> completed{0};
    std::atomic<uint64_t> failed{0};
    std::atomic<uint64_t> drained{0};
    std::atomic<uint64_t> w0_hits{0};
    std::atomic<uint64_t> w1_hits{0};
    std::atomic<uint64_t> other_hits{0};
    std::atomic<uint64_t> ops_done{0};

    std::mutex mu;
    std::vector<double> latencies_us;
    std::vector<int64_t> progress_ns;

    void RecordThread(std::thread::id tid, std::thread::id tid0, std::thread::id tid1)
    {
        if (tid == tid0)
            w0_hits.fetch_add(1, std::memory_order_relaxed);
        else if (tid == tid1)
            w1_hits.fetch_add(1, std::memory_order_relaxed);
        else
            other_hits.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordOp(double lat_us, int64_t now_ns)
    {
        ops_done.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(mu);
        latencies_us.push_back(lat_us);
        progress_ns.push_back(now_ns);
    }
};

struct SummaryRow {
    std::string scenario;
    std::string primitive;
    std::string side;
    uint64_t submitted{0};
    uint64_t admitted{0};
    uint64_t completed{0};
    uint64_t failed{0};
    uint64_t drained{0};
    uint64_t ops{0};
    uint64_t expected_ops{0};
    double elapsed_ms{0.0};
    double ops_per_sec{0.0};
    double p50_us{0.0};
    double p99_us{0.0};
    double max_no_progress_ms{0.0};
    uint64_t w0_hits{0};
    uint64_t w1_hits{0};
    uint64_t other_hits{0};
};

SummaryRow SummarizeSide(
    const std::string& scenario,
    const std::string& primitive,
    const std::string& side,
    SideMetrics& m,
    uint64_t expected_ops,
    int64_t start_ns,
    int64_t end_ns)
{
    SummaryRow r{};
    r.scenario = scenario;
    r.primitive = primitive;
    r.side = side;
    r.submitted = m.submitted.load(std::memory_order_acquire);
    r.admitted = m.admitted.load(std::memory_order_acquire);
    r.completed = m.completed.load(std::memory_order_acquire);
    r.failed = m.failed.load(std::memory_order_acquire);
    r.drained = m.drained.load(std::memory_order_acquire);
    r.ops = m.ops_done.load(std::memory_order_acquire);
    r.expected_ops = expected_ops;
    r.w0_hits = m.w0_hits.load(std::memory_order_acquire);
    r.w1_hits = m.w1_hits.load(std::memory_order_acquire);
    r.other_hits = m.other_hits.load(std::memory_order_acquire);

    const double elapsed_s = std::max(1e-6, static_cast<double>(end_ns - start_ns) / 1e9);
    r.elapsed_ms = elapsed_s * 1000.0;
    r.ops_per_sec = static_cast<double>(r.ops) / elapsed_s;

    std::vector<double> lats;
    std::vector<int64_t> prog;
    {
        std::lock_guard<std::mutex> lock(m.mu);
        lats = m.latencies_us;
        prog = m.progress_ns;
    }
    if (!lats.empty()) {
        std::sort(lats.begin(), lats.end());
        const size_t i50 = std::min(lats.size() - 1, lats.size() * 50 / 100);
        const size_t i99 = std::min(lats.size() - 1, lats.size() * 99 / 100);
        r.p50_us = lats[i50];
        r.p99_us = lats[i99];
    }
    if (!prog.empty()) {
        std::sort(prog.begin(), prog.end());
        int64_t max_gap = std::max<int64_t>(0, prog.front() - start_ns);
        for (size_t i = 1; i < prog.size(); ++i)
            max_gap = std::max(max_gap, prog[i] - prog[i - 1]);
        max_gap = std::max(max_gap, end_ns - prog.back());
        r.max_no_progress_ms = static_cast<double>(max_gap) / 1e6;
    }
    return r;
}

enum class ScenarioKind {
    CppSolo = 0,
    CppPlusCpp = 1,
    CppPlusExt = 2,
    CppPlusLua = 3,
};

const char* ScenarioName(ScenarioKind kind) noexcept
{
    switch (kind) {
    case ScenarioKind::CppSolo:
        return "cpp_solo";
    case ScenarioKind::CppPlusCpp:
        return "cpp_plus_cpp";
    case ScenarioKind::CppPlusExt:
        return "cpp_plus_ext";
    case ScenarioKind::CppPlusLua:
        return "cpp_plus_lua";
    }
    return "unknown";
}

/* Lua 基准脚本通过轻量 C 回调共享统一算力与统计口径；所有回调封闭 C++ 异常，绝不穿越 Lua C 帧。 */
struct LuaBenchBridge {
    SideMetrics* metrics{nullptr};
    std::thread::id tid0{};
    std::thread::id tid1{};
    std::atomic<int>* arrived{nullptr};
    std::vector<int64_t>* wave_notify_ns{nullptr};
    std::atomic<int>* park_counter{nullptr};
    std::atomic<uint64_t> callback_exceptions{0};
    std::atomic<uint64_t> lua_resume_slices_checked{0};
    std::atomic<uint64_t> lua_resume_slice_affinity_violations{0};
};

LuaBenchBridge g_bridge{};

int LuaBenchNowNs(lua_State* L)
{
    lua_Integer ns = 0;
    try {
        ns = static_cast<lua_Integer>(NowNs());
    } catch (...) {
        g_bridge.callback_exceptions.fetch_add(1, std::memory_order_relaxed);
    }
    lua_pushinteger(L, ns);
    return 1;
}

int LuaBenchBurn(lua_State* L)
{
    const int iters = static_cast<int>(lua_tointeger(L, 1));
    try {
        BurnCpu(iters);
    } catch (...) {
        g_bridge.callback_exceptions.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

int LuaBenchRecordOp(lua_State* L)
{
    const double lat_us = static_cast<double>(lua_tonumber(L, 1));
    try {
        const int64_t now_ns = NowNs();
        if (g_bridge.metrics) {
            g_bridge.metrics->RecordThread(std::this_thread::get_id(), g_bridge.tid0, g_bridge.tid1);
            g_bridge.metrics->RecordOp(lat_us, now_ns);
        }
    } catch (...) {
        g_bridge.callback_exceptions.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

int LuaBenchRecordSignalWave(lua_State* L)
{
    const int wave = static_cast<int>(lua_tointeger(L, 1));
    try {
        const int64_t now_ns = NowNs();
        double lat_us = 0.0;
        if (g_bridge.wave_notify_ns && wave >= 0 && static_cast<size_t>(wave) < g_bridge.wave_notify_ns->size()) {
            const int64_t t0 = (*g_bridge.wave_notify_ns)[static_cast<size_t>(wave)];
            if (t0 > 0 && now_ns >= t0)
                lat_us = static_cast<double>(now_ns - t0) / 1000.0;
        }
        if (g_bridge.metrics) {
            g_bridge.metrics->RecordThread(std::this_thread::get_id(), g_bridge.tid0, g_bridge.tid1);
            g_bridge.metrics->RecordOp(lat_us, now_ns);
        }
    } catch (...) {
        g_bridge.callback_exceptions.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

int LuaBenchMarkArrived(lua_State*)
{
    try {
        if (g_bridge.arrived)
            g_bridge.arrived->fetch_add(1, std::memory_order_acq_rel);
    } catch (...) {
        g_bridge.callback_exceptions.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

int LuaBenchMarkParked(lua_State*)
{
    try {
        if (g_bridge.park_counter)
            g_bridge.park_counter->fetch_add(1, std::memory_order_acq_rel);
    } catch (...) {
        g_bridge.callback_exceptions.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

void RegisterBenchCallbacks(LuaBindings& b)
{
    b.SetCFunction("bench_now_ns", &LuaBenchNowNs);
    b.SetCFunction("bench_burn", &LuaBenchBurn);
    b.SetCFunction("bench_record_op", &LuaBenchRecordOp);
    b.SetCFunction("bench_record_sig_wave", &LuaBenchRecordSignalWave);
    b.SetCFunction("bench_mark_arrived", &LuaBenchMarkArrived);
    b.SetCFunction("bench_mark_parked", &LuaBenchMarkParked);
}

void AttachLuaSliceAffinityTrace(LuaVmDomain& vm, std::thread::id expected_tid)
{
    vm.SetTraceThreadHook([expected_tid](detail::CoroutineId, std::thread::id tid) {
        g_bridge.lua_resume_slices_checked.fetch_add(1, std::memory_order_relaxed);
        if (tid != expected_tid)
            g_bridge.lua_resume_slice_affinity_violations.fetch_add(1, std::memory_order_relaxed);
    });
}

void RunMutexBenchmark(
    ScenarioKind scenario,
    detail::ProcesserId worker0,
    detail::ProcesserId worker1,
    std::thread::id tid0,
    std::thread::id tid1,
    std::vector<SummaryRow>& rows,
    bool& any_failure)
{
    constexpr int kTasks = 48;
    constexpr int kRounds = 4;
    constexpr int kBurn = 200;

    auto mtx = CoMutex::Create();
    SideMetrics cpp_m{};
    SideMetrics cont_m{};

    std::shared_ptr<LuaVmDomain> vm;
    ExternalWorkerPinToken ext_pin{};
    if (scenario == ScenarioKind::CppPlusLua) {
        g_bridge.metrics = &cont_m;
        g_bridge.tid0 = tid0;
        g_bridge.tid1 = tid1;
        std::string err;
        vm = LuaVmDomain::Create(
            worker0,
            LuaVmOptions{256, 0, 0},
            [&](LuaBindings& b) {
                RegisterBenchCallbacks(b);
                b.SetMutex("bm_mtx", mtx);
            },
            &err);
        if (!vm) {
            std::fprintf(stderr, "FATAL: LuaVmDomain::Create failed in mutex bench: %s\n", err.c_str());
            std::exit(2);
        }
        AttachLuaSliceAffinityTrace(*vm, tid0);
    } else if (scenario == ScenarioKind::CppPlusExt) {
        if (AcquireExternalWorkerPin(worker0, ext_pin) != ExternalWorkerPinStatus::Ok) {
            std::fprintf(stderr, "FATAL: AcquireExternalWorkerPin failed\n");
            std::exit(2);
        }
    }

    const int64_t start_ns = NowNs();

    /* 跨核对端协程在 Worker 1 参与少量共享锁争抢，保持跨核交错真实存在。 */
    std::atomic<bool> peer_done{false};
    g_scheduler->RegistCoroutineTaskOn(worker1, [&]() {
        for (int i = 0; i < 24; ++i) {
            mtx->Lock();
            BurnCpu(kBurn);
            mtx->UnLock();
            bbtco_yield
        }
        peer_done.store(true, std::memory_order_release);
    });

    for (int i = 0; i < kTasks; ++i) {
        cpp_m.submitted.fetch_add(1, std::memory_order_relaxed);
        cpp_m.admitted.fetch_add(1, std::memory_order_relaxed);
        g_scheduler->RegistCoroutineTaskOn(worker0, [&]() {
            for (int r = 0; r < kRounds; ++r) {
                mtx->Lock();
                BurnCpu(kBurn);
                const int64_t t0 = NowNs();
                bbtco_yield const int64_t t1 = NowNs();
                cpp_m.RecordThread(std::this_thread::get_id(), tid0, tid1);
                cpp_m.RecordOp(static_cast<double>(t1 - t0) / 1000.0, t1);
                mtx->UnLock();
            }
            cpp_m.completed.fetch_add(1, std::memory_order_acq_rel);
            cpp_m.drained.fetch_add(1, std::memory_order_acq_rel);
        });
    }

    if (scenario == ScenarioKind::CppPlusCpp) {
        for (int i = 0; i < kTasks; ++i) {
            cont_m.submitted.fetch_add(1, std::memory_order_relaxed);
            cont_m.admitted.fetch_add(1, std::memory_order_relaxed);
            g_scheduler->RegistCoroutineTaskOn(worker0, [&]() {
                for (int r = 0; r < kRounds; ++r) {
                    mtx->Lock();
                    BurnCpu(kBurn);
                    const int64_t t0 = NowNs();
                    bbtco_yield const int64_t t1 = NowNs();
                    cont_m.RecordThread(std::this_thread::get_id(), tid0, tid1);
                    cont_m.RecordOp(static_cast<double>(t1 - t0) / 1000.0, t1);
                    mtx->UnLock();
                }
                cont_m.completed.fetch_add(1, std::memory_order_acq_rel);
                cont_m.drained.fetch_add(1, std::memory_order_acq_rel);
            });
        }
    } else if (scenario == ScenarioKind::CppPlusExt) {
        struct ExtMutexCtx {
            CoMutex::SPtr mtx;
            SideMetrics* m;
            std::thread::id tid0;
            std::thread::id tid1;
            int round{0};
            int phase{0};
            int64_t yield_start_ns{0};
            ExternalMutexLease lease{};

            ExternalAction Resume(const ExternalResumeInput& input)
            {
                if (phase == 0) {
                    if (round >= kRounds)
                        return ExternalAction::Complete();
                    phase = 1;
                    return ExternalAction::Wait(ExternalWaitMutexLock(mtx));
                }
                if (phase == 1) {
                    auto* l = input.wait_result.TryGet<ExternalMutexLease>();
                    if (!l || !l->Valid())
                        return ExternalAction::Fail("mutex lock failed");
                    lease = std::move(*l);
                    BurnCpu(kBurn);
                    yield_start_ns = NowNs();
                    phase = 2;
                    return ExternalAction::Ready();
                }
                const int64_t t1 = NowNs();
                m->RecordThread(std::this_thread::get_id(), tid0, tid1);
                m->RecordOp(static_cast<double>(t1 - yield_start_ns) / 1000.0, t1);
                (void)lease.Unlock();
                ++round;
                phase = 0;
                if (round >= kRounds)
                    return ExternalAction::Complete();
                phase = 1;
                return ExternalAction::Wait(ExternalWaitMutexLock(mtx));
            }

            void Destroy(ExternalDestroyReason) noexcept { (void)lease.Unlock(); }
        };

        for (int i = 0; i < kTasks; ++i) {
            cont_m.submitted.fetch_add(1, std::memory_order_relaxed);
            ExternalTaskOptions opts{};
            opts.placement = ExternalPlacement::FixedWorker;
            opts.worker_pin = ext_pin;
            opts.desc = "bench_ext_mutex";
            opts.on_complete = [&](const ExternalCompletionInfo& info) {
                if (info.destroy_reason == ExternalDestroyReason::Completed)
                    cont_m.completed.fetch_add(1, std::memory_order_acq_rel);
                else
                    cont_m.failed.fetch_add(1, std::memory_order_acq_rel);
                cont_m.drained.fetch_add(1, std::memory_order_acq_rel);
            };
            if (SubmitExternalTask(opts, ExtMutexCtx{mtx, &cont_m, tid0, tid1}).ok)
                cont_m.admitted.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (scenario == ScenarioKind::CppPlusLua) {
        const std::string script = R"lua(
            for r = 1, 4 do
                local st, lease = bm_mtx:lock()
                assert(st == "ok" and lease:valid())
                bench_burn(200)
                local t0 = bench_now_ns()
                bbt.yield()
                local t1 = bench_now_ns()
                bench_record_op((t1 - t0) / 1000.0)
                assert(lease:unlock() == "ok")
            end
        )lua";
        for (int i = 0; i < kTasks; ++i) {
            cont_m.submitted.fetch_add(1, std::memory_order_relaxed);
            LuaTaskOptions opts{};
            opts.name = "bench_lua_mutex";
            opts.on_complete = [&](const ExternalCompletionInfo& info) {
                if (info.destroy_reason == ExternalDestroyReason::Completed)
                    cont_m.completed.fetch_add(1, std::memory_order_acq_rel);
                else
                    cont_m.failed.fetch_add(1, std::memory_order_acq_rel);
                cont_m.drained.fetch_add(1, std::memory_order_acq_rel);
            };
            if (vm->Spawn(script, std::move(opts)).ok)
                cont_m.admitted.fetch_add(1, std::memory_order_relaxed);
        }
    }

    const bool mutex_drained = WaitUntil([&] {
        const bool cpp_done = cpp_m.drained.load(std::memory_order_acquire) == static_cast<uint64_t>(kTasks);
        const bool cont_done = (scenario == ScenarioKind::CppSolo)
                               || (cont_m.drained.load(std::memory_order_acquire) == static_cast<uint64_t>(kTasks));
        return cpp_done && cont_done && peer_done.load(std::memory_order_acquire);
    });
    if (!mutex_drained)
        FailClosedExit("mutex_bench", "timed out waiting for mutex benchmark tasks to drain");
    const int64_t end_ns = NowNs();

    if (vm) {
        const auto rep = vm->RequestShutdown(3000ms);
        const bool pin_zero = WaitUntil([&] { return GetExternalWorkerPinCount(worker0) == 0; });
        if (!rep.drained || !rep.vm_closed || !rep.pin_released || rep.teardown_failed || !pin_zero)
            any_failure = true;
    }
    if (ext_pin.Valid()) {
        const auto rel_rc = ReleaseExternalWorkerPin(ext_pin);
        const bool pin_zero = WaitUntil([&] { return GetExternalWorkerPinCount(worker0) == 0; });
        if (rel_rc != ExternalWorkerPinStatus::Ok || !pin_zero)
            any_failure = true;
    }

    const uint64_t expected_ops = static_cast<uint64_t>(kTasks * kRounds);
    rows.push_back(SummarizeSide(ScenarioName(scenario), "mutex", "cpp", cpp_m, expected_ops, start_ns, end_ns));
    if (scenario != ScenarioKind::CppSolo)
        rows.push_back(
            SummarizeSide(ScenarioName(scenario), "mutex", "contender", cont_m, expected_ops, start_ns, end_ns));
}

void RunSignalBenchmark(
    ScenarioKind scenario,
    detail::ProcesserId worker0,
    detail::ProcesserId worker1,
    std::thread::id tid0,
    std::thread::id tid1,
    std::vector<SummaryRow>& rows,
    bool& any_failure)
{
    constexpr int kWaves = 24;
    constexpr int kWaitersPerWave = 8;
    constexpr int kBurn = 150;

    std::vector<CoSignal::SPtr> sigs;
    sigs.reserve(kWaves);
    for (int w = 0; w < kWaves; ++w)
        sigs.push_back(CoSignal::Create());

    std::vector<int64_t> wave_notify_ns(kWaves, 0);
    std::atomic<int> arrived{0};
    SideMetrics cpp_m{};
    SideMetrics cont_m{};

    std::shared_ptr<LuaVmDomain> vm;
    ExternalWorkerPinToken ext_pin{};
    if (scenario == ScenarioKind::CppPlusLua) {
        g_bridge.metrics = &cont_m;
        g_bridge.tid0 = tid0;
        g_bridge.tid1 = tid1;
        g_bridge.arrived = &arrived;
        g_bridge.wave_notify_ns = &wave_notify_ns;
        std::string err;
        vm = LuaVmDomain::Create(
            worker0,
            LuaVmOptions{256, 0, 0},
            [&](LuaBindings& b) {
                RegisterBenchCallbacks(b);
                for (int w = 0; w < kWaves; ++w)
                    b.SetSignal(("bm_sig_" + std::to_string(w)).c_str(), sigs[static_cast<size_t>(w)]);
            },
            &err);
        if (!vm) {
            std::fprintf(stderr, "FATAL: LuaVmDomain::Create failed in signal bench: %s\n", err.c_str());
            std::exit(2);
        }
        AttachLuaSliceAffinityTrace(*vm, tid0);
    } else if (scenario == ScenarioKind::CppPlusExt) {
        if (AcquireExternalWorkerPin(worker0, ext_pin) != ExternalWorkerPinStatus::Ok)
            FailClosedExit("signal_bench", "AcquireExternalWorkerPin failed");
    }

    const int64_t start_ns = NowNs();

    for (int w = 0; w < kWaves; ++w) {
        arrived.store(0, std::memory_order_release);
        const int expected_arrived = (scenario == ScenarioKind::CppSolo) ? kWaitersPerWave : (2 * kWaitersPerWave);
        auto sig = sigs[static_cast<size_t>(w)];

        for (int i = 0; i < kWaitersPerWave; ++i) {
            cpp_m.submitted.fetch_add(1, std::memory_order_relaxed);
            cpp_m.admitted.fetch_add(1, std::memory_order_relaxed);
            g_scheduler->RegistCoroutineTaskOn(worker0, [&, w, sig]() {
                arrived.fetch_add(1, std::memory_order_acq_rel);
                const auto st = sig->Wait();
                const int64_t now_ns = NowNs();
                BurnCpu(kBurn);
                cpp_m.RecordThread(std::this_thread::get_id(), tid0, tid1);
                const int64_t t0 = wave_notify_ns[static_cast<size_t>(w)];
                const double lat_us = (t0 > 0 && now_ns >= t0) ? static_cast<double>(now_ns - t0) / 1000.0 : 0.0;
                cpp_m.RecordOp(lat_us, now_ns);
                if (st == WaitStatus::Completed)
                    cpp_m.completed.fetch_add(1, std::memory_order_acq_rel);
                else
                    cpp_m.failed.fetch_add(1, std::memory_order_acq_rel);
                cpp_m.drained.fetch_add(1, std::memory_order_acq_rel);
            });
        }

        if (scenario == ScenarioKind::CppPlusCpp) {
            for (int i = 0; i < kWaitersPerWave; ++i) {
                cont_m.submitted.fetch_add(1, std::memory_order_relaxed);
                cont_m.admitted.fetch_add(1, std::memory_order_relaxed);
                g_scheduler->RegistCoroutineTaskOn(worker0, [&, w, sig]() {
                    arrived.fetch_add(1, std::memory_order_acq_rel);
                    const auto st = sig->Wait();
                    const int64_t now_ns = NowNs();
                    BurnCpu(kBurn);
                    cont_m.RecordThread(std::this_thread::get_id(), tid0, tid1);
                    const int64_t t0 = wave_notify_ns[static_cast<size_t>(w)];
                    const double lat_us = (t0 > 0 && now_ns >= t0) ? static_cast<double>(now_ns - t0) / 1000.0 : 0.0;
                    cont_m.RecordOp(lat_us, now_ns);
                    if (st == WaitStatus::Completed)
                        cont_m.completed.fetch_add(1, std::memory_order_acq_rel);
                    else
                        cont_m.failed.fetch_add(1, std::memory_order_acq_rel);
                    cont_m.drained.fetch_add(1, std::memory_order_acq_rel);
                });
            }
        } else if (scenario == ScenarioKind::CppPlusExt) {
            struct ExtSigCtx {
                CoSignal::SPtr sig;
                SideMetrics* m;
                std::atomic<int>* arrived;
                std::vector<int64_t>* wave_ns;
                int wave;
                std::thread::id tid0;
                std::thread::id tid1;
                int step{0};

                ExternalAction Resume(const ExternalResumeInput& input)
                {
                    if (step == 0) {
                        step = 1;
                        arrived->fetch_add(1, std::memory_order_acq_rel);
                        return ExternalAction::Wait(ExternalWaitSignal(sig));
                    }
                    const int64_t now_ns = NowNs();
                    BurnCpu(kBurn);
                    m->RecordThread(std::this_thread::get_id(), tid0, tid1);
                    const int64_t t0 = (*wave_ns)[static_cast<size_t>(wave)];
                    const double lat_us = (t0 > 0 && now_ns >= t0) ? static_cast<double>(now_ns - t0) / 1000.0 : 0.0;
                    m->RecordOp(lat_us, now_ns);
                    if (input.reason == ExternalResumeReason::WaitCompleted)
                        return ExternalAction::Complete();
                    return ExternalAction::Fail("signal wait failed");
                }

                void Destroy(ExternalDestroyReason) noexcept {}
            };

            for (int i = 0; i < kWaitersPerWave; ++i) {
                cont_m.submitted.fetch_add(1, std::memory_order_relaxed);
                ExternalTaskOptions opts{};
                opts.placement = ExternalPlacement::FixedWorker;
                opts.worker_pin = ext_pin;
                opts.desc = "bench_ext_signal";
                opts.on_complete = [&](const ExternalCompletionInfo& info) {
                    if (info.destroy_reason == ExternalDestroyReason::Completed)
                        cont_m.completed.fetch_add(1, std::memory_order_acq_rel);
                    else
                        cont_m.failed.fetch_add(1, std::memory_order_acq_rel);
                    cont_m.drained.fetch_add(1, std::memory_order_acq_rel);
                };
                if (SubmitExternalTask(opts, ExtSigCtx{sig, &cont_m, &arrived, &wave_notify_ns, w, tid0, tid1, 0}).ok)
                    cont_m.admitted.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (scenario == ScenarioKind::CppPlusLua) {
            const std::string script = "bench_mark_arrived(); local st = bm_sig_" + std::to_string(w)
                                       + ":wait(5000); assert(st == 'ok'); bench_burn(150); bench_record_sig_wave("
                                       + std::to_string(w) + ")";
            for (int i = 0; i < kWaitersPerWave; ++i) {
                cont_m.submitted.fetch_add(1, std::memory_order_relaxed);
                LuaTaskOptions opts{};
                opts.name = "bench_lua_signal";
                opts.on_complete = [&](const ExternalCompletionInfo& info) {
                    if (info.destroy_reason == ExternalDestroyReason::Completed)
                        cont_m.completed.fetch_add(1, std::memory_order_acq_rel);
                    else
                        cont_m.failed.fetch_add(1, std::memory_order_acq_rel);
                    cont_m.drained.fetch_add(1, std::memory_order_acq_rel);
                };
                if (vm->Spawn(script, std::move(opts)).ok)
                    cont_m.admitted.fetch_add(1, std::memory_order_relaxed);
            }
        }

        if (!WaitUntil([&] { return arrived.load(std::memory_order_acquire) >= expected_arrived; }))
            FailClosedExit("signal_bench", "timed out waiting for wave waiters to arrive");
        std::this_thread::sleep_for(500us);

        std::atomic<bool> notified{false};
        g_scheduler->RegistCoroutineTaskOn(worker1, [&, w, sig]() {
            wave_notify_ns[static_cast<size_t>(w)] = NowNs();
            sig->Notify();
            notified.store(true, std::memory_order_release);
        });
        if (!WaitUntil([&] { return notified.load(std::memory_order_acquire); }))
            FailClosedExit("signal_bench", "timed out waiting for wave notify");

        const uint64_t expected_done = static_cast<uint64_t>((w + 1) * kWaitersPerWave);
        const bool wave_drained = WaitUntil([&] {
            const bool c1 = cpp_m.drained.load(std::memory_order_acquire) >= expected_done;
            const bool c2 = (scenario == ScenarioKind::CppSolo)
                            || (cont_m.drained.load(std::memory_order_acquire) >= expected_done);
            return c1 && c2;
        });
        if (!wave_drained)
            FailClosedExit("signal_bench", "timed out waiting for wave waiters to drain");
    }

    const int64_t end_ns = NowNs();
    if (vm) {
        const auto rep = vm->RequestShutdown(3000ms);
        const bool pin_zero = WaitUntil([&] { return GetExternalWorkerPinCount(worker0) == 0; });
        if (!rep.drained || !rep.vm_closed || !rep.pin_released || rep.teardown_failed || !pin_zero)
            any_failure = true;
    }
    if (ext_pin.Valid()) {
        const auto rel_rc = ReleaseExternalWorkerPin(ext_pin);
        const bool pin_zero = WaitUntil([&] { return GetExternalWorkerPinCount(worker0) == 0; });
        if (rel_rc != ExternalWorkerPinStatus::Ok || !pin_zero)
            any_failure = true;
    }
    g_bridge.arrived = nullptr;
    g_bridge.wave_notify_ns = nullptr;

    const uint64_t expected_ops = static_cast<uint64_t>(kWaves * kWaitersPerWave);
    rows.push_back(SummarizeSide(ScenarioName(scenario), "signal", "cpp", cpp_m, expected_ops, start_ns, end_ns));
    if (scenario != ScenarioKind::CppSolo)
        rows.push_back(
            SummarizeSide(ScenarioName(scenario), "signal", "contender", cont_m, expected_ops, start_ns, end_ns));
}

void RunChanRoundtripBenchmark(
    ScenarioKind scenario,
    detail::ProcesserId worker0,
    detail::ProcesserId worker1,
    std::thread::id tid0,
    std::thread::id tid1,
    std::vector<SummaryRow>& rows,
    bool& any_failure)
{
    constexpr int kTasks = 32;
    constexpr int kPairsPerTask = 4;
    constexpr int kBurn = 150;
    const int total_pairs = (scenario == ScenarioKind::CppSolo ? 1 : 2) * kTasks * kPairsPerTask;

    auto ch0_req = ChanInt0::Create();
    auto ch0_resp = ChanInt0::Create();
    auto ch64_req = ChanInt64::Create();
    auto ch64_resp = ChanInt64::Create();

    SideMetrics cpp_m{};
    SideMetrics cont_m{};

    std::shared_ptr<LuaVmDomain> vm;
    ExternalWorkerPinToken ext_pin{};
    if (scenario == ScenarioKind::CppPlusLua) {
        g_bridge.metrics = &cont_m;
        g_bridge.tid0 = tid0;
        g_bridge.tid1 = tid1;
        std::string err;
        vm = LuaVmDomain::Create(
            worker0,
            LuaVmOptions{256, 0, 0},
            [&](LuaBindings& b) {
                RegisterBenchCallbacks(b);
                b.SetChan("ch0_req", ch0_req);
                b.SetChan("ch0_resp", ch0_resp);
                b.SetChan("ch64_req", ch64_req);
                b.SetChan("ch64_resp", ch64_resp);
            },
            &err);
        if (!vm) {
            std::fprintf(stderr, "FATAL: LuaVmDomain::Create failed in chan bench: %s\n", err.c_str());
            std::exit(2);
        }
        AttachLuaSliceAffinityTrace(*vm, tid0);
    } else if (scenario == ScenarioKind::CppPlusExt) {
        if (AcquireExternalWorkerPin(worker0, ext_pin) != ExternalWorkerPinStatus::Ok)
            FailClosedExit("chan_bench", "AcquireExternalWorkerPin failed");
    }

    const int64_t start_ns = NowNs();

    std::atomic<int> echoes_done{0};
    g_scheduler->RegistCoroutineTaskOn(worker1, [&]() {
        for (int i = 0; i < total_pairs; ++i) {
            int v = 0;
            if (ch0_req->Read(v) == 0)
                (void)ch0_resp->Write(v + 1);
        }
        echoes_done.fetch_add(1, std::memory_order_acq_rel);
    });
    g_scheduler->RegistCoroutineTaskOn(worker1, [&]() {
        for (int i = 0; i < total_pairs; ++i) {
            int v = 0;
            if (ch64_req->Read(v) == 0)
                (void)ch64_resp->Write(v + 1);
        }
        echoes_done.fetch_add(1, std::memory_order_acq_rel);
    });

    for (int i = 0; i < kTasks; ++i) {
        cpp_m.submitted.fetch_add(1, std::memory_order_relaxed);
        cpp_m.admitted.fetch_add(1, std::memory_order_relaxed);
        g_scheduler->RegistCoroutineTaskOn(worker0, [&, i]() {
            bool ok = true;
            for (int r = 0; r < kPairsPerTask; ++r) {
                const int64_t t0 = NowNs();
                int reply0 = 0;
                if (ch0_req->Write(i * 10 + r) != 0 || ch0_resp->Read(reply0) != 0) {
                    ok = false;
                    break;
                }
                const int64_t t1 = NowNs();
                BurnCpu(kBurn);
                cpp_m.RecordThread(std::this_thread::get_id(), tid0, tid1);
                cpp_m.RecordOp(static_cast<double>(t1 - t0) / 1000.0, t1);

                const int64_t t2 = NowNs();
                int reply64 = 0;
                if (ch64_req->Write(i * 10 + r) != 0 || ch64_resp->Read(reply64) != 0) {
                    ok = false;
                    break;
                }
                const int64_t t3 = NowNs();
                BurnCpu(kBurn);
                cpp_m.RecordThread(std::this_thread::get_id(), tid0, tid1);
                cpp_m.RecordOp(static_cast<double>(t3 - t2) / 1000.0, t3);
            }
            if (ok)
                cpp_m.completed.fetch_add(1, std::memory_order_acq_rel);
            else
                cpp_m.failed.fetch_add(1, std::memory_order_acq_rel);
            cpp_m.drained.fetch_add(1, std::memory_order_acq_rel);
        });
    }

    if (scenario == ScenarioKind::CppPlusCpp) {
        for (int i = 0; i < kTasks; ++i) {
            cont_m.submitted.fetch_add(1, std::memory_order_relaxed);
            cont_m.admitted.fetch_add(1, std::memory_order_relaxed);
            g_scheduler->RegistCoroutineTaskOn(worker0, [&, i]() {
                bool ok = true;
                for (int r = 0; r < kPairsPerTask; ++r) {
                    const int64_t t0 = NowNs();
                    int reply0 = 0;
                    if (ch0_req->Write(i * 10 + r) != 0 || ch0_resp->Read(reply0) != 0) {
                        ok = false;
                        break;
                    }
                    const int64_t t1 = NowNs();
                    BurnCpu(kBurn);
                    cont_m.RecordThread(std::this_thread::get_id(), tid0, tid1);
                    cont_m.RecordOp(static_cast<double>(t1 - t0) / 1000.0, t1);

                    const int64_t t2 = NowNs();
                    int reply64 = 0;
                    if (ch64_req->Write(i * 10 + r) != 0 || ch64_resp->Read(reply64) != 0) {
                        ok = false;
                        break;
                    }
                    const int64_t t3 = NowNs();
                    BurnCpu(kBurn);
                    cont_m.RecordThread(std::this_thread::get_id(), tid0, tid1);
                    cont_m.RecordOp(static_cast<double>(t3 - t2) / 1000.0, t3);
                }
                if (ok)
                    cont_m.completed.fetch_add(1, std::memory_order_acq_rel);
                else
                    cont_m.failed.fetch_add(1, std::memory_order_acq_rel);
                cont_m.drained.fetch_add(1, std::memory_order_acq_rel);
            });
        }
    } else if (scenario == ScenarioKind::CppPlusExt) {
        struct ExtChanCtx {
            ChanInt0::SPtr ch0_req;
            ChanInt0::SPtr ch0_resp;
            ChanInt64::SPtr ch64_req;
            ChanInt64::SPtr ch64_resp;
            SideMetrics* m;
            std::thread::id tid0;
            std::thread::id tid1;
            int id;
            int round{0};
            int phase{0};
            int64_t t0{0};

            ExternalAction Resume(const ExternalResumeInput& input)
            {
                if (phase == 0) {
                    if (round >= kPairsPerTask)
                        return ExternalAction::Complete();
                    t0 = NowNs();
                    phase = 1;
                    return ExternalAction::Wait(ExternalWaitChanWrite(ch0_req, id * 10 + round));
                }
                if (phase == 1) {
                    phase = 2;
                    return ExternalAction::Wait(ExternalWaitChanRead(ch0_resp));
                }
                if (phase == 2) {
                    auto* r = input.wait_result.TryGet<ExternalChannelReadResult<int, 0>>();
                    if (!r || !r->delivery || !r->delivery->Valid())
                        return ExternalAction::Fail("ch0_resp read failed");
                    r->delivery->Confirm();
                    const int64_t t1 = NowNs();
                    BurnCpu(kBurn);
                    m->RecordThread(std::this_thread::get_id(), tid0, tid1);
                    m->RecordOp(static_cast<double>(t1 - t0) / 1000.0, t1);
                    t0 = NowNs();
                    phase = 3;
                    return ExternalAction::Wait(ExternalWaitChanWrite(ch64_req, id * 10 + round));
                }
                if (phase == 3) {
                    phase = 4;
                    return ExternalAction::Wait(ExternalWaitChanRead(ch64_resp));
                }
                auto* r = input.wait_result.TryGet<ExternalChannelReadResult<int, 64>>();
                if (!r || !r->delivery || !r->delivery->Valid())
                    return ExternalAction::Fail("ch64_resp read failed");
                r->delivery->Confirm();
                const int64_t t1 = NowNs();
                BurnCpu(kBurn);
                m->RecordThread(std::this_thread::get_id(), tid0, tid1);
                m->RecordOp(static_cast<double>(t1 - t0) / 1000.0, t1);
                ++round;
                if (round >= kPairsPerTask)
                    return ExternalAction::Complete();
                t0 = NowNs();
                phase = 1;
                return ExternalAction::Wait(ExternalWaitChanWrite(ch0_req, id * 10 + round));
            }

            void Destroy(ExternalDestroyReason) noexcept {}
        };

        for (int i = 0; i < kTasks; ++i) {
            cont_m.submitted.fetch_add(1, std::memory_order_relaxed);
            ExternalTaskOptions opts{};
            opts.placement = ExternalPlacement::FixedWorker;
            opts.worker_pin = ext_pin;
            opts.desc = "bench_ext_chan";
            opts.on_complete = [&](const ExternalCompletionInfo& info) {
                if (info.destroy_reason == ExternalDestroyReason::Completed)
                    cont_m.completed.fetch_add(1, std::memory_order_acq_rel);
                else
                    cont_m.failed.fetch_add(1, std::memory_order_acq_rel);
                cont_m.drained.fetch_add(1, std::memory_order_acq_rel);
            };
            if (SubmitExternalTask(opts, ExtChanCtx{ch0_req, ch0_resp, ch64_req, ch64_resp, &cont_m, tid0, tid1, i})
                    .ok) {
                cont_m.admitted.fetch_add(1, std::memory_order_relaxed);
            }
        }
    } else if (scenario == ScenarioKind::CppPlusLua) {
        const std::string script = R"lua(
            for r = 1, 4 do
                local t0 = bench_now_ns()
                assert(ch0_req:write(r) == "ok")
                local s0, v0 = ch0_resp:read()
                assert(s0 == "ok")
                local t1 = bench_now_ns()
                bench_burn(150)
                bench_record_op((t1 - t0) / 1000.0)

                local t2 = bench_now_ns()
                assert(ch64_req:write(r) == "ok")
                local s64, v64 = ch64_resp:read()
                assert(s64 == "ok")
                local t3 = bench_now_ns()
                bench_burn(150)
                bench_record_op((t3 - t2) / 1000.0)
            end
        )lua";
        for (int i = 0; i < kTasks; ++i) {
            cont_m.submitted.fetch_add(1, std::memory_order_relaxed);
            LuaTaskOptions opts{};
            opts.name = "bench_lua_chan";
            opts.on_complete = [&](const ExternalCompletionInfo& info) {
                if (info.destroy_reason == ExternalDestroyReason::Completed)
                    cont_m.completed.fetch_add(1, std::memory_order_acq_rel);
                else
                    cont_m.failed.fetch_add(1, std::memory_order_acq_rel);
                cont_m.drained.fetch_add(1, std::memory_order_acq_rel);
            };
            if (vm->Spawn(script, std::move(opts)).ok)
                cont_m.admitted.fetch_add(1, std::memory_order_relaxed);
        }
    }

    const bool chan_drained = WaitUntil([&] {
        const bool cpp_done = cpp_m.drained.load(std::memory_order_acquire) == static_cast<uint64_t>(kTasks);
        const bool cont_done = (scenario == ScenarioKind::CppSolo)
                               || (cont_m.drained.load(std::memory_order_acquire) == static_cast<uint64_t>(kTasks));
        return cpp_done && cont_done && echoes_done.load(std::memory_order_acquire) == 2;
    });
    if (!chan_drained)
        FailClosedExit("chan_bench", "timed out waiting for channel roundtrip tasks to drain");
    const int64_t end_ns = NowNs();

    if (vm) {
        const auto rep = vm->RequestShutdown(3000ms);
        const bool pin_zero = WaitUntil([&] { return GetExternalWorkerPinCount(worker0) == 0; });
        if (!rep.drained || !rep.vm_closed || !rep.pin_released || rep.teardown_failed || !pin_zero)
            any_failure = true;
    }
    if (ext_pin.Valid()) {
        const auto rel_rc = ReleaseExternalWorkerPin(ext_pin);
        const bool pin_zero = WaitUntil([&] { return GetExternalWorkerPinCount(worker0) == 0; });
        if (rel_rc != ExternalWorkerPinStatus::Ok || !pin_zero)
            any_failure = true;
    }

    const uint64_t expected_ops = static_cast<uint64_t>(kTasks * kPairsPerTask * 2);
    rows.push_back(
        SummarizeSide(ScenarioName(scenario), "chan_roundtrip", "cpp", cpp_m, expected_ops, start_ns, end_ns));
    if (scenario != ScenarioKind::CppSolo)
        rows.push_back(SummarizeSide(
            ScenarioName(scenario), "chan_roundtrip", "contender", cont_m, expected_ops, start_ns, end_ns));
}

void RunSelectBenchmark(
    ScenarioKind scenario,
    detail::ProcesserId worker0,
    detail::ProcesserId worker1,
    std::thread::id tid0,
    std::thread::id tid1,
    std::vector<SummaryRow>& rows,
    bool& any_failure)
{
    constexpr int kTasks = 32;
    constexpr int kRounds = 4;
    constexpr int kBurn = 150;
    const int total_reads = (scenario == ScenarioKind::CppSolo ? 1 : 2) * kTasks * kRounds;
    const int half_a = total_reads / 2;
    const int half_b = total_reads - half_a;

    auto ch_idle = ChanInt1::Create();
    auto ch_a = ChanInt0::Create();
    auto ch_b = ChanInt64::Create();

    SideMetrics cpp_m{};
    SideMetrics cont_m{};

    std::shared_ptr<LuaVmDomain> vm;
    ExternalWorkerPinToken ext_pin{};
    if (scenario == ScenarioKind::CppPlusLua) {
        g_bridge.metrics = &cont_m;
        g_bridge.tid0 = tid0;
        g_bridge.tid1 = tid1;
        std::string err;
        vm = LuaVmDomain::Create(
            worker0,
            LuaVmOptions{256, 0, 0},
            [&](LuaBindings& b) {
                RegisterBenchCallbacks(b);
                b.SetChan("sel_idle", ch_idle);
                b.SetChan("sel_a", ch_a);
                b.SetChan("sel_b", ch_b);
            },
            &err);
        if (!vm) {
            std::fprintf(stderr, "FATAL: LuaVmDomain::Create failed in select bench: %s\n", err.c_str());
            std::exit(2);
        }
        AttachLuaSliceAffinityTrace(*vm, tid0);
    } else if (scenario == ScenarioKind::CppPlusExt) {
        if (AcquireExternalWorkerPin(worker0, ext_pin) != ExternalWorkerPinStatus::Ok)
            FailClosedExit("select_bench", "AcquireExternalWorkerPin failed");
    }

    const int64_t start_ns = NowNs();

    std::atomic<int> feeders_done{0};
    g_scheduler->RegistCoroutineTaskOn(worker1, [&]() {
        for (int i = 0; i < half_a; ++i)
            (void)ch_a->Write(i);
        feeders_done.fetch_add(1, std::memory_order_acq_rel);
    });
    g_scheduler->RegistCoroutineTaskOn(worker1, [&]() {
        for (int i = 0; i < half_b; ++i)
            (void)ch_b->Write(10000 + i);
        feeders_done.fetch_add(1, std::memory_order_acq_rel);
    });

    for (int i = 0; i < kTasks; ++i) {
        cpp_m.submitted.fetch_add(1, std::memory_order_relaxed);
        cpp_m.admitted.fetch_add(1, std::memory_order_relaxed);
        g_scheduler->RegistCoroutineTaskOn(worker0, [&]() {
            bool ok = true;
            for (int r = 0; r < kRounds; ++r) {
                int v_idle = 0;
                int v_a = 0;
                int v_b = 0;
                const int64_t t0 = NowNs();
                const int idx = CoSelect().CaseRead(ch_idle, v_idle).CaseRead(ch_a, v_a).CaseRead(ch_b, v_b).Run();
                const int64_t t1 = NowNs();
                if (idx != 1 && idx != 2) {
                    ok = false;
                    break;
                }
                BurnCpu(kBurn);
                cpp_m.RecordThread(std::this_thread::get_id(), tid0, tid1);
                cpp_m.RecordOp(static_cast<double>(t1 - t0) / 1000.0, t1);
            }
            if (ok)
                cpp_m.completed.fetch_add(1, std::memory_order_acq_rel);
            else
                cpp_m.failed.fetch_add(1, std::memory_order_acq_rel);
            cpp_m.drained.fetch_add(1, std::memory_order_acq_rel);
        });
    }

    if (scenario == ScenarioKind::CppPlusCpp) {
        for (int i = 0; i < kTasks; ++i) {
            cont_m.submitted.fetch_add(1, std::memory_order_relaxed);
            cont_m.admitted.fetch_add(1, std::memory_order_relaxed);
            g_scheduler->RegistCoroutineTaskOn(worker0, [&]() {
                bool ok = true;
                for (int r = 0; r < kRounds; ++r) {
                    int v_idle = 0;
                    int v_a = 0;
                    int v_b = 0;
                    const int64_t t0 = NowNs();
                    const int idx = CoSelect().CaseRead(ch_idle, v_idle).CaseRead(ch_a, v_a).CaseRead(ch_b, v_b).Run();
                    const int64_t t1 = NowNs();
                    if (idx != 1 && idx != 2) {
                        ok = false;
                        break;
                    }
                    BurnCpu(kBurn);
                    cont_m.RecordThread(std::this_thread::get_id(), tid0, tid1);
                    cont_m.RecordOp(static_cast<double>(t1 - t0) / 1000.0, t1);
                }
                if (ok)
                    cont_m.completed.fetch_add(1, std::memory_order_acq_rel);
                else
                    cont_m.failed.fetch_add(1, std::memory_order_acq_rel);
                cont_m.drained.fetch_add(1, std::memory_order_acq_rel);
            });
        }
    } else if (scenario == ScenarioKind::CppPlusExt) {
        struct ExtSelCtx {
            ChanInt1::SPtr ch_idle;
            ChanInt0::SPtr ch_a;
            ChanInt64::SPtr ch_b;
            SideMetrics* m;
            std::thread::id tid0;
            std::thread::id tid1;
            int round{0};
            bool waiting{false};
            int64_t t0{0};

            ExternalWaitRequest NextSelect()
            {
                ExternalSelectBuilder b;
                b.CaseRead(ch_idle).CaseRead(ch_a).CaseRead(ch_b);
                return b.BuildWaitRequest();
            }

            ExternalAction Resume(const ExternalResumeInput& input)
            {
                if (!waiting) {
                    waiting = true;
                    t0 = NowNs();
                    return ExternalAction::Wait(NextSelect());
                }
                auto* sel = input.wait_result.TryGet<ExternalSelectResult>();
                if (!sel || sel->status != ExternalSelectStatus::Selected || !sel->has_value)
                    return ExternalAction::Fail("select failed");
                if (sel->index == 1) {
                    auto* d = sel->delivery.TryGet<ExternalChannelDelivery<int, 0>>();
                    if (!d || !d->Valid())
                        return ExternalAction::Fail("missing delivery 0");
                    d->Confirm();
                } else if (sel->index == 2) {
                    auto* d = sel->delivery.TryGet<ExternalChannelDelivery<int, 64>>();
                    if (!d || !d->Valid())
                        return ExternalAction::Fail("missing delivery 64");
                    d->Confirm();
                } else {
                    return ExternalAction::Fail("unexpected select index");
                }
                const int64_t t1 = NowNs();
                BurnCpu(kBurn);
                m->RecordThread(std::this_thread::get_id(), tid0, tid1);
                m->RecordOp(static_cast<double>(t1 - t0) / 1000.0, t1);
                ++round;
                if (round >= kRounds)
                    return ExternalAction::Complete();
                t0 = NowNs();
                return ExternalAction::Wait(NextSelect());
            }

            void Destroy(ExternalDestroyReason) noexcept {}
        };

        for (int i = 0; i < kTasks; ++i) {
            cont_m.submitted.fetch_add(1, std::memory_order_relaxed);
            ExternalTaskOptions opts{};
            opts.placement = ExternalPlacement::FixedWorker;
            opts.worker_pin = ext_pin;
            opts.desc = "bench_ext_select";
            opts.on_complete = [&](const ExternalCompletionInfo& info) {
                if (info.destroy_reason == ExternalDestroyReason::Completed)
                    cont_m.completed.fetch_add(1, std::memory_order_acq_rel);
                else
                    cont_m.failed.fetch_add(1, std::memory_order_acq_rel);
                cont_m.drained.fetch_add(1, std::memory_order_acq_rel);
            };
            if (SubmitExternalTask(opts, ExtSelCtx{ch_idle, ch_a, ch_b, &cont_m, tid0, tid1}).ok)
                cont_m.admitted.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (scenario == ScenarioKind::CppPlusLua) {
        const std::string script = R"lua(
            for r = 1, 4 do
                local t0 = bench_now_ns()
                local res = bbt.select({
                    cases = {
                        { op = "read", chan = sel_idle },
                        { op = "read", chan = sel_a },
                        { op = "read", chan = sel_b },
                    },
                })
                local t1 = bench_now_ns()
                assert(res.status == "selected" and res.has_value and (res.index == 1 or res.index == 2))
                bench_burn(150)
                bench_record_op((t1 - t0) / 1000.0)
            end
        )lua";
        for (int i = 0; i < kTasks; ++i) {
            cont_m.submitted.fetch_add(1, std::memory_order_relaxed);
            LuaTaskOptions opts{};
            opts.name = "bench_lua_select";
            opts.on_complete = [&](const ExternalCompletionInfo& info) {
                if (info.destroy_reason == ExternalDestroyReason::Completed)
                    cont_m.completed.fetch_add(1, std::memory_order_acq_rel);
                else
                    cont_m.failed.fetch_add(1, std::memory_order_acq_rel);
                cont_m.drained.fetch_add(1, std::memory_order_acq_rel);
            };
            if (vm->Spawn(script, std::move(opts)).ok)
                cont_m.admitted.fetch_add(1, std::memory_order_relaxed);
        }
    }

    const bool select_drained = WaitUntil([&] {
        const bool cpp_done = cpp_m.drained.load(std::memory_order_acquire) == static_cast<uint64_t>(kTasks);
        const bool cont_done = (scenario == ScenarioKind::CppSolo)
                               || (cont_m.drained.load(std::memory_order_acquire) == static_cast<uint64_t>(kTasks));
        return cpp_done && cont_done && feeders_done.load(std::memory_order_acquire) == 2;
    });
    if (!select_drained)
        FailClosedExit("select_bench", "timed out waiting for select benchmark tasks to drain");
    const int64_t end_ns = NowNs();

    if (vm) {
        const auto rep = vm->RequestShutdown(3000ms);
        const bool pin_zero = WaitUntil([&] { return GetExternalWorkerPinCount(worker0) == 0; });
        if (!rep.drained || !rep.vm_closed || !rep.pin_released || rep.teardown_failed || !pin_zero)
            any_failure = true;
    }
    if (ext_pin.Valid()) {
        const auto rel_rc = ReleaseExternalWorkerPin(ext_pin);
        const bool pin_zero = WaitUntil([&] { return GetExternalWorkerPinCount(worker0) == 0; });
        if (rel_rc != ExternalWorkerPinStatus::Ok || !pin_zero)
            any_failure = true;
    }

    const uint64_t expected_ops = static_cast<uint64_t>(kTasks * kRounds);
    rows.push_back(SummarizeSide(ScenarioName(scenario), "select", "cpp", cpp_m, expected_ops, start_ns, end_ns));
    if (scenario != ScenarioKind::CppSolo)
        rows.push_back(
            SummarizeSide(ScenarioName(scenario), "select", "contender", cont_m, expected_ops, start_ns, end_ns));
}

LuaVmStatsSnapshot PrintStorageSnapshot(const char* label, size_t actual_ext_active, LuaVmDomain* vm)
{
    const StackPoolStats sp = GetStackPoolStats();
    const LuaVmStatsSnapshot ls = vm ? vm->Stats(true) : LuaVmStatsSnapshot{};
    const size_t rss_kb = ReadRssBytes() / 1024;
    std::printf(
        "| %-14s | %3zu | %3zu | %4llu | %4llu | %4llu | %4llu | %5llu | %9zu | %9zu | %9zu | %7zu |\n",
        label,
        actual_ext_active,
        ls.active_tasks,
        static_cast<unsigned long long>(sp.borrowed),
        static_cast<unsigned long long>(sp.pending),
        static_cast<unsigned long long>(sp.idle),
        static_cast<unsigned long long>(sp.peak_borrowed),
        static_cast<unsigned long long>(sp.miss_total),
        ls.lua_alloc_bytes,
        ls.lua_peak_bytes,
        ls.lua_gc_bytes,
        rss_kb);
    return ls;
}

void RunStorageSnapshotSection(detail::ProcesserId worker0, std::thread::id tid0, bool& any_failure)
{
    /* 保持恒定 4 条原生有栈协程挂起在位，验证外部/Lua 挂起规模扩增期间原生栈池零新增。 */
    constexpr int kConstNative = 4;
    auto native_gate = CoSignal::Create();
    std::atomic<int> native_ready{0};
    std::atomic<int> native_done{0};
    for (int i = 0; i < kConstNative; ++i) {
        g_scheduler->RegistCoroutineTaskOn(worker0, [&]() {
            native_ready.fetch_add(1, std::memory_order_acq_rel);
            (void)native_gate->Wait();
            native_done.fetch_add(1, std::memory_order_acq_rel);
        });
    }
    if (!WaitUntil([&] { return native_ready.load(std::memory_order_acquire) == kConstNative; }))
        FailClosedExit("storage_snapshot", "timed out waiting for constant native coroutines");
    std::this_thread::sleep_for(15ms);

    auto hold_sig_32 = CoSignal::Create();
    auto hold_sig_128 = CoSignal::Create();
    std::atomic<int> park_count{0};
    g_bridge.park_counter = &park_count;

    std::string err;
    auto vm = LuaVmDomain::Create(
        worker0,
        LuaVmOptions{256, 0, 0},
        [&](LuaBindings& b) {
            RegisterBenchCallbacks(b);
            b.SetSignal("hold_sig_32", hold_sig_32);
            b.SetSignal("hold_sig_128", hold_sig_128);
        },
        &err);
    if (!vm) {
        std::fprintf(stderr, "FATAL: LuaVmDomain::Create failed in storage snapshot: %s\n", err.c_str());
        std::exit(2);
    }
    AttachLuaSliceAffinityTrace(*vm, tid0);

    std::printf("\n=== STORAGE & ALLOCATION SNAPSHOT (constant native_inflight=%d) ===\n", kConstNative);
    std::printf(
        "sizeof(LuaVmDomain::TaskState)=%zu sizeof(ExternalMutexLease)=%zu sizeof(ExternalWaitRequest)=%zu "
        "sizeof(ExternalAction)=%zu\n",
        sizeof(LuaVmDomain::TaskState),
        sizeof(ExternalMutexLease),
        sizeof(ExternalWaitRequest),
        sizeof(ExternalAction));
    std::printf(
        "| Stage          | Ext | Lua | Brwd | Pend | Free | Peak | Alloc | LuaAllocB | LuaPeakB  | LuaGcB    | RSS_KiB |\n");
    std::printf(
        "|----------------|-----|-----|------|------|------|------|-------|-----------|-----------|-----------|---------|\n");

    const StackPoolStats base_sp = GetStackPoolStats();
    const auto ls_idle = PrintStorageSnapshot("idle_0", 0, vm.get());
    if (ls_idle.active_tasks != 0)
        any_failure = true;

    std::atomic<int> lua_done{0};
    std::atomic<int> lua_failed{0};
    int lua_admitted = 0;
    for (int i = 0; i < 32; ++i) {
        LuaTaskOptions opts{};
        opts.name = "snap_lua_32";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            if (info.destroy_reason != ExternalDestroyReason::Completed)
                lua_failed.fetch_add(1, std::memory_order_acq_rel);
            lua_done.fetch_add(1, std::memory_order_acq_rel);
        };
        const auto sub = vm->Spawn(
            R"lua(
                local buf = string.rep("a", 512)
                bench_mark_parked()
                local st = hold_sig_32:wait(10000)
                assert(st == "ok" and #buf == 512)
            )lua",
            std::move(opts));
        if (sub.ok)
            ++lua_admitted;
        else
            any_failure = true;
    }
    if (!WaitUntil([&] { return park_count.load(std::memory_order_acquire) >= 32; }))
        FailClosedExit("storage_snapshot", "timed out waiting for 32 Lua tasks to park");
    std::this_thread::sleep_for(15ms);
    const auto ls_32 = PrintStorageSnapshot("lua_peak_32", 0, vm.get());
    if (ls_32.active_tasks != 32)
        any_failure = true;

    for (int i = 0; i < 96; ++i) {
        LuaTaskOptions opts{};
        opts.name = "snap_lua_128";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            if (info.destroy_reason != ExternalDestroyReason::Completed)
                lua_failed.fetch_add(1, std::memory_order_acq_rel);
            lua_done.fetch_add(1, std::memory_order_acq_rel);
        };
        const auto sub = vm->Spawn(
            R"lua(
                local buf = string.rep("b", 512)
                bench_mark_parked()
                local st = hold_sig_128:wait(10000)
                assert(st == "ok" and #buf == 512)
            )lua",
            std::move(opts));
        if (sub.ok)
            ++lua_admitted;
        else
            any_failure = true;
    }
    if (!WaitUntil([&] { return park_count.load(std::memory_order_acquire) >= 128; }))
        FailClosedExit("storage_snapshot", "timed out waiting for 128 Lua tasks to park");
    std::this_thread::sleep_for(15ms);
    const StackPoolStats peak_sp = GetStackPoolStats();
    const auto ls_128 = PrintStorageSnapshot("lua_peak_128", 0, vm.get());
    if (ls_128.active_tasks != 128)
        any_failure = true;

    hold_sig_32->Notify();
    hold_sig_128->Notify();
    if (!WaitUntil([&] { return lua_done.load(std::memory_order_acquire) == lua_admitted; }))
        FailClosedExit("storage_snapshot", "timed out waiting for 128 Lua tasks to drain");
    std::this_thread::sleep_for(15ms);
    const StackPoolStats drained_sp = GetStackPoolStats();
    const auto ls_drained = PrintStorageSnapshot("lua_drained_0", 0, vm.get());
    if (ls_drained.active_tasks != 0 || lua_admitted != 128 || lua_failed.load(std::memory_order_acquire) != 0)
        any_failure = true;
    if (!vm->RunOnOwner([](LuaBindings& b) { (void)lua_gc(b.RawState(), LUA_GCCOLLECT, 0); }))
        any_failure = true;
    const auto ls_gc = PrintStorageSnapshot("lua_drained_gc", 0, vm.get());
    if (ls_gc.active_tasks != 0)
        any_failure = true;

    /* 同口径追加 128 条非 Lua 外部任务挂起与排空快照，验证外部侧零原生栈增量。 */
    ExternalWorkerPinToken pin{};
    if (AcquireExternalWorkerPin(worker0, pin) != ExternalWorkerPinStatus::Ok)
        FailClosedExit("storage_snapshot", "AcquireExternalWorkerPin failed");
    auto ext_gate = CoSignal::Create();
    std::atomic<int> ext_parked{0};
    std::atomic<int> ext_done{0};
    std::atomic<int> ext_failed{0};
    std::atomic<size_t> ext_active{0};

    struct ExtHoldCtx {
        CoSignal::SPtr gate;
        std::atomic<int>* parked;
        int step{0};

        ExternalAction Resume(const ExternalResumeInput& input)
        {
            if (step == 0) {
                step = 1;
                parked->fetch_add(1, std::memory_order_acq_rel);
                return ExternalAction::Wait(ExternalWaitSignal(gate));
            }
            if (input.reason == ExternalResumeReason::WaitCompleted)
                return ExternalAction::Complete();
            return ExternalAction::Fail("ext snapshot wait failed");
        }

        void Destroy(ExternalDestroyReason) noexcept {}
    };

    int ext_admitted = 0;
    for (int i = 0; i < 128; ++i) {
        ExternalTaskOptions opts{};
        opts.placement = ExternalPlacement::FixedWorker;
        opts.worker_pin = pin;
        opts.desc = "snap_ext_128";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            if (info.destroy_reason != ExternalDestroyReason::Completed)
                ext_failed.fetch_add(1, std::memory_order_acq_rel);
            ext_active.fetch_sub(1, std::memory_order_acq_rel);
            ext_done.fetch_add(1, std::memory_order_acq_rel);
        };
        ext_active.fetch_add(1, std::memory_order_acq_rel);
        const auto sub = SubmitExternalTask(opts, ExtHoldCtx{ext_gate, &ext_parked, 0});
        if (sub.ok) {
            ++ext_admitted;
        } else {
            ext_active.fetch_sub(1, std::memory_order_acq_rel);
            any_failure = true;
        }
    }
    if (!WaitUntil([&] { return ext_parked.load(std::memory_order_acquire) == ext_admitted && ext_admitted == 128; }))
        FailClosedExit("storage_snapshot", "timed out waiting for 128 external tasks to park");
    std::this_thread::sleep_for(15ms);
    const StackPoolStats ext_peak_sp = GetStackPoolStats();
    const size_t ext_active_peak = ext_active.load(std::memory_order_acquire);
    (void)PrintStorageSnapshot("ext_peak_128", ext_active_peak, vm.get());
    if (ext_active_peak != 128)
        any_failure = true;

    ext_gate->Notify();
    if (!WaitUntil([&] { return ext_done.load(std::memory_order_acquire) == ext_admitted; }))
        FailClosedExit("storage_snapshot", "timed out waiting for 128 external tasks to drain");
    if (ReleaseExternalWorkerPin(pin) != ExternalWorkerPinStatus::Ok)
        any_failure = true;
    if (!WaitUntil([&] { return GetExternalWorkerPinCount(worker0) == 1; }))
        FailClosedExit("storage_snapshot", "timed out waiting for external pin count to drop to 1");
    const size_t ext_active_drained = ext_active.load(std::memory_order_acquire);
    (void)PrintStorageSnapshot("ext_drained_0", ext_active_drained, vm.get());
    if (ext_active_drained != 0 || ext_failed.load(std::memory_order_acquire) != 0)
        any_failure = true;

    const bool zero_native_growth =
        (peak_sp.borrowed == base_sp.borrowed && peak_sp.pending == base_sp.pending
         && peak_sp.miss_total == base_sp.miss_total && ext_peak_sp.borrowed == base_sp.borrowed
         && ext_peak_sp.miss_total == base_sp.miss_total && drained_sp.borrowed == base_sp.borrowed);
    if (!zero_native_growth)
        any_failure = true;
    std::printf(
        "STORAGE_INVARIANT zero_native_stack_growth=%s (base_borrowed=%llu peak_lua_borrowed=%llu "
        "peak_ext_borrowed=%llu base_alloc=%llu peak_alloc=%llu)\n",
        zero_native_growth ? "PASS" : "FAIL",
        static_cast<unsigned long long>(base_sp.borrowed),
        static_cast<unsigned long long>(peak_sp.borrowed),
        static_cast<unsigned long long>(ext_peak_sp.borrowed),
        static_cast<unsigned long long>(base_sp.miss_total),
        static_cast<unsigned long long>(peak_sp.miss_total));

    const auto rep = vm->RequestShutdown(3000ms);
    std::printf(
        "STORAGE_VM_SHUTDOWN drained=%d vm_closed=%d pin_released=%d teardown_failed=%d\n",
        rep.drained ? 1 : 0,
        rep.vm_closed ? 1 : 0,
        rep.pin_released ? 1 : 0,
        rep.teardown_failed ? 1 : 0);
    if (!rep.drained || !rep.vm_closed || !rep.pin_released || rep.teardown_failed)
        any_failure = true;

    native_gate->Notify();
    if (!WaitUntil([&] { return native_done.load(std::memory_order_acquire) == kConstNative; }))
        FailClosedExit("storage_snapshot", "timed out waiting for constant native coroutines to exit");
    if (!WaitUntil([&] { return GetExternalWorkerPinCount(worker0) == 0; }))
        any_failure = true;
    g_bridge.park_counter = nullptr;
}

} // namespace

int main()
{
    const int64_t bench_begin_ns = NowNs();

    auto& cfg = *g_bbt_coroutine_config;
    cfg.m_cfg_static_thread_num = 2;
    cfg.m_cfg_processer_min_num = 2;
    cfg.m_cfg_processer_max_num = 2;
    cfg.m_cfg_static_coroutine = 0;
    cfg.m_cfg_stack_protect = false;
    cfg.m_cfg_worker_stall_warn_ms = 0;
    cfg.m_cfg_processer_auto_scale = false;
    g_scheduler->Start(bbt::co::SCHE_START_OPT_SCHE_THREAD);

    const auto workers = g_scheduler->GetWorkerProcesserIds();
    if (workers.size() != 2) {
        std::fprintf(stderr, "FATAL: expected 2 workers, got %zu\n", workers.size());
        return 1;
    }
    const detail::ProcesserId worker0 = workers[0];
    const detail::ProcesserId worker1 = workers[1];
    const std::thread::id tid0 = ProbeWorkerTid(worker0);
    const std::thread::id tid1 = ProbeWorkerTid(worker1);
    if (tid0 == std::thread::id{} || tid1 == std::thread::id{} || tid0 == tid1) {
        std::fprintf(stderr, "FATAL: failed to resolve two distinct worker OS thread IDs\n");
        return 1;
    }

    std::printf(
        "=== MIXED-LOAD BENCHMARK (Lua=%s, workers=[%d,%d], distinct_os_tids=%s) ===\n",
        LUA_RELEASE,
        static_cast<int>(worker0),
        static_cast<int>(worker1),
        (tid0 != tid1) ? "true" : "false");

    bool any_failure = false;
    std::vector<SummaryRow> rows;
    const ScenarioKind scenarios[] = {
        ScenarioKind::CppSolo,
        ScenarioKind::CppPlusCpp,
        ScenarioKind::CppPlusExt,
        ScenarioKind::CppPlusLua,
    };

    for (ScenarioKind sc : scenarios) {
        RunMutexBenchmark(sc, worker0, worker1, tid0, tid1, rows, any_failure);
        RunSignalBenchmark(sc, worker0, worker1, tid0, tid1, rows, any_failure);
        RunChanRoundtripBenchmark(sc, worker0, worker1, tid0, tid1, rows, any_failure);
        RunSelectBenchmark(sc, worker0, worker1, tid0, tid1, rows, any_failure);
    }

    std::printf(
        "| %-12s | %-14s | %-9s | Sub | Adm | Cmp | Fl | Drn | Ops | TimeMs | Ops/s      | P50_us  | P99_us   | "
        "MaxGapMs | W0Hits | W1Hits |\n",
        "Scenario",
        "Primitive",
        "Side");
    std::printf(
        "|--------------|----------------|-----------|-----|-----|-----|----|-----|-----|--------|------------|---------|"
        "----------|----------|--------|--------|\n");

    double worst_no_progress_ms = 0.0;
    uint64_t affinity_violations = 0;
    for (const auto& r : rows) {
        const bool is_fixed_contender =
            (r.side == "contender" && (r.scenario == "cpp_plus_ext" || r.scenario == "cpp_plus_lua"));
        const bool thread_sum_mismatch = (r.w0_hits + r.w1_hits + r.other_hits) != r.ops;
        const bool fixed_affinity_bad =
            is_fixed_contender && (r.w0_hits != r.ops || r.w1_hits != 0 || r.other_hits != 0);
        if (r.other_hits > 0 || thread_sum_mismatch || fixed_affinity_bad) {
            ++affinity_violations;
            any_failure = true;
            std::fprintf(
                stderr,
                "AFFINITY_VIOLATION scenario=%s primitive=%s side=%s ops=%llu w0=%llu w1=%llu other=%llu\n",
                r.scenario.c_str(),
                r.primitive.c_str(),
                r.side.c_str(),
                static_cast<unsigned long long>(r.ops),
                static_cast<unsigned long long>(r.w0_hits),
                static_cast<unsigned long long>(r.w1_hits),
                static_cast<unsigned long long>(r.other_hits));
        }
        if (r.failed > 0 || r.admitted != r.submitted || r.completed != r.submitted || r.drained != r.submitted
            || r.ops != r.expected_ops) {
            any_failure = true;
        }
        worst_no_progress_ms = std::max(worst_no_progress_ms, r.max_no_progress_ms);
        std::printf(
            "| %-12s | %-14s | %-9s | %3llu | %3llu | %3llu | %2llu | %3llu | %3llu | %6.1f | %10.1f | %7.1f | "
            "%8.1f | %8.2f | %6llu | %6llu |\n",
            r.scenario.c_str(),
            r.primitive.c_str(),
            r.side.c_str(),
            static_cast<unsigned long long>(r.submitted),
            static_cast<unsigned long long>(r.admitted),
            static_cast<unsigned long long>(r.completed),
            static_cast<unsigned long long>(r.failed),
            static_cast<unsigned long long>(r.drained),
            static_cast<unsigned long long>(r.ops),
            r.elapsed_ms,
            r.ops_per_sec,
            r.p50_us,
            r.p99_us,
            r.max_no_progress_ms,
            static_cast<unsigned long long>(r.w0_hits),
            static_cast<unsigned long long>(r.w1_hits));
    }

    RunStorageSnapshotSection(worker0, tid0, any_failure);

    const uint64_t cb_ex = g_bridge.callback_exceptions.load(std::memory_order_acquire);
    const uint64_t lua_slices = g_bridge.lua_resume_slices_checked.load(std::memory_order_acquire);
    const uint64_t lua_slice_bad = g_bridge.lua_resume_slice_affinity_violations.load(std::memory_order_acquire);
    if (cb_ex > 0 || lua_slice_bad > 0 || lua_slices == 0)
        any_failure = true;

    const double total_s = static_cast<double>(NowNs() - bench_begin_ns) / 1e9;
    std::printf(
        "\nBENCH_SUMMARY total_sec=%.2f any_failure=%s callback_exceptions=%llu affinity_violations=%llu "
        "lua_slices_checked=%llu lua_slice_affinity_violations=%llu worst_max_no_progress_ms=%.2f\n",
        total_s,
        any_failure ? "true" : "false",
        static_cast<unsigned long long>(cb_ex),
        static_cast<unsigned long long>(affinity_violations),
        static_cast<unsigned long long>(lua_slices),
        static_cast<unsigned long long>(lua_slice_bad),
        worst_no_progress_ms);

    return any_failure ? 1 : 0;
}
