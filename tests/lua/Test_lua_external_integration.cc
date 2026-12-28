/**
 * @file Test_lua_external_integration.cc
 * @brief 真实 C Lua 5.4.9 外部协程端到端集成验证（仅依赖公开头文件与 LuaCoroutineHost 适配层）。
 *
 * 各测试套件条目通过独立进程运行，以满足调度器单次初始化的进程寿命契约。
 */

#define BOOST_TEST_MAIN
#include <boost/test/included/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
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

/* 编译期不可复制、不可移动断言（R2-P1-01）：共享域只能通过 shared_ptr<LuaVmDomain> 完成。 */
static_assert(!std::is_copy_constructible_v<LuaVmDomain>, "LuaVmDomain must not be copy-constructible");
static_assert(!std::is_copy_assignable_v<LuaVmDomain>, "LuaVmDomain must not be copy-assignable");
static_assert(!std::is_move_constructible_v<LuaVmDomain>, "LuaVmDomain must not be move-constructible");
static_assert(!std::is_move_assignable_v<LuaVmDomain>, "LuaVmDomain must not be move-assignable");

namespace {

#if defined(__linux__)
inline thread_local bool tl_lua_oom_armed = false;
inline thread_local bool tl_lua_oom_fail_all = false;
inline thread_local int tl_lua_oom_fail_on = 0;
inline thread_local int tl_lua_oom_seen = 0;
inline thread_local int tl_lua_oom_hits = 0;

struct ScopedLuaHostOom {
    explicit ScopedLuaHostOom(int fail_on, bool fail_all = false) noexcept
    {
        tl_lua_oom_seen = 0;
        tl_lua_oom_fail_on = fail_on;
        tl_lua_oom_fail_all = fail_all;
        tl_lua_oom_hits = 0;
        tl_lua_oom_armed = true;
    }

    ~ScopedLuaHostOom() noexcept
    {
        tl_lua_oom_armed = false;
        tl_lua_oom_fail_all = false;
        tl_lua_oom_fail_on = 0;
    }

    int Hits() const noexcept { return tl_lua_oom_hits; }
};
#endif

struct OwnerGcProbeState {
    std::thread::id expected_tid{};
    std::atomic<int> gc_runs{0};
    std::atomic<int> bad_tid{0};
    std::atomic<int> bad_extraspace{0};
};

int LuaOwnerGcProbeCallback(lua_State* L)
{
    auto** ud = static_cast<OwnerGcProbeState**>(lua_touserdata(L, 1));
    try {
        if (ud && *ud) {
            OwnerGcProbeState* st = *ud;
            if (std::this_thread::get_id() != st->expected_tid)
                st->bad_tid.fetch_add(1, std::memory_order_relaxed);
            if (LuaVmDomain::VmSharedCore::GetCoreFromExtraSpace(L) == nullptr)
                st->bad_extraspace.fetch_add(1, std::memory_order_relaxed);
            st->gc_runs.fetch_add(1, std::memory_order_acq_rel);
        }
    } catch (...) {
    }
    return 0;
}

void InstallOwnerGcProbe(LuaBindings& b, OwnerGcProbeState* st)
{
    lua_State* L = b.RawState();
    auto** ud = static_cast<OwnerGcProbeState**>(lua_newuserdatauv(L, sizeof(OwnerGcProbeState*), 0));
    *ud = st;
    lua_newtable(L);
    lua_pushcfunction(L, &LuaOwnerGcProbeCallback);
    lua_setfield(L, -2, "__gc");
    lua_setmetatable(L, -2);
    lua_setglobal(L, "__owner_gc_probe");
}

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

std::pair<detail::ProcesserId, detail::ProcesserId> StartTwoFixedWorkers()
{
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
    BOOST_REQUIRE_EQUAL(workers.size(), 2u);
    return {workers[0], workers[1]};
}

/**
 * @brief 探测指定 Worker 对应的真实 OS 线程 ID，用于后续断言线程亲和与跨 Worker 执行。
 */
std::thread::id ProbeWorkerOsThreadId(detail::ProcesserId worker_id)
{
    ExternalWorkerPinToken pin{};
    BOOST_REQUIRE(AcquireExternalWorkerPin(worker_id, pin) == ExternalWorkerPinStatus::Ok);

    struct ProbeState {
        std::mutex mutex;
        std::condition_variable cv;
        bool done{false};
        std::thread::id tid{};
    };

    auto st = std::make_shared<ProbeState>();

    struct ProbeCtx {
        std::shared_ptr<ProbeState> state;

        ExternalAction Resume(const ExternalResumeInput&)
        {
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->tid = std::this_thread::get_id();
                state->done = true;
            }
            state->cv.notify_all();
            return ExternalAction::Complete();
        }

        void Destroy(ExternalDestroyReason) noexcept {}
    };

    ExternalTaskOptions opts{};
    opts.placement = ExternalPlacement::FixedWorker;
    opts.worker_pin = pin;
    opts.desc = "probe_worker_tid";

    const auto sub = SubmitExternalTask(opts, ProbeCtx{st});
    BOOST_REQUIRE(sub.ok);

    {
        std::unique_lock<std::mutex> lock(st->mutex);
        BOOST_REQUIRE(st->cv.wait_for(lock, 5000ms, [&] { return st->done; }));
    }

    BOOST_REQUIRE(ReleaseExternalWorkerPin(pin) == ExternalWorkerPinStatus::Ok);
    BOOST_REQUIRE(WaitUntil([&] { return GetExternalWorkerPinCount(worker_id) == 0; }));
    return st->tid;
}

struct CompletionCollector {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<ExternalCompletionInfo> items;

    void Record(const ExternalCompletionInfo& info)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            items.push_back(info);
        }
        cv.notify_all();
    }

    bool WaitCount(size_t expected, std::chrono::milliseconds budget = 5000ms)
    {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, budget, [&] { return items.size() >= expected; });
    }

    std::vector<ExternalCompletionInfo> Snapshot()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return items;
    }
};

/* C 回调函数均将 C++ 逻辑封装在 try/catch 内，绝不允许 C++ 异常穿越 Lua C 帧。 */
struct Mode1SharedState {
    std::atomic<int> in_cs{0};
    std::atomic<int> max_in_cs{0};
    std::atomic<int> cs_entries{0};
    std::atomic<int> lua_parked_ready{0};
    std::atomic<int> local_co_id_nonzero{0};
    std::atomic<int> callback_cpp_errors{0};

    std::mutex mu;
    std::set<std::thread::id> lua_callback_tids;
    std::vector<lua_Integer> lua_ids_recorded;
    std::string guard_resume_err;
    std::string guard_close_err;
    lua_Integer inner_co_result{0};
    std::string lua_runtime_version;
};

Mode1SharedState* g_mode1 = nullptr;

int LuaProbeLocalCoId(lua_State* L)
{
    lua_Integer local_id = 0;
    try {
        const auto id = GetLocalCoroutineId();
        local_id = static_cast<lua_Integer>(id);
        if (id != 0 && g_mode1 != nullptr)
            g_mode1->local_co_id_nonzero.fetch_add(1, std::memory_order_relaxed);
        if (g_mode1 != nullptr) {
            std::lock_guard<std::mutex> lock(g_mode1->mu);
            g_mode1->lua_callback_tids.insert(std::this_thread::get_id());
        }
    } catch (...) {
        if (g_mode1 != nullptr)
            g_mode1->callback_cpp_errors.fetch_add(1, std::memory_order_relaxed);
    }
    lua_pushinteger(L, local_id);
    return 1;
}

int LuaEnterCs(lua_State*)
{
    try {
        if (g_mode1 != nullptr) {
            const int cur = g_mode1->in_cs.fetch_add(1, std::memory_order_acq_rel) + 1;
            int prev_max = g_mode1->max_in_cs.load(std::memory_order_relaxed);
            while (cur > prev_max
                   && !g_mode1->max_in_cs.compare_exchange_weak(prev_max, cur, std::memory_order_relaxed)) {
            }
            g_mode1->cs_entries.fetch_add(1, std::memory_order_relaxed);
        }
    } catch (...) {
        if (g_mode1 != nullptr)
            g_mode1->callback_cpp_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

int LuaExitCs(lua_State*)
{
    try {
        if (g_mode1 != nullptr)
            g_mode1->in_cs.fetch_sub(1, std::memory_order_acq_rel);
    } catch (...) {
        if (g_mode1 != nullptr)
            g_mode1->callback_cpp_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

int LuaRecordId(lua_State* L)
{
    const lua_Integer id = lua_tointeger(L, 1);
    try {
        if (g_mode1 != nullptr) {
            std::lock_guard<std::mutex> lock(g_mode1->mu);
            g_mode1->lua_ids_recorded.push_back(id);
        }
    } catch (...) {
        if (g_mode1 != nullptr)
            g_mode1->callback_cpp_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

int LuaMarkParked(lua_State*)
{
    try {
        if (g_mode1 != nullptr)
            g_mode1->lua_parked_ready.fetch_add(1, std::memory_order_acq_rel);
    } catch (...) {
        if (g_mode1 != nullptr)
            g_mode1->callback_cpp_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

int LuaRecordGuardResult(lua_State* L)
{
    const char* resume_err = lua_tostring(L, 1);
    const char* close_err = lua_tostring(L, 2);
    const lua_Integer inner_val = lua_tointeger(L, 3);
    const char* ver = lua_tostring(L, 4);
    try {
        if (g_mode1 != nullptr) {
            std::lock_guard<std::mutex> lock(g_mode1->mu);
            g_mode1->guard_resume_err = resume_err ? resume_err : "";
            g_mode1->guard_close_err = close_err ? close_err : "";
            g_mode1->inner_co_result = inner_val;
            g_mode1->lua_runtime_version = ver ? ver : "";
        }
    } catch (...) {
        if (g_mode1 != nullptr)
            g_mode1->callback_cpp_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

struct Mode2SharedState {
    std::atomic<int> callback_cpp_errors{0};
    std::mutex mu;
    std::vector<int> lua_int_recv;
    std::vector<std::string> lua_str_recv;
    std::vector<std::string> drain_log;
    std::vector<std::string> select_log;
    std::vector<std::string> cancel_log;
    std::string writer_fail_status;
    std::string vm2_writer_fail_status;
};

Mode2SharedState* g_mode2 = nullptr;

int LuaRecordInt(lua_State* L)
{
    const int v = static_cast<int>(lua_tointeger(L, 1));
    try {
        if (g_mode2 != nullptr) {
            std::lock_guard<std::mutex> lock(g_mode2->mu);
            g_mode2->lua_int_recv.push_back(v);
        }
    } catch (...) {
        if (g_mode2 != nullptr)
            g_mode2->callback_cpp_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

int LuaRecordStr(lua_State* L)
{
    size_t len = 0;
    const char* s = lua_tolstring(L, 1, &len);
    try {
        if (g_mode2 != nullptr) {
            std::lock_guard<std::mutex> lock(g_mode2->mu);
            g_mode2->lua_str_recv.emplace_back(s ? s : "", s ? len : 0);
        }
    } catch (...) {
        if (g_mode2 != nullptr)
            g_mode2->callback_cpp_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

int LuaRecordDrain(lua_State* L)
{
    const char* s = lua_tostring(L, 1);
    try {
        if (g_mode2 != nullptr) {
            std::lock_guard<std::mutex> lock(g_mode2->mu);
            g_mode2->drain_log.emplace_back(s ? s : "");
        }
    } catch (...) {
        if (g_mode2 != nullptr)
            g_mode2->callback_cpp_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

int LuaRecordSelect(lua_State* L)
{
    const char* s = lua_tostring(L, 1);
    try {
        if (g_mode2 != nullptr) {
            std::lock_guard<std::mutex> lock(g_mode2->mu);
            g_mode2->select_log.emplace_back(s ? s : "");
        }
    } catch (...) {
        if (g_mode2 != nullptr)
            g_mode2->callback_cpp_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

int LuaRecordCancelEvent(lua_State* L)
{
    const char* s = lua_tostring(L, 1);
    try {
        if (g_mode2 != nullptr) {
            std::lock_guard<std::mutex> lock(g_mode2->mu);
            g_mode2->cancel_log.emplace_back(s ? s : "");
        }
    } catch (...) {
        if (g_mode2 != nullptr)
            g_mode2->callback_cpp_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

int LuaRecordWriterFailStatus(lua_State* L)
{
    const char* s = lua_tostring(L, 1);
    const int slot = static_cast<int>(lua_tointeger(L, 2));
    try {
        if (g_mode2 != nullptr) {
            std::lock_guard<std::mutex> lock(g_mode2->mu);
            if (slot == 1)
                g_mode2->writer_fail_status = s ? s : "";
            else
                g_mode2->vm2_writer_fail_status = s ? s : "";
        }
    } catch (...) {
        if (g_mode2 != nullptr)
            g_mode2->callback_cpp_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

struct Mode3SharedState {
    std::atomic<int> lock_held_flag{0};
    std::atomic<int> sig_waiting_flag{0};
    std::atomic<int> sel_waiting_flag{0};
    std::atomic<int> implicit_drop_started{0};
    std::atomic<int> close_pcall_observed{0};
    std::atomic<int> callback_cpp_errors{0};

    std::mutex mu;
    std::string unyieldable_yield_err;
    std::string unyieldable_mutex_err;
    std::string unyieldable_sig_err;
    std::string close_wait_err;
    std::string close_yield_err;
    std::string close_received_orig_err;
    std::string vm2_result;
};

Mode3SharedState* g_mode3 = nullptr;

int LuaRecordUnyieldable(lua_State* L)
{
    const char* e1 = lua_tostring(L, 1);
    const char* e2 = lua_tostring(L, 2);
    const char* e3 = lua_tostring(L, 3);
    try {
        if (g_mode3 != nullptr) {
            std::lock_guard<std::mutex> lock(g_mode3->mu);
            g_mode3->unyieldable_yield_err = e1 ? e1 : "";
            g_mode3->unyieldable_mutex_err = e2 ? e2 : "";
            g_mode3->unyieldable_sig_err = e3 ? e3 : "";
        }
    } catch (...) {
        if (g_mode3 != nullptr)
            g_mode3->callback_cpp_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

int LuaRecordCloseProbe(lua_State* L)
{
    const char* e_wait = lua_tostring(L, 1);
    const char* e_yield = lua_tostring(L, 2);
    try {
        if (g_mode3 != nullptr) {
            {
                std::lock_guard<std::mutex> lock(g_mode3->mu);
                g_mode3->close_wait_err = e_wait ? e_wait : "";
                g_mode3->close_yield_err = e_yield ? e_yield : "";
            }
            g_mode3->close_pcall_observed.fetch_add(1, std::memory_order_acq_rel);
        }
    } catch (...) {
        if (g_mode3 != nullptr)
            g_mode3->callback_cpp_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

int LuaMarkMode3Flag(lua_State* L)
{
    const int which = static_cast<int>(lua_tointeger(L, 1));
    try {
        if (g_mode3 != nullptr) {
            if (which == 1)
                g_mode3->lock_held_flag.fetch_add(1, std::memory_order_acq_rel);
            else if (which == 2)
                g_mode3->sig_waiting_flag.fetch_add(1, std::memory_order_acq_rel);
            else if (which == 3)
                g_mode3->sel_waiting_flag.fetch_add(1, std::memory_order_acq_rel);
            else if (which == 4)
                g_mode3->implicit_drop_started.fetch_add(1, std::memory_order_acq_rel);
        }
    } catch (...) {
        if (g_mode3 != nullptr)
            g_mode3->callback_cpp_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

int LuaRecordVm2Result(lua_State* L)
{
    const char* s = lua_tostring(L, 1);
    try {
        if (g_mode3 != nullptr) {
            std::lock_guard<std::mutex> lock(g_mode3->mu);
            g_mode3->vm2_result = s ? s : "";
        }
    } catch (...) {
        if (g_mode3 != nullptr)
            g_mode3->callback_cpp_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

int LuaRecordCloseOrigErr(lua_State* L)
{
    const char* s = lua_tostring(L, 1);
    try {
        if (g_mode3 != nullptr) {
            std::lock_guard<std::mutex> lock(g_mode3->mu);
            g_mode3->close_received_orig_err = s ? s : "";
        }
    } catch (...) {
        if (g_mode3 != nullptr)
            g_mode3->callback_cpp_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

struct CopyAndCallThrowingValidator {
    std::string reject_str;
    std::string throw_str;
    int throw_int{0};

    CopyAndCallThrowingValidator(std::string rej, std::string thr_s, int thr_i)
        : reject_str(std::move(rej))
        , throw_str(std::move(thr_s))
        , throw_int(thr_i)
    {
    }

    /* 若宿主在 Lua C 帧内误复制 validator，将立刻触发此异常以暴露缺陷。 */
    CopyAndCallThrowingValidator(const CopyAndCallThrowingValidator&)
    {
        throw std::runtime_error("validator_copy_ctor_boom");
    }

    CopyAndCallThrowingValidator(CopyAndCallThrowingValidator&&) noexcept = default;
    CopyAndCallThrowingValidator& operator=(const CopyAndCallThrowingValidator&) = delete;
    CopyAndCallThrowingValidator& operator=(CopyAndCallThrowingValidator&&) noexcept = default;

    bool operator()(const std::string& s, int int_val, bool is_str, std::string& err) const
    {
        if (is_str && s == throw_str)
            throw std::runtime_error("validator_call_boom");
        if (!is_str && throw_int != 0 && int_val == throw_int)
            throw std::runtime_error("validator_call_boom");
        if (is_str && s == reject_str) {
            err = "validator_copy_guard_reject";
            return false;
        }
        return true;
    }
};

} // namespace

#if defined(__linux__)
void* operator new(std::size_t n)
{
    if (tl_lua_oom_armed) {
        const int ordinal = ++tl_lua_oom_seen;
        if (tl_lua_oom_fail_all || (tl_lua_oom_fail_on > 0 && ordinal == tl_lua_oom_fail_on)) {
            if (!tl_lua_oom_fail_all)
                tl_lua_oom_armed = false;
            ++tl_lua_oom_hits;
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

namespace bbt::co::lua_host {
struct LuaVmDomainTestAccess {
    static std::shared_ptr<LuaVmDomain::VmSharedCore> Core(const std::shared_ptr<LuaVmDomain>& vm) noexcept
    {
        return vm ? vm->m_core : nullptr;
    }

    static bool SimulateSentinelExit(const std::shared_ptr<LuaVmDomain>& vm)
    {
        auto core = Core(vm);
        if (!core)
            return false;
        ExternalOneShotHandle h{};
        {
            std::lock_guard<std::mutex> lock(core->mutex);
            core->sentinel_alive.store(false, std::memory_order_release);
            h = core->teardown_wake_handle;
        }
        (void)h.Notify();
        return WaitUntil([&] { return core->sentinel_exited.load(std::memory_order_acquire); });
    }

    static void
    SetBeforePendingRegisterHook(const std::shared_ptr<LuaVmDomain>& vm, void (*fn)(void*) noexcept, void* ctx) noexcept
    {
        auto core = Core(vm);
        if (!core)
            return;
        core->test_before_pending_register_ctx.store(ctx, std::memory_order_release);
        core->test_before_pending_register_hook.store(fn, std::memory_order_release);
    }
};
} // namespace bbt::co::lua_host

BOOST_AUTO_TEST_SUITE(lua_external)

BOOST_AUTO_TEST_CASE(vm_mutex_signal)
{
    BOOST_REQUIRE_EQUAL(std::string(LUA_RELEASE), "Lua 5.4.9");
    BOOST_REQUIRE_EQUAL(LUA_VERSION_RELEASE_NUM, 50409);

    const auto [worker_a, worker_b] = StartTwoFixedWorkers();
    const std::thread::id tid_a = ProbeWorkerOsThreadId(worker_a);
    const std::thread::id tid_b = ProbeWorkerOsThreadId(worker_b);
    BOOST_REQUIRE(tid_a != tid_b);

    Mode1SharedState shared{};
    g_mode1 = &shared;

    auto shared_mutex = CoMutex::Create();
    auto sig_cpp_to_lua = CoSignal::Create();
    auto sig_lua_to_cpp = CoSignal::Create();
    auto sig_pre_notified = CoSignal::Create();
    auto sig_timeout = CoSignal::Create();
    auto sig_hold_gate = CoSignal::Create();
    auto ch_mt_probe = ChanInt1::Create();
    auto mtx_try_probe = CoMutex::Create();
    auto sig_mtx_owner_held = CoSignal::Create();
    auto sig_mtx_owner_release = CoSignal::Create();
    auto sig_mtx_cpp_held = CoSignal::Create();
    auto sig_mtx_cpp_release = CoSignal::Create();

    std::string init_err;
    auto vm = LuaVmDomain::Create(
        worker_a,
        LuaVmOptions{128, 0, 0},
        [&](LuaBindings& b) {
            b.SetMutex("shared_mutex", shared_mutex);
            b.SetSignal("sig_cpp_to_lua", sig_cpp_to_lua);
            b.SetSignal("sig_lua_to_cpp", sig_lua_to_cpp);
            b.SetSignal("sig_pre_notified", sig_pre_notified);
            b.SetSignal("sig_timeout", sig_timeout);
            b.SetSignal("sig_hold_gate", sig_hold_gate);
            b.SetChan("ch_mt_probe", ch_mt_probe);
            b.SetMutex("mtx_try_probe", mtx_try_probe);
            b.SetSignal("sig_mtx_owner_held", sig_mtx_owner_held);
            b.SetSignal("sig_mtx_owner_release", sig_mtx_owner_release);
            b.SetSignal("sig_mtx_cpp_held", sig_mtx_cpp_held);
            b.SetSignal("sig_mtx_cpp_release", sig_mtx_cpp_release);
            b.SetCFunction("probe_local_co_id", &LuaProbeLocalCoId);
            b.SetCFunction("enter_cs", &LuaEnterCs);
            b.SetCFunction("exit_cs", &LuaExitCs);
            b.SetCFunction("record_id", &LuaRecordId);
            b.SetCFunction("mark_parked", &LuaMarkParked);
            b.SetCFunction("record_guard_result", &LuaRecordGuardResult);
        },
        &init_err);
    BOOST_REQUIRE_MESSAGE(vm != nullptr, "LuaVmDomain::Create failed: " << init_err);
    BOOST_CHECK(vm->OwnerThreadId() == tid_a);

    std::mutex trace_mu;
    std::set<std::thread::id> observed_lua_tids;
    std::set<detail::CoroutineId> observed_lua_ids;
    vm->SetTraceThreadHook([&](detail::CoroutineId id, std::thread::id tid) {
        std::lock_guard<std::mutex> lock(trace_mu);
        observed_lua_tids.insert(tid);
        observed_lua_ids.insert(id);
    });

    /* 第一部分：4 条 Lua 协程（Worker A）与 4 条原生 C++ 协程（Worker B）跨挂起竞争同一 CoMutex。 */
    constexpr int kLuaContenders = 4;
    constexpr int kCppContenders = 4;
    constexpr int kRounds = 8;

    CompletionCollector mutex_lua_done;
    const std::string lua_mutex_script = R"lua(
        local my_id = bbt.id()
        assert(my_id ~= 0, "bbt.id must be non-zero")
        assert(probe_local_co_id() == 0, "GetLocalCoroutineId must be 0 in external slice")
        record_id(my_id)
        for round = 1, 8 do
            local st, lease = shared_mutex:lock()
            assert(st == "ok" and lease ~= nil and lease:valid(), "lock failed: " .. tostring(st))
            enter_cs()
            assert(bbt.id() == my_id, "bbt.id changed across lock")
            if round % 2 == 0 then
                bbt.yield()
            else
                local sst = bbt.sleep_ms(1)
                assert(sst == "ok", "sleep failed: " .. tostring(sst))
            end
            assert(bbt.id() == my_id, "bbt.id changed across yield")
            assert(probe_local_co_id() == 0, "GetLocalCoroutineId changed after yield")
            assert(lease:valid(), "lease unexpectedly invalid")
            exit_cs()
            local ust = lease:unlock()
            assert(ust == "ok", "unlock failed: " .. tostring(ust))
            assert(not lease:valid(), "lease still valid after unlock")
            assert(lease:unlock() == "already_released", "second unlock must return already_released")
        end
    )lua";

    std::set<detail::CoroutineId> spawned_ids;
    for (int i = 0; i < kLuaContenders; ++i) {
        LuaTaskOptions opts{};
        opts.name = "lua_mutex_" + std::to_string(i);
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            mutex_lua_done.Record(info);
        };
        const auto res = vm->Spawn(lua_mutex_script, std::move(opts));
        BOOST_REQUIRE_MESSAGE(res.ok, res.error);
        BOOST_CHECK_NE(res.id, BBT_COROUTINE_INVALID_COROUTINE_ID);
        spawned_ids.insert(res.id);
    }
    BOOST_CHECK_EQUAL(spawned_ids.size(), static_cast<size_t>(kLuaContenders));

    std::atomic<int> cpp_mutex_done{0};
    std::mutex cpp_tid_mu;
    std::set<std::thread::id> cpp_observed_tids;
    for (int i = 0; i < kCppContenders; ++i) {
        g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
            for (int r = 0; r < kRounds; ++r) {
                {
                    std::lock_guard<std::mutex> lock(cpp_tid_mu);
                    cpp_observed_tids.insert(std::this_thread::get_id());
                }
                shared_mutex->Lock();
                const int cur = shared.in_cs.fetch_add(1, std::memory_order_acq_rel) + 1;
                int prev_max = shared.max_in_cs.load(std::memory_order_relaxed);
                while (cur > prev_max
                       && !shared.max_in_cs.compare_exchange_weak(prev_max, cur, std::memory_order_relaxed)) {
                }
                shared.cs_entries.fetch_add(1, std::memory_order_relaxed);
                if (r % 2 == 0) {
                    bbtco_yield
                } else {
                    bbtco_sleep(1);
                }
                shared.in_cs.fetch_sub(1, std::memory_order_acq_rel);
                shared_mutex->UnLock();
            }
            cpp_mutex_done.fetch_add(1, std::memory_order_acq_rel);
        });
    }

    BOOST_REQUIRE(mutex_lua_done.WaitCount(kLuaContenders, 8000ms));
    BOOST_REQUIRE(WaitUntil([&] { return cpp_mutex_done.load(std::memory_order_acquire) == kCppContenders; }, 8000ms));

    for (const auto& info : mutex_lua_done.Snapshot()) {
        BOOST_CHECK_MESSAGE(
            info.destroy_reason == ExternalDestroyReason::Completed,
            "Lua mutex contender failed: " << info.error_message);
    }
    BOOST_CHECK_EQUAL(shared.max_in_cs.load(std::memory_order_acquire), 1);
    BOOST_CHECK_EQUAL(shared.cs_entries.load(std::memory_order_acquire), (kLuaContenders + kCppContenders) * kRounds);
    BOOST_CHECK_EQUAL(shared.local_co_id_nonzero.load(std::memory_order_acquire), 0);

    {
        std::lock_guard<std::mutex> lock(shared.mu);
        std::set<lua_Integer> unique_ids(shared.lua_ids_recorded.begin(), shared.lua_ids_recorded.end());
        BOOST_CHECK_EQUAL(unique_ids.size(), static_cast<size_t>(kLuaContenders));
        BOOST_CHECK(shared.lua_callback_tids.size() == 1 && *shared.lua_callback_tids.begin() == tid_a);
    }
    {
        std::lock_guard<std::mutex> lock(cpp_tid_mu);
        BOOST_CHECK_MESSAGE(cpp_observed_tids.count(tid_b) > 0, "Native C++ coroutines never ran on Worker B thread");
    }

    /* 第二部分：共享 CoSignal（C++->Lua 广播、Lua->C++ 广播、预通知、单等待者超时隔离）。 */
    CompletionCollector sig_c2l_done;
    for (int i = 0; i < 3; ++i) {
        LuaTaskOptions opts{};
        opts.name = "lua_sig_wait_" + std::to_string(i);
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            sig_c2l_done.Record(info);
        };
        const auto res = vm->Spawn(
            R"lua(
                local st = sig_cpp_to_lua:wait(3000)
                assert(st == "ok", "expected signal ok, got " .. tostring(st))
            )lua",
            std::move(opts));
        BOOST_REQUIRE(res.ok);
    }
    std::atomic<bool> cpp_broadcaster_done{false};
    g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
        bbtco_sleep(15);
        sig_cpp_to_lua->Notify();
        cpp_broadcaster_done.store(true, std::memory_order_release);
    });
    BOOST_REQUIRE(sig_c2l_done.WaitCount(3, 5000ms));
    BOOST_REQUIRE(WaitUntil([&] { return cpp_broadcaster_done.load(std::memory_order_acquire); }));
    for (const auto& info : sig_c2l_done.Snapshot())
        BOOST_CHECK_MESSAGE(info.destroy_reason == ExternalDestroyReason::Completed, info.error_message);

    std::atomic<int> cpp_sig_waiters_ready{0};
    std::atomic<int> cpp_sig_waiters_ok{0};
    for (int i = 0; i < 2; ++i) {
        g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
            cpp_sig_waiters_ready.fetch_add(1, std::memory_order_acq_rel);
            const auto st = sig_lua_to_cpp->Wait();
            if (st == WaitStatus::Completed)
                cpp_sig_waiters_ok.fetch_add(1, std::memory_order_acq_rel);
        });
    }
    BOOST_REQUIRE(WaitUntil([&] { return cpp_sig_waiters_ready.load(std::memory_order_acquire) == 2; }));
    std::this_thread::sleep_for(10ms);

    CompletionCollector sig_l2c_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_sig_notify";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            sig_l2c_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn("sig_lua_to_cpp:notify()", std::move(opts)).ok);
    }
    BOOST_REQUIRE(sig_l2c_done.WaitCount(1, 5000ms));
    BOOST_REQUIRE(WaitUntil([&] { return cpp_sig_waiters_ok.load(std::memory_order_acquire) == 2; }, 5000ms));

    sig_pre_notified->Notify();
    CompletionCollector sig_pre_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_sig_pre";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            sig_pre_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                local st = sig_pre_notified:wait(1000)
                                assert(st == "ok", "pre-notified signal must succeed, got " .. tostring(st))
                            )lua",
                            std::move(opts))
                          .ok);
    }
    BOOST_REQUIRE(sig_pre_done.WaitCount(1, 5000ms));
    BOOST_CHECK(sig_pre_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed);

    CompletionCollector sig_to_short;
    CompletionCollector sig_to_long;
    {
        LuaTaskOptions o1{};
        o1.name = "lua_sig_timeout_short";
        o1.on_complete = [&](const ExternalCompletionInfo& info) {
            sig_to_short.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                local st = sig_timeout:wait(25)
                                assert(st == "timeout", "expected timeout, got " .. tostring(st))
                            )lua",
                            std::move(o1))
                          .ok);

        LuaTaskOptions o2{};
        o2.name = "lua_sig_timeout_long";
        o2.on_complete = [&](const ExternalCompletionInfo& info) {
            sig_to_long.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                local st = sig_timeout:wait(3000)
                                assert(st == "ok", "surviving waiter expected ok, got " .. tostring(st))
                            )lua",
                            std::move(o2))
                          .ok);
    }
    BOOST_REQUIRE(sig_to_short.WaitCount(1, 5000ms));
    BOOST_CHECK_MESSAGE(
        sig_to_short.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        sig_to_short.Snapshot()[0].error_message);
    sig_timeout->Notify();
    BOOST_REQUIRE(sig_to_long.WaitCount(1, 5000ms));
    BOOST_CHECK_MESSAGE(
        sig_to_long.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        sig_to_long.Snapshot()[0].error_message);

    /* 第三部分：32 条 Lua 协程同时挂起期间原生栈池零增长，同时独立记录 Lua VM 分配统计。 */
    BOOST_REQUIRE(WaitUntil([&] { return GetStackPoolStats().borrowed == 0; }));
    const StackPoolStats stack_before = GetStackPoolStats();

    constexpr int kSuspendedLuaCount = 32;
    CompletionCollector hold_done;
    for (int i = 0; i < kSuspendedLuaCount; ++i) {
        LuaTaskOptions opts{};
        opts.name = "lua_hold_" + std::to_string(i);
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            hold_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                local payload = string.rep("x", 256)
                                mark_parked()
                                local st = sig_hold_gate:wait(5000)
                                assert(st == "ok" and #payload == 256)
                            )lua",
                            std::move(opts))
                          .ok);
    }

    BOOST_REQUIRE(
        WaitUntil([&] { return shared.lua_parked_ready.load(std::memory_order_acquire) == kSuspendedLuaCount; }));
    std::this_thread::sleep_for(15ms);

    const StackPoolStats stack_during = GetStackPoolStats();
    const LuaVmStatsSnapshot lua_during = vm->Stats(true);

    BOOST_CHECK_EQUAL(stack_during.borrowed, stack_before.borrowed);
    BOOST_CHECK_EQUAL(stack_during.pending, stack_before.pending);
    BOOST_CHECK_EQUAL(stack_during.live, stack_before.live);
    BOOST_CHECK_EQUAL(stack_during.miss_total, stack_before.miss_total);

    BOOST_CHECK_EQUAL(lua_during.active_tasks, static_cast<size_t>(kSuspendedLuaCount));
    BOOST_CHECK_GT(lua_during.lua_alloc_bytes, 0u);
    BOOST_CHECK_GE(lua_during.lua_peak_bytes, lua_during.lua_alloc_bytes);
    BOOST_CHECK_GT(lua_during.lua_gc_bytes, 0u);

    sig_hold_gate->Notify();
    BOOST_REQUIRE(hold_done.WaitCount(kSuspendedLuaCount, 5000ms));
    for (const auto& info : hold_done.Snapshot())
        BOOST_CHECK_MESSAGE(info.destroy_reason == ExternalDestroyReason::Completed, info.error_message);

    /* 第四部分：受管协程的 coroutine.resume/close 拦截与非受控 coroutine.yield 拒绝。 */
    CompletionCollector guard_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_guard_check";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            guard_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                assert(debug == nil, "debug library must be omitted from sandboxed VM")
                                assert(io == nil, "io library must be omitted from sandboxed VM")
                                assert(os == nil, "os library must be omitted from sandboxed VM")
                                local me = coroutine.running()
                                local ok1, err1 = pcall(coroutine.resume, me)
                                assert(not ok1, "resume on managed coroutine must fail")
                                local ok2, err2 = pcall(coroutine.close, me)
                                assert(not ok2, "close on managed coroutine must fail")
                                local inner = coroutine.create(function() return 99 end)
                                local ok3, val3 = coroutine.resume(inner)
                                assert(ok3 and val3 == 99, "unmanaged inner coroutine must still work")
                                record_guard_result(tostring(err1), tostring(err2), val3, _VERSION)
                            )lua",
                            std::move(opts))
                          .ok);
    }
    BOOST_REQUIRE(guard_done.WaitCount(1, 5000ms));
    BOOST_CHECK_MESSAGE(
        guard_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        guard_done.Snapshot()[0].error_message);

    {
        std::lock_guard<std::mutex> lock(shared.mu);
        BOOST_CHECK(
            shared.guard_resume_err.find("cannot call coroutine.resume on scheduler-managed") != std::string::npos);
        BOOST_CHECK(
            shared.guard_close_err.find("cannot call coroutine.close on scheduler-managed") != std::string::npos);
        BOOST_CHECK_EQUAL(shared.inner_co_result, 99);
        BOOST_CHECK_EQUAL(shared.lua_runtime_version, "Lua 5.4");
    }

    CompletionCollector bogus_yield_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_uncontrolled_yield";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            bogus_yield_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(R"lua(coroutine.yield("bogus"))lua", std::move(opts)).ok);
    }
    BOOST_REQUIRE(bogus_yield_done.WaitCount(1, 5000ms));
    const auto bogus_info = bogus_yield_done.Snapshot()[0];
    BOOST_CHECK(bogus_info.destroy_reason == ExternalDestroyReason::Failed);
    BOOST_CHECK(bogus_info.error_message.find("uncontrolled Lua coroutine.yield rejected") != std::string::npos);

    /* 第五部分：受保护元表防篡改（禁止脚本获取或调用 __gc），以及关闭后 C++ 共享对象保持有效。 */
    CompletionCollector mt_guard_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_metatable_protection";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            mt_guard_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                assert(getmetatable(ch_mt_probe) == "protected")
                                assert(getmetatable(shared_mutex) == "protected")
                                assert(getmetatable(sig_cpp_to_lua) == "protected")
                                assert(not pcall(setmetatable, ch_mt_probe, {}))
                                assert(not pcall(setmetatable, shared_mutex, {}))
                                assert(not pcall(setmetatable, sig_cpp_to_lua, {}))

                                local st, lease = mtx_try_probe:try_lock()
                                assert(st == "ok" and lease ~= nil and lease:valid())
                                assert(getmetatable(lease) == "protected")
                                assert(not pcall(setmetatable, lease, {}))

                                local ok_gc_ch = pcall(function() return getmetatable(ch_mt_probe).__gc(ch_mt_probe) end)
                                local ok_gc_mtx = pcall(function() return getmetatable(shared_mutex).__gc(shared_mutex) end)
                                local ok_gc_sig = pcall(function() return getmetatable(sig_cpp_to_lua).__gc(sig_cpp_to_lua) end)
                                assert(not ok_gc_ch and not ok_gc_mtx and not ok_gc_sig)

                                assert(lease:unlock() == "ok")
                                collectgarbage("collect")
                            )lua",
                            std::move(opts))
                          .ok);
    }
    BOOST_REQUIRE(mt_guard_done.WaitCount(1, 5000ms));
    BOOST_CHECK_MESSAGE(
        mt_guard_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        mt_guard_done.Snapshot()[0].error_message);

    /* 第六部分：真实 Lua 互斥锁立即尝试、重入拒绝、跨协程错误解锁与限时加锁。 */
    CompletionCollector lua_mtx_owner_done;
    CompletionCollector lua_mtx_peer_done;
    {
        LuaTaskOptions o1{};
        o1.name = "lua_mtx_try_owner";
        o1.on_complete = [&](const ExternalCompletionInfo& info) {
            lua_mtx_owner_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                local st1, lease = mtx_try_probe:try_lock()
                                assert(st1 == "ok" and lease ~= nil and lease:valid())

                                local st_re1, l_re1 = mtx_try_probe:try_lock()
                                assert(st_re1 == "reentry" and l_re1 == nil)

                                local st_re2, l_re2 = mtx_try_probe:lock()
                                assert(st_re2 == "failed" and l_re2 == nil)

                                g_shared_lease = lease
                                sig_mtx_owner_held:notify()
                                assert(sig_mtx_owner_release:wait(3000) == "ok")
                                assert(lease:valid())
                                assert(lease:unlock() == "ok")
                                g_shared_lease = nil
                            )lua",
                            std::move(o1))
                          .ok);

        LuaTaskOptions o2{};
        o2.name = "lua_mtx_try_peer";
        o2.on_complete = [&](const ExternalCompletionInfo& info) {
            lua_mtx_peer_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                assert(sig_mtx_owner_held:wait(3000) == "ok")
                                local st_busy1, l_b1 = mtx_try_probe:try_lock()
                                assert(st_busy1 == "busy" and l_b1 == nil)

                                assert(g_shared_lease ~= nil)
                                assert(g_shared_lease:unlock() == "wrong_coroutine")

                                local st_busy2, l_b2 = mtx_try_probe:try_lock()
                                assert(st_busy2 == "busy" and l_b2 == nil)
                                sig_mtx_owner_release:notify()
                            )lua",
                            std::move(o2))
                          .ok);
    }
    BOOST_REQUIRE(lua_mtx_owner_done.WaitCount(1, 5000ms));
    BOOST_REQUIRE(lua_mtx_peer_done.WaitCount(1, 5000ms));
    BOOST_CHECK_MESSAGE(
        lua_mtx_owner_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        lua_mtx_owner_done.Snapshot()[0].error_message);
    BOOST_CHECK_MESSAGE(
        lua_mtx_peer_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        lua_mtx_peer_done.Snapshot()[0].error_message);

    /* C++ 协程持锁时验证 Lua try_lock 返回 busy、try_lock_for 超时与期限前释放后获锁。 */
    std::atomic<bool> cpp_timed_holder_done{false};
    g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
        mtx_try_probe->Lock();
        sig_mtx_cpp_held->Notify();
        (void)sig_mtx_cpp_release->Wait();
        bbtco_sleep(20);
        mtx_try_probe->UnLock();
        cpp_timed_holder_done.store(true, std::memory_order_release);
    });

    CompletionCollector lua_mtx_timed_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_mtx_try_lock_for";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            lua_mtx_timed_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                assert(sig_mtx_cpp_held:wait(3000) == "ok")
                                local st_busy, l_b = mtx_try_probe:try_lock()
                                assert(st_busy == "busy" and l_b == nil)

                                local st_to, l_to = mtx_try_probe:try_lock_for(25)
                                assert(st_to == "timeout" and l_to == nil)

                                sig_mtx_cpp_release:notify()
                                local st_ok, l_ok = mtx_try_probe:try_lock_for(2000)
                                assert(st_ok == "ok" and l_ok ~= nil and l_ok:valid())
                                assert(l_ok:unlock() == "ok")
                            )lua",
                            std::move(opts))
                          .ok);
    }
    BOOST_REQUIRE(lua_mtx_timed_done.WaitCount(1, 5000ms));
    BOOST_REQUIRE(WaitUntil([&] { return cpp_timed_holder_done.load(std::memory_order_acquire); }));
    BOOST_CHECK_MESSAGE(
        lua_mtx_timed_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        lua_mtx_timed_done.Snapshot()[0].error_message);

    /* 第七部分：Worker 线程同步阻塞防护（外部切片 Create 同核拒绝、异核 RunOnOwner 与 WaitClosed 拒绝）。 */
    {
        struct WorkerGuardResult {
            bool ext_create_null{false};
            std::string ext_create_err;
            bool owner_inline_run_ok{false};
            bool cross_worker_run_on_owner{true};
            bool cross_worker_wait_closed{true};
        };

        auto guard_res = std::make_shared<WorkerGuardResult>();
        CompletionCollector ext_create_done;
        {
            struct CreateFromExtCtx {
                detail::ProcesserId worker_a;
                std::shared_ptr<LuaVmDomain> vm_ref;
                std::shared_ptr<WorkerGuardResult> out;

                ExternalAction Resume(const ExternalResumeInput&)
                {
                    std::string err;
                    auto created = LuaVmDomain::Create(worker_a, {}, nullptr, &err);
                    out->ext_create_null = (created == nullptr);
                    out->ext_create_err = std::move(err);
                    out->owner_inline_run_ok = vm_ref->RunOnOwner([](LuaBindings& b) { b.SetInt("inline_ok", 1); });
                    return ExternalAction::Complete();
                }

                void Destroy(ExternalDestroyReason) noexcept {}
            };

            ExternalTaskOptions opts{};
            opts.placement = ExternalPlacement::FixedWorker;
            opts.worker_pin = vm->WorkerPin();
            opts.desc = "lua_create_from_ext_guard";
            opts.on_complete = [&](const ExternalCompletionInfo& info) {
                ext_create_done.Record(info);
            };
            BOOST_REQUIRE(SubmitExternalTask(opts, CreateFromExtCtx{worker_a, vm, guard_res}).ok);
        }
        BOOST_REQUIRE(ext_create_done.WaitCount(1, 5000ms));
        BOOST_CHECK(guard_res->ext_create_null);
        BOOST_CHECK(guard_res->ext_create_err.find("scheduler worker thread") != std::string::npos);
        BOOST_CHECK(guard_res->owner_inline_run_ok);

        std::atomic<bool> worker_b_guard_done{false};
        std::atomic<bool> native_create_null{false};
        std::string native_create_err;
        g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
            std::string err;
            auto created = LuaVmDomain::Create(worker_b, {}, nullptr, &err);
            native_create_null.store(created == nullptr, std::memory_order_release);
            native_create_err = std::move(err);
            guard_res->cross_worker_run_on_owner = vm->RunOnOwner([](LuaBindings&) {});
            guard_res->cross_worker_wait_closed = vm->WaitClosed(50ms);
            worker_b_guard_done.store(true, std::memory_order_release);
        });
        BOOST_REQUIRE(WaitUntil([&] { return worker_b_guard_done.load(std::memory_order_acquire); }));
        BOOST_CHECK(native_create_null.load(std::memory_order_acquire));
        BOOST_CHECK(native_create_err.find("scheduler worker thread") != std::string::npos);
        BOOST_CHECK(!guard_res->cross_worker_run_on_owner);
        BOOST_CHECK(!guard_res->cross_worker_wait_closed);
    }

    /* 全部 Lua Resume 切片均严格落在 Worker A 所属 OS 线程。 */
    {
        std::lock_guard<std::mutex> lock(trace_mu);
        BOOST_CHECK_EQUAL(observed_lua_tids.size(), 1u);
        BOOST_CHECK(*observed_lua_tids.begin() == tid_a);
    }

    const auto report = vm->RequestShutdown(3000ms);
    BOOST_CHECK(report.drained);
    BOOST_CHECK_EQUAL(report.pending_tasks, 0u);
    BOOST_CHECK(report.vm_closed);
    BOOST_CHECK(report.pin_released);
    BOOST_CHECK(!report.teardown_failed);
    BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == 0; }));
    BOOST_CHECK_EQUAL(shared.callback_cpp_errors.load(std::memory_order_acquire), 0);

    /* VM 关闭后，被 Lua 持有过的共享 C++ 同步对象仍完全有效且可正常操作。 */
    {
        BOOST_CHECK_EQUAL(ch_mt_probe->TryWrite(909), 0);
        int out_v = 0;
        BOOST_CHECK_EQUAL(ch_mt_probe->TryRead(out_v), 0);
        BOOST_CHECK_EQUAL(out_v, 909);

        std::atomic<bool> post_shutdown_cpp_ok{false};
        g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
            shared_mutex->Lock();
            shared_mutex->UnLock();
            mtx_try_probe->Lock();
            mtx_try_probe->UnLock();
            sig_cpp_to_lua->Notify();
            post_shutdown_cpp_ok.store(true, std::memory_order_release);
        });
        BOOST_REQUIRE(WaitUntil([&] { return post_shutdown_cpp_ok.load(std::memory_order_acquire); }));
    }
    g_mode1 = nullptr;
}

BOOST_AUTO_TEST_CASE(chan_select_interop)
{
    const auto [worker_a, worker_b] = StartTwoFixedWorkers();
    const std::thread::id tid_a = ProbeWorkerOsThreadId(worker_a);
    const std::thread::id tid_b = ProbeWorkerOsThreadId(worker_b);
    BOOST_REQUIRE(tid_a != tid_b);

    Mode2SharedState shared{};
    g_mode2 = &shared;

    auto ch_int0 = ChanInt0::Create();
    auto ch_str0 = ChanStr0::Create();
    auto ch_int1 = ChanInt1::Create();
    auto ch_str64 = ChanStr64::Create();
    auto ch_drain = ChanStr64::Create();

    auto sel_int0 = ChanInt0::Create();
    auto sel_int1 = ChanInt1::Create();
    auto sel_str64 = ChanStr64::Create();
    auto sel_str0 = ChanStr0::Create();
    auto sel_closed = ChanInt1::Create();
    sel_closed->Close();
    auto sel_l2l_int0 = ChanInt0::Create();

    auto ch_receipt_int0 = ChanInt0::Create();
    auto ch_receipt_str0 = ChanStr0::Create();
    auto ch_receipt_str64 = ChanStr64::Create();
    auto ch_throw_int64 = ChanInt64::Create();
    auto ch_sym_str0 = ChanStr0::Create();
    auto ch_sym_vm2_str0 = ChanStr0::Create();
    auto ch_tw_zero = ChanInt0::Create();
    auto ch_tw_buf1 = ChanInt1::Create();
    auto ch_tw_closed = ChanInt1::Create();
    ch_tw_closed->Close();
    auto ch_timed_r = ChanInt0::Create();
    auto ch_timed_w = ChanInt0::Create();
    auto ch_timed_buf1 = ChanInt1::Create();
    auto ch_cancel_r = ChanInt0::Create();
    auto ch_cancel_w = ChanInt0::Create();

    std::string init_err;
    auto vm = LuaVmDomain::Create(
        worker_a,
        LuaVmOptions{128, 0, 0},
        [&](LuaBindings& b) {
            b.SetChan("ch_int0", ch_int0);
            b.SetChan("ch_str0", ch_str0);
            b.SetChan("ch_int1", ch_int1);
            b.SetChan("ch_str64", ch_str64);
            b.SetChan("ch_drain", ch_drain);
            b.SetChan("sel_int0", sel_int0);
            b.SetChan("sel_int1", sel_int1);
            b.SetChan("sel_str64", sel_str64);
            b.SetChan("sel_str0", sel_str0);
            b.SetChan("sel_closed", sel_closed);
            b.SetChan("sel_l2l_int0", sel_l2l_int0);
            b.SetChan("ch_receipt_int0", ch_receipt_int0);
            b.SetChan("ch_receipt_str0", ch_receipt_str0);
            b.SetChan("ch_receipt_str64", ch_receipt_str64);
            b.SetChan("ch_throw_int64", ch_throw_int64);
            b.SetChan("ch_sym_str0", ch_sym_str0);
            b.SetChan("ch_sym_vm2_str0", ch_sym_vm2_str0);
            b.SetChan("ch_tw_zero", ch_tw_zero);
            b.SetChan("ch_tw_buf1", ch_tw_buf1);
            b.SetChan("ch_tw_closed", ch_tw_closed);
            b.SetChan("ch_timed_r", ch_timed_r);
            b.SetChan("ch_timed_w", ch_timed_w);
            b.SetChan("ch_timed_buf1", ch_timed_buf1);
            b.SetChan("ch_cancel_r", ch_cancel_r);
            b.SetChan("ch_cancel_w", ch_cancel_w);
            b.SetCFunction("record_int", &LuaRecordInt);
            b.SetCFunction("record_str", &LuaRecordStr);
            b.SetCFunction("record_drain", &LuaRecordDrain);
            b.SetCFunction("record_select", &LuaRecordSelect);
            b.SetCFunction("record_cancel_event", &LuaRecordCancelEvent);
            b.SetCFunction("record_writer_fail", &LuaRecordWriterFailStatus);
        },
        &init_err);
    BOOST_REQUIRE_MESSAGE(vm != nullptr, init_err);

    /* 第一部分：四类通道双向跨 Worker 角色互换收发，校验零代理与严格序。 */
    constexpr int kSeqCount = 16;

    auto verify_int_channel = [&](const char* lua_global, const auto& ch_ptr, bool is_zero_buf) {
        std::vector<int> cpp_got;
        std::atomic<bool> cpp_done{false};
        CompletionCollector lua_done;

        g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
            for (int i = 0; i < kSeqCount; ++i) {
                int v = -1;
                BOOST_CHECK_EQUAL(ch_ptr->Read(v), 0);
                if (is_zero_buf)
                    BOOST_CHECK_EQUAL(ch_ptr->Stats().buffered, 0u);
                cpp_got.push_back(v);
            }
            cpp_done.store(true, std::memory_order_release);
        });

        LuaTaskOptions wopts{};
        wopts.name = std::string("lua_write_") + lua_global;
        wopts.on_complete = [&](const ExternalCompletionInfo& info) {
            lua_done.Record(info);
        };
        const std::string wscript = std::string("for i = 0, 15 do local st = ") + lua_global
                                    + ":write(i); assert(st == 'ok', 'write failed: ' .. tostring(st)) end";
        BOOST_REQUIRE(vm->Spawn(wscript, std::move(wopts)).ok);

        BOOST_REQUIRE(lua_done.WaitCount(1, 5000ms));
        BOOST_REQUIRE(WaitUntil([&] { return cpp_done.load(std::memory_order_acquire); }));
        BOOST_CHECK_MESSAGE(
            lua_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
            lua_done.Snapshot()[0].error_message);
        BOOST_REQUIRE_EQUAL(cpp_got.size(), static_cast<size_t>(kSeqCount));
        for (int i = 0; i < kSeqCount; ++i)
            BOOST_CHECK_EQUAL(cpp_got[static_cast<size_t>(i)], i);

        {
            std::lock_guard<std::mutex> lock(shared.mu);
            shared.lua_int_recv.clear();
        }
        CompletionCollector lua_rdone;
        std::atomic<bool> cpp_wdone{false};
        LuaTaskOptions ropts{};
        ropts.name = std::string("lua_read_") + lua_global;
        ropts.on_complete = [&](const ExternalCompletionInfo& info) {
            lua_rdone.Record(info);
        };
        const std::string rscript = std::string("for i = 0, 15 do local st, v = ") + lua_global
                                    + ":read(); assert(st == 'ok', 'read failed: ' .. tostring(st)); record_int(v) end";
        BOOST_REQUIRE(vm->Spawn(rscript, std::move(ropts)).ok);

        g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
            for (int i = 0; i < kSeqCount; ++i) {
                BOOST_CHECK_EQUAL(ch_ptr->Write(100 + i), 0);
                if (is_zero_buf)
                    BOOST_CHECK_EQUAL(ch_ptr->Stats().buffered, 0u);
            }
            cpp_wdone.store(true, std::memory_order_release);
        });

        BOOST_REQUIRE(lua_rdone.WaitCount(1, 5000ms));
        BOOST_REQUIRE(WaitUntil([&] { return cpp_wdone.load(std::memory_order_acquire); }));
        BOOST_CHECK_MESSAGE(
            lua_rdone.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
            lua_rdone.Snapshot()[0].error_message);
        std::lock_guard<std::mutex> lock(shared.mu);
        BOOST_REQUIRE_EQUAL(shared.lua_int_recv.size(), static_cast<size_t>(kSeqCount));
        for (int i = 0; i < kSeqCount; ++i)
            BOOST_CHECK_EQUAL(shared.lua_int_recv[static_cast<size_t>(i)], 100 + i);
    };

    auto verify_str_channel = [&](const char* lua_global, const auto& ch_ptr, bool is_zero_buf) {
        std::vector<std::string> cpp_got;
        std::atomic<bool> cpp_done{false};
        CompletionCollector lua_done;

        g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
            for (int i = 0; i < kSeqCount; ++i) {
                std::string s;
                BOOST_CHECK_EQUAL(ch_ptr->Read(s), 0);
                if (is_zero_buf)
                    BOOST_CHECK_EQUAL(ch_ptr->Stats().buffered, 0u);
                cpp_got.push_back(std::move(s));
            }
            cpp_done.store(true, std::memory_order_release);
        });

        LuaTaskOptions wopts{};
        wopts.name = std::string("lua_write_") + lua_global;
        wopts.on_complete = [&](const ExternalCompletionInfo& info) {
            lua_done.Record(info);
        };
        const std::string wscript = std::string("for i = 0, 15 do local st = ") + lua_global
                                    + ":write('l2c-' .. tostring(i)); assert(st == 'ok') end";
        BOOST_REQUIRE(vm->Spawn(wscript, std::move(wopts)).ok);

        BOOST_REQUIRE(lua_done.WaitCount(1, 5000ms));
        BOOST_REQUIRE(WaitUntil([&] { return cpp_done.load(std::memory_order_acquire); }));
        BOOST_CHECK_MESSAGE(
            lua_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
            lua_done.Snapshot()[0].error_message);
        BOOST_REQUIRE_EQUAL(cpp_got.size(), static_cast<size_t>(kSeqCount));
        for (int i = 0; i < kSeqCount; ++i)
            BOOST_CHECK_EQUAL(cpp_got[static_cast<size_t>(i)], "l2c-" + std::to_string(i));

        {
            std::lock_guard<std::mutex> lock(shared.mu);
            shared.lua_str_recv.clear();
        }
        CompletionCollector lua_rdone;
        std::atomic<bool> cpp_wdone{false};
        LuaTaskOptions ropts{};
        ropts.name = std::string("lua_read_") + lua_global;
        ropts.on_complete = [&](const ExternalCompletionInfo& info) {
            lua_rdone.Record(info);
        };
        const std::string rscript = std::string("for i = 0, 15 do local st, v = ") + lua_global
                                    + ":read(); assert(st == 'ok'); record_str(v) end";
        BOOST_REQUIRE(vm->Spawn(rscript, std::move(ropts)).ok);

        g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
            for (int i = 0; i < kSeqCount; ++i) {
                BOOST_CHECK_EQUAL(ch_ptr->Write("c2l-" + std::to_string(i)), 0);
                if (is_zero_buf)
                    BOOST_CHECK_EQUAL(ch_ptr->Stats().buffered, 0u);
            }
            cpp_wdone.store(true, std::memory_order_release);
        });

        BOOST_REQUIRE(lua_rdone.WaitCount(1, 5000ms));
        BOOST_REQUIRE(WaitUntil([&] { return cpp_wdone.load(std::memory_order_acquire); }));
        BOOST_CHECK_MESSAGE(
            lua_rdone.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
            lua_rdone.Snapshot()[0].error_message);
        std::lock_guard<std::mutex> lock(shared.mu);
        BOOST_REQUIRE_EQUAL(shared.lua_str_recv.size(), static_cast<size_t>(kSeqCount));
        for (int i = 0; i < kSeqCount; ++i)
            BOOST_CHECK_EQUAL(shared.lua_str_recv[static_cast<size_t>(i)], "c2l-" + std::to_string(i));
    };

    verify_int_channel("ch_int0", ch_int0, true);
    verify_str_channel("ch_str0", ch_str0, true);
    verify_int_channel("ch_int1", ch_int1, false);
    verify_str_channel("ch_str64", ch_str64, false);

    /* 缓冲 FIFO 与关闭排空语义：try_read 遇关闭立即返回 closed，阻塞 read 按序排空残留后返回 closed。 */
    BOOST_CHECK_EQUAL(ch_drain->TryWrite("d0"), 0);
    BOOST_CHECK_EQUAL(ch_drain->TryWrite("d1"), 0);
    BOOST_CHECK_EQUAL(ch_drain->TryWrite("d2"), 0);
    ch_drain->Close();

    CompletionCollector drain_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_close_drain";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            drain_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                assert(ch_drain:is_closed())
                                local ts, tv = ch_drain:try_read()
                                assert(ts == "closed" and tv == nil, "try_read on closed must not drain: " .. tostring(ts))
                                record_drain("try:" .. ts)
                                while true do
                                    local st, val = ch_drain:read()
                                    if st == "closed" then
                                        record_drain("read:closed")
                                        break
                                    end
                                    assert(st == "ok", "unexpected drain status: " .. tostring(st))
                                    record_drain("read:" .. val)
                                end
                            )lua",
                            std::move(opts))
                          .ok);
    }
    BOOST_REQUIRE(drain_done.WaitCount(1, 5000ms));
    BOOST_CHECK_MESSAGE(
        drain_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        drain_done.Snapshot()[0].error_message);
    {
        std::lock_guard<std::mutex> lock(shared.mu);
        const std::vector<std::string> expected{"try:closed", "read:d0", "read:d1", "read:d2", "read:closed"};
        BOOST_CHECK_EQUAL_COLLECTIONS(
            shared.drain_log.begin(), shared.drain_log.end(), expected.begin(), expected.end());
    }

    /* 第二部分：混合 bbt.select（对普通 C++ 读写、双向 C++ CoSelect、Lua select 对 Lua select、关闭/默认/超时）。 */
    CompletionCollector sel_normal_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_select_vs_cpp_normal";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            sel_normal_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                local r0 = bbt.select({
                                    cases = {
                                        { op = "read", chan = sel_int0 },
                                        { op = "read", chan = sel_int1 },
                                        { op = "read", chan = sel_str64 },
                                    },
                                })
                                assert(r0.status == "selected" and r0.index == 0 and not r0.closed and r0.has_value and r0.value == 4201)
                                record_select("norm_r0:" .. tostring(r0.index) .. ":" .. tostring(r0.value))

                                local r2 = bbt.select({
                                    cases = {
                                        { op = "read", chan = sel_int0 },
                                        { op = "read", chan = sel_int1 },
                                        { op = "read", chan = sel_str64 },
                                    },
                                })
                                assert(r2.status == "selected" and r2.index == 2 and not r2.closed and r2.has_value and r2.value == "hi-sel64")
                                record_select("norm_r2:" .. tostring(r2.index) .. ":" .. tostring(r2.value))
                            )lua",
                            std::move(opts))
                          .ok);
    }
    BOOST_REQUIRE(WaitUntil([&] { return sel_int0->Stats().recv_waiters == 1; }));
    std::atomic<bool> cpp_sel_norm_done{false};
    g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
        BOOST_CHECK_EQUAL(sel_int0->Write(4201), 0);
        BOOST_CHECK_EQUAL(sel_str64->Write("hi-sel64"), 0);
        cpp_sel_norm_done.store(true, std::memory_order_release);
    });
    BOOST_REQUIRE(sel_normal_done.WaitCount(1, 5000ms));
    BOOST_REQUIRE(WaitUntil([&] { return cpp_sel_norm_done.load(std::memory_order_acquire); }));
    BOOST_CHECK_MESSAGE(
        sel_normal_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        sel_normal_done.Snapshot()[0].error_message);
    BOOST_CHECK_EQUAL(sel_int0->Stats().recv_waiters, 0u);
    BOOST_CHECK_EQUAL(sel_int1->Stats().recv_waiters, 0u);
    BOOST_CHECK_EQUAL(sel_str64->Stats().recv_waiters, 0u);

    /* Lua bbt.select(READ) <-> C++ CoSelect(WRITE) 与 Lua bbt.select(WRITE) <-> C++ CoSelect(READ)。 */
    CompletionCollector sel_bidir_lua;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_select_vs_cpp_coselect";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            sel_bidir_lua.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                local r = bbt.select({
                                    cases = {
                                        { op = "read", chan = sel_int1 },
                                        { op = "read", chan = sel_int0 },
                                        { op = "read", chan = sel_str64 },
                                    },
                                })
                                assert(r.status == "selected" and r.index == 1 and not r.closed and r.has_value and r.value == 8808)
                                record_select("c2l_sel:" .. tostring(r.index) .. ":" .. tostring(r.value))

                                local w = bbt.select({
                                    cases = {
                                        { op = "read", chan = sel_int1 },
                                        { op = "read", chan = sel_str64 },
                                        { op = "write", chan = sel_str0, value = "from-lua-select" },
                                    },
                                })
                                assert(w.status == "selected" and w.index == 2 and not w.closed and not w.has_value)
                                record_select("l2c_sel:" .. tostring(w.index))
                            )lua",
                            std::move(opts))
                          .ok);
    }

    auto decoy_cpp_ch = ChanInt0::Create();
    std::atomic<bool> cpp_coselect_done{false};
    std::string cpp_coselect_got;
    g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
        int dummy_read = 0;
        const int idx_w = CoSelect().CaseRead(decoy_cpp_ch, dummy_read).CaseWrite(sel_int0, 8808).Run();
        BOOST_CHECK_EQUAL(idx_w, 1);

        int dummy2 = 0;
        const int idx_r = CoSelect().CaseRead(decoy_cpp_ch, dummy2).CaseRead(sel_str0, cpp_coselect_got).Run();
        BOOST_CHECK_EQUAL(idx_r, 1);
        cpp_coselect_done.store(true, std::memory_order_release);
    });

    BOOST_REQUIRE(sel_bidir_lua.WaitCount(1, 5000ms));
    BOOST_REQUIRE(WaitUntil([&] { return cpp_coselect_done.load(std::memory_order_acquire); }));
    BOOST_CHECK_MESSAGE(
        sel_bidir_lua.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        sel_bidir_lua.Snapshot()[0].error_message);
    BOOST_CHECK_EQUAL(cpp_coselect_got, "from-lua-select");
    BOOST_CHECK_EQUAL(sel_int0->Stats().send_waiters + sel_int0->Stats().recv_waiters, 0u);
    BOOST_CHECK_EQUAL(sel_int1->Stats().send_waiters + sel_int1->Stats().recv_waiters, 0u);
    BOOST_CHECK_EQUAL(sel_str0->Stats().send_waiters + sel_str0->Stats().recv_waiters, 0u);
    BOOST_CHECK_EQUAL(sel_str64->Stats().send_waiters + sel_str64->Stats().recv_waiters, 0u);
    BOOST_CHECK_EQUAL(decoy_cpp_ch->Stats().send_waiters + decoy_cpp_ch->Stats().recv_waiters, 0u);

    /* Lua bbt.select <-> Lua bbt.select，以及关闭分支、default 与 timeout_ms。 */
    CompletionCollector sel_l2l_done;
    {
        LuaTaskOptions o_r{};
        o_r.name = "lua_sel_peer_r";
        o_r.on_complete = [&](const ExternalCompletionInfo& info) {
            sel_l2l_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                local r = bbt.select({
                                    cases = {
                                        { op = "read", chan = sel_int1 },
                                        { op = "read", chan = sel_l2l_int0 },
                                    },
                                })
                                assert(r.status == "selected" and r.index == 1 and r.has_value and r.value == 31415)
                                record_select("l2l_r:" .. tostring(r.value))
                            )lua",
                            std::move(o_r))
                          .ok);

        LuaTaskOptions o_w{};
        o_w.name = "lua_sel_peer_w";
        o_w.on_complete = [&](const ExternalCompletionInfo& info) {
            sel_l2l_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                local w = bbt.select({
                                    cases = {
                                        { op = "write", chan = sel_l2l_int0, value = 31415 },
                                        { op = "read", chan = sel_str64 },
                                    },
                                })
                                assert(w.status == "selected" and w.index == 0 and not w.closed and not w.has_value)
                                record_select("l2l_w:" .. tostring(w.index))
                            )lua",
                            std::move(o_w))
                          .ok);
    }
    BOOST_REQUIRE(sel_l2l_done.WaitCount(2, 5000ms));
    for (const auto& info : sel_l2l_done.Snapshot())
        BOOST_CHECK_MESSAGE(info.destroy_reason == ExternalDestroyReason::Completed, info.error_message);
    BOOST_CHECK_EQUAL(sel_l2l_int0->Stats().send_waiters + sel_l2l_int0->Stats().recv_waiters, 0u);

    CompletionCollector sel_misc_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_sel_misc";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            sel_misc_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                local rc = bbt.select({
                                    cases = {
                                        { op = "read", chan = sel_int1 },
                                        { op = "read", chan = sel_closed },
                                    },
                                })
                                assert(rc.status == "selected" and rc.index == 1 and rc.closed and not rc.has_value)

                                local rd = bbt.select({
                                    cases = {
                                        { op = "read", chan = sel_int0 },
                                        { op = "read", chan = sel_int1 },
                                    },
                                    default = true,
                                })
                                assert(rd.status == "default" and rd.index == -1)

                                local rt = bbt.select({
                                    cases = {
                                        { op = "read", chan = sel_int0 },
                                        { op = "read", chan = sel_str64 },
                                    },
                                    timeout_ms = 25,
                                })
                                assert(rt.status == "timeout" and rt.index == -1)

                                local inner_tr = coroutine.create(function()
                                    return sel_int1:try_read()
                                end)
                                local ok_tr, err_tr = coroutine.resume(inner_tr)
                                assert(not ok_tr and string.find(tostring(err_tr), "top-level managed Lua coroutine", 1, true))
                            )lua",
                            std::move(opts))
                          .ok);
    }
    BOOST_REQUIRE(sel_misc_done.WaitCount(1, 5000ms));
    BOOST_CHECK_MESSAGE(
        sel_misc_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        sel_misc_done.Snapshot()[0].error_message);
    BOOST_CHECK_EQUAL(sel_int0->Stats().recv_waiters, 0u);
    BOOST_CHECK_EQUAL(sel_int1->Stats().recv_waiters, 0u);
    BOOST_CHECK_EQUAL(sel_str64->Stats().recv_waiters, 0u);

    /* 第三部分：交付确认点语义（Confirm 后脚本抛错不反判写者；校验拒绝与真实 Lua OOM 触发 Fail；对向交付失败）。 */
    const uint64_t confirmed_before = vm->Stats().delivery_confirmed;
    CompletionCollector post_confirm_err_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_post_confirm_err";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            post_confirm_err_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                local st, v = ch_receipt_int0:read()
                                assert(st == "ok" and v == 777)
                                error("post_confirm_script_boom")
                            )lua",
                            std::move(opts))
                          .ok);
    }
    BOOST_REQUIRE(WaitUntil([&] { return ch_receipt_int0->Stats().recv_waiters == 1; }));
    std::atomic<int> post_confirm_write_rc{-99};
    g_scheduler->RegistCoroutineTaskOn(
        worker_b, [&]() { post_confirm_write_rc.store(ch_receipt_int0->Write(777), std::memory_order_release); });
    BOOST_REQUIRE(post_confirm_err_done.WaitCount(1, 5000ms));
    BOOST_REQUIRE(WaitUntil([&] { return post_confirm_write_rc.load(std::memory_order_acquire) != -99; }));
    BOOST_CHECK_EQUAL(post_confirm_write_rc.load(std::memory_order_acquire), 0);
    BOOST_CHECK(post_confirm_err_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Failed);
    BOOST_CHECK(
        post_confirm_err_done.Snapshot()[0].error_message.find("post_confirm_script_boom") != std::string::npos);
    BOOST_CHECK_GT(vm->Stats().delivery_confirmed, confirmed_before);

    /* 校验器拒绝零缓冲接收 -> C++ 零缓冲写者收到 -2，值不回队。 */
    vm->SetReceiveValidator([](const std::string& s, int, bool is_str, std::string& err) {
        if (is_str && (s == "poison_zero" || s == "poison_buf")) {
            err = "validator_rejected_payload";
            return false;
        }
        return true;
    });
    const uint64_t failed_before = vm->Stats().delivery_failed;
    CompletionCollector validator_reject_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_validator_reject_zero";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            validator_reject_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(R"lua(local st, v = ch_receipt_str0:read())lua", std::move(opts)).ok);
    }
    BOOST_REQUIRE(WaitUntil([&] { return ch_receipt_str0->Stats().recv_waiters == 1; }));
    std::atomic<int> zero_reject_rc{-99};
    g_scheduler->RegistCoroutineTaskOn(
        worker_b, [&]() { zero_reject_rc.store(ch_receipt_str0->Write("poison_zero"), std::memory_order_release); });
    BOOST_REQUIRE(validator_reject_done.WaitCount(1, 5000ms));
    BOOST_REQUIRE(WaitUntil([&] { return zero_reject_rc.load(std::memory_order_acquire) != -99; }));
    BOOST_CHECK_EQUAL(zero_reject_rc.load(std::memory_order_acquire), -2);
    BOOST_CHECK_EQUAL(ch_receipt_str0->Stats().buffered, 0u);
    BOOST_CHECK_GT(vm->Stats().delivery_failed, failed_before);
    BOOST_CHECK(validator_reject_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Failed);
    BOOST_CHECK(
        validator_reject_done.Snapshot()[0].error_message.find("validator_rejected_payload") != std::string::npos);

    /* 缓冲通道写者入队即成功（返回 0），读端转换失败不影响写者，且失败值不回队。 */
    std::atomic<int> buf_write_rc{-99};
    g_scheduler->RegistCoroutineTaskOn(
        worker_b, [&]() { buf_write_rc.store(ch_receipt_str64->Write("poison_buf"), std::memory_order_release); });
    BOOST_REQUIRE(WaitUntil([&] { return buf_write_rc.load(std::memory_order_acquire) != -99; }));
    BOOST_CHECK_EQUAL(buf_write_rc.load(std::memory_order_acquire), 0);

    CompletionCollector buf_reject_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_validator_reject_buf";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            buf_reject_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(R"lua(local st, v = ch_receipt_str64:read())lua", std::move(opts)).ok);
    }
    BOOST_REQUIRE(buf_reject_done.WaitCount(1, 5000ms));
    BOOST_CHECK(buf_reject_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Failed);
    BOOST_CHECK_EQUAL(ch_receipt_str64->Stats().buffered, 0u);

    /* 清除校验器，注入真实 Lua 分配失败（长串绕过短串驻留），验证 OOM 触发 delivery.Fail() 并反判零缓冲写者 -2。 */
    vm->SetReceiveValidator(nullptr);
    const uint64_t failed_before_oom = vm->Stats().delivery_failed;
    const size_t alloc_fail_before = vm->MemoryState().alloc_failures.load(std::memory_order_acquire);

    CompletionCollector oom_recv_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_oom_delivery";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            oom_recv_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(R"lua(local st, v = ch_receipt_str0:read())lua", std::move(opts)).ok);
    }
    BOOST_REQUIRE(WaitUntil([&] { return ch_receipt_str0->Stats().recv_waiters == 1; }));

    /*
     * 任务已挂起后再激活连续 2 次分配失败：Lua 5.4 首次分配失败会触发紧急 GC 后重试一次，
     * 需连续拒绝首试与重试才能在 lua_pcall 值物化阶段真正抛出 LUA_ERRMEM。
     */
    vm->MemoryState().fail_next_allocs.store(2, std::memory_order_release);
    const std::string long_payload(512, 'Z');
    std::atomic<int> oom_write_rc{-99};
    g_scheduler->RegistCoroutineTaskOn(
        worker_b, [&]() { oom_write_rc.store(ch_receipt_str0->Write(long_payload), std::memory_order_release); });

    BOOST_REQUIRE(oom_recv_done.WaitCount(1, 5000ms));
    BOOST_REQUIRE(WaitUntil([&] { return oom_write_rc.load(std::memory_order_acquire) != -99; }));
    BOOST_CHECK_EQUAL(oom_write_rc.load(std::memory_order_acquire), -2);
    BOOST_CHECK_GT(vm->MemoryState().alloc_failures.load(std::memory_order_acquire), alloc_fail_before);
    BOOST_CHECK_GT(vm->Stats().delivery_failed, failed_before_oom);
    BOOST_CHECK(oom_recv_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Failed);

    /* 反向交付失败：Lua 零缓冲写者 -> Worker B 读端（外部 C++ 读端 Fail() 与另一独立 Lua VM 校验拒绝）-> Lua 写者收到 failed。 */
    CompletionCollector sym_lua_writer_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_sym_writer_ext_fail";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            sym_lua_writer_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                local st = ch_sym_str0:write("reject-me-cpp")
                                record_writer_fail(st, 1)
                            )lua",
                            std::move(opts))
                          .ok);
    }
    BOOST_REQUIRE(WaitUntil([&] { return ch_sym_str0->Stats().send_waiters == 1; }));

    ExternalWorkerPinToken pin_b{};
    BOOST_REQUIRE(AcquireExternalWorkerPin(worker_b, pin_b) == ExternalWorkerPinStatus::Ok);
    CompletionCollector ext_fail_reader_done;
    {
        struct FailingExtReader {
            ChanStr0::SPtr ch;
            int step{0};

            ExternalAction Resume(const ExternalResumeInput& input)
            {
                if (step == 0) {
                    step = 1;
                    return ExternalAction::Wait(ExternalWaitChanRead(ch));
                }
                auto* r = input.wait_result.TryGet<ExternalChannelReadResult<std::string, 0>>();
                if (r && r->delivery && r->delivery->Valid())
                    r->delivery->Fail();
                return ExternalAction::Complete();
            }

            void Destroy(ExternalDestroyReason) noexcept {}
        };

        ExternalTaskOptions ropts{};
        ropts.placement = ExternalPlacement::FixedWorker;
        ropts.worker_pin = pin_b;
        ropts.desc = "cpp_ext_fail_reader";
        ropts.on_complete = [&](const ExternalCompletionInfo& info) {
            ext_fail_reader_done.Record(info);
        };
        BOOST_REQUIRE(SubmitExternalTask(ropts, FailingExtReader{ch_sym_str0, 0}).ok);
    }
    BOOST_REQUIRE(sym_lua_writer_done.WaitCount(1, 5000ms));
    BOOST_REQUIRE(ext_fail_reader_done.WaitCount(1, 5000ms));
    BOOST_REQUIRE(ReleaseExternalWorkerPin(pin_b) == ExternalWorkerPinStatus::Ok);
    BOOST_CHECK_MESSAGE(
        sym_lua_writer_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        sym_lua_writer_done.Snapshot()[0].error_message);

    auto vm2 = LuaVmDomain::Create(
        worker_b,
        LuaVmOptions{32, 0, 0},
        [&](LuaBindings& b) { b.SetChan("ch_sym_vm2_str0", ch_sym_vm2_str0); },
        &init_err);
    BOOST_REQUIRE_MESSAGE(vm2 != nullptr, init_err);
    vm2->SetReceiveValidator([](const std::string& s, int, bool is_str, std::string& err) {
        if (is_str && s == "reject-me-vm2") {
            err = "vm2_reject";
            return false;
        }
        return true;
    });

    CompletionCollector sym_vm2_writer_done;
    CompletionCollector sym_vm2_reader_done;
    {
        LuaTaskOptions ropts{};
        ropts.name = "vm2_reject_reader";
        ropts.on_complete = [&](const ExternalCompletionInfo& info) {
            sym_vm2_reader_done.Record(info);
        };
        BOOST_REQUIRE(vm2->Spawn(R"lua(local st, v = ch_sym_vm2_str0:read())lua", std::move(ropts)).ok);
    }
    BOOST_REQUIRE(WaitUntil([&] { return ch_sym_vm2_str0->Stats().recv_waiters == 1; }));
    {
        LuaTaskOptions wopts{};
        wopts.name = "vm1_writer_vs_vm2_reject";
        wopts.on_complete = [&](const ExternalCompletionInfo& info) {
            sym_vm2_writer_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                local st = ch_sym_vm2_str0:write("reject-me-vm2")
                                record_writer_fail(st, 2)
                            )lua",
                            std::move(wopts))
                          .ok);
    }
    BOOST_REQUIRE(sym_vm2_writer_done.WaitCount(1, 5000ms));
    BOOST_REQUIRE(sym_vm2_reader_done.WaitCount(1, 5000ms));

    {
        std::lock_guard<std::mutex> lock(shared.mu);
        BOOST_CHECK_EQUAL(shared.writer_fail_status, "failed");
        BOOST_CHECK_EQUAL(shared.vm2_writer_fail_status, "failed");
    }

    /* 第四部分：真实 Lua 立即 try_write、限时 try_read/try_write 与双向取消先胜矩阵。 */
    CompletionCollector lua_try_write_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_chan_try_write_basic";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            lua_try_write_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                assert(ch_tw_zero:try_write(10) == "unavailable")
                                assert(ch_tw_buf1:try_write(11) == "ok")
                                assert(ch_tw_buf1:try_write(22) == "unavailable")
                                local rs, rv = ch_tw_buf1:try_read()
                                assert(rs == "ok" and rv == 11)
                                assert(ch_tw_buf1:try_write(33) == "ok")
                                assert(ch_tw_closed:try_write(99) == "closed")
                            )lua",
                            std::move(opts))
                          .ok);
    }
    BOOST_REQUIRE(lua_try_write_done.WaitCount(1, 5000ms));
    BOOST_CHECK_MESSAGE(
        lua_try_write_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        lua_try_write_done.Snapshot()[0].error_message);
    {
        int buf1_out = 0;
        BOOST_CHECK_EQUAL(ch_tw_buf1->TryRead(buf1_out), 0);
        BOOST_CHECK_EQUAL(buf1_out, 33);
    }

    /* 零缓冲等待 C++ 读者在位时，Lua try_write 立即成功并交付给 C++。 */
    std::atomic<int> cpp_tw_got{-1};
    g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
        int out = -1;
        if (ch_tw_zero->Read(out) == 0)
            cpp_tw_got.store(out, std::memory_order_release);
    });
    BOOST_REQUIRE(WaitUntil([&] { return ch_tw_zero->Stats().recv_waiters == 1; }));
    CompletionCollector lua_tw_match_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_chan_try_write_match_zero";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            lua_tw_match_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(R"lua(assert(ch_tw_zero:try_write(44) == "ok"))lua", std::move(opts)).ok);
    }
    BOOST_REQUIRE(lua_tw_match_done.WaitCount(1, 5000ms));
    BOOST_REQUIRE(WaitUntil([&] { return cpp_tw_got.load(std::memory_order_acquire) == 44; }));
    BOOST_CHECK_MESSAGE(
        lua_tw_match_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        lua_tw_match_done.Snapshot()[0].error_message);

    /* 限时 chan:try_read(ms) 与 chan:try_write(val, ms)：无对端超时，对端在期限前配对则成功。 */
    BOOST_CHECK_EQUAL(ch_timed_buf1->TryWrite(1), 0);
    CompletionCollector lua_timed_timeout_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_chan_timed_timeout";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            lua_timed_timeout_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                local rs, rv = ch_timed_r:try_read(25)
                                assert(rs == "timeout" and rv == nil)
                                assert(ch_timed_w:try_write(77, 25) == "timeout")
                                assert(ch_timed_buf1:try_write(2, 25) == "timeout")
                            )lua",
                            std::move(opts))
                          .ok);
    }
    BOOST_REQUIRE(lua_timed_timeout_done.WaitCount(1, 5000ms));
    BOOST_CHECK_MESSAGE(
        lua_timed_timeout_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        lua_timed_timeout_done.Snapshot()[0].error_message);

    CompletionCollector lua_timed_pair_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_chan_timed_pair_ok";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            lua_timed_pair_done.Record(info);
        };
        BOOST_REQUIRE(vm->Spawn(
                            R"lua(
                                local rs, rv = ch_timed_r:try_read(2000)
                                assert(rs == "ok" and rv == 515)
                                local ws = ch_timed_w:try_write(616, 2000)
                                assert(ws == "ok")
                            )lua",
                            std::move(opts))
                          .ok);
    }
    std::atomic<int> cpp_timed_read_got{-1};
    g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
        bbtco_sleep(20);
        BOOST_CHECK_EQUAL(ch_timed_r->Write(515), 0);
        bbtco_sleep(20);
        int v = -1;
        if (ch_timed_w->Read(v) == 0)
            cpp_timed_read_got.store(v, std::memory_order_release);
    });
    BOOST_REQUIRE(lua_timed_pair_done.WaitCount(1, 5000ms));
    BOOST_REQUIRE(WaitUntil([&] { return cpp_timed_read_got.load(std::memory_order_acquire) == 616; }));
    BOOST_CHECK_MESSAGE(
        lua_timed_pair_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        lua_timed_pair_done.Snapshot()[0].error_message);

    /* 双向通道取消先胜：取消 Lua 读等待后 C++ 写不被吞值；取消 Lua 写等待后 C++ 读不出现幽灵值。 */
    {
        CompletionCollector cancel_r_done;
        LuaTaskOptions ropts{};
        ropts.name = "lua_cancel_beats_pair_read";
        ropts.on_complete = [&](const ExternalCompletionInfo& info) {
            cancel_r_done.Record(info);
        };
        const auto rsub = vm->Spawn(
            R"lua(
                local st, v = ch_cancel_r:read()
                record_cancel_event("read:" .. tostring(st) .. ":" .. tostring(v))
            )lua",
            std::move(ropts));
        BOOST_REQUIRE(rsub.ok);
        BOOST_REQUIRE(WaitUntil([&] { return ch_cancel_r->Stats().recv_waiters == 1; }));
        BOOST_CHECK(rsub.cancel_token.RequestCancel());
        BOOST_REQUIRE(cancel_r_done.WaitCount(1, 5000ms));
        BOOST_CHECK_MESSAGE(
            cancel_r_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
            cancel_r_done.Snapshot()[0].error_message);
        BOOST_CHECK_EQUAL(ch_cancel_r->Stats().recv_waiters, 0u);
        BOOST_CHECK_NE(ch_cancel_r->TryWrite(888), 0);

        CompletionCollector cancel_w_done;
        LuaTaskOptions wopts{};
        wopts.name = "lua_cancel_beats_pair_write";
        wopts.on_complete = [&](const ExternalCompletionInfo& info) {
            cancel_w_done.Record(info);
        };
        const auto wsub = vm->Spawn(
            R"lua(
                local st = ch_cancel_w:write(777)
                record_cancel_event("write:" .. tostring(st))
            )lua",
            std::move(wopts));
        BOOST_REQUIRE(wsub.ok);
        BOOST_REQUIRE(WaitUntil([&] { return ch_cancel_w->Stats().send_waiters == 1; }));
        BOOST_CHECK(wsub.cancel_token.RequestCancel());
        BOOST_REQUIRE(cancel_w_done.WaitCount(1, 5000ms));
        BOOST_CHECK_MESSAGE(
            cancel_w_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
            cancel_w_done.Snapshot()[0].error_message);
        BOOST_CHECK_EQUAL(ch_cancel_w->Stats().send_waiters, 0u);
        int phantom = -1;
        BOOST_CHECK_NE(ch_cancel_w->TryRead(phantom), 0);
        BOOST_CHECK_EQUAL(phantom, -1);

        std::lock_guard<std::mutex> lock(shared.mu);
        const std::vector<std::string> expected_cancel{"read:cancelled:nil", "write:cancelled"};
        BOOST_CHECK_EQUAL_COLLECTIONS(
            shared.cancel_log.begin(), shared.cancel_log.end(), expected_cancel.begin(), expected_cancel.end());
    }

    /* 第五部分：校验器复制构造抛错与调用期抛错隔离（零异常穿越 Lua C 帧，零缓冲返回 -2，有缓冲返回 0，VM 保持健康）。 */
    {
        BOOST_REQUIRE_NO_THROW(
            vm->SetReceiveValidator(CopyAndCallThrowingValidator("copy_guard_reject", "call_throw_zero", 707)));

        /* 5a. 复制构造抛错防护：正常拒绝路径不复制 functor，零缓冲写者收到 -2。 */
        CompletionCollector copy_guard_done;
        {
            LuaTaskOptions opts{};
            opts.name = "lua_validator_copy_guard";
            opts.on_complete = [&](const ExternalCompletionInfo& info) {
                copy_guard_done.Record(info);
            };
            BOOST_REQUIRE(vm->Spawn(R"lua(local st, v = ch_receipt_str0:read())lua", std::move(opts)).ok);
        }
        BOOST_REQUIRE(WaitUntil([&] { return ch_receipt_str0->Stats().recv_waiters == 1; }));
        std::atomic<int> cg_write_rc{-99};
        g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
            cg_write_rc.store(ch_receipt_str0->Write("copy_guard_reject"), std::memory_order_release);
        });
        BOOST_REQUIRE(copy_guard_done.WaitCount(1, 5000ms));
        BOOST_REQUIRE(WaitUntil([&] { return cg_write_rc.load(std::memory_order_acquire) != -99; }));
        BOOST_CHECK_EQUAL(cg_write_rc.load(std::memory_order_acquire), -2);
        BOOST_CHECK(copy_guard_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Failed);
        BOOST_CHECK(
            copy_guard_done.Snapshot()[0].error_message.find("validator_copy_guard_reject") != std::string::npos);

        /* 5b. validator::operator() 抛出 C++ 异常：零缓冲写者收到 -2，绝不中止进程。 */
        CompletionCollector call_throw_zero_done;
        {
            LuaTaskOptions opts{};
            opts.name = "lua_validator_call_throw_zero";
            opts.on_complete = [&](const ExternalCompletionInfo& info) {
                call_throw_zero_done.Record(info);
            };
            BOOST_REQUIRE(vm->Spawn(R"lua(local st, v = ch_receipt_str0:read())lua", std::move(opts)).ok);
        }
        BOOST_REQUIRE(WaitUntil([&] { return ch_receipt_str0->Stats().recv_waiters == 1; }));
        std::atomic<int> ct_zero_rc{-99};
        g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
            ct_zero_rc.store(ch_receipt_str0->Write("call_throw_zero"), std::memory_order_release);
        });
        BOOST_REQUIRE(call_throw_zero_done.WaitCount(1, 5000ms));
        BOOST_REQUIRE(WaitUntil([&] { return ct_zero_rc.load(std::memory_order_acquire) != -99; }));
        BOOST_CHECK_EQUAL(ct_zero_rc.load(std::memory_order_acquire), -2);
        BOOST_CHECK(call_throw_zero_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Failed);
        BOOST_CHECK(call_throw_zero_done.Snapshot()[0].error_message.find("validator_call_boom") != std::string::npos);

        /* 5c. 缓冲 Chan<int, 64> 写者已接纳返回 0，读端 validator 抛错不影响写者且值不回队。 */
        std::atomic<int> ct_buf_rc{-99};
        g_scheduler->RegistCoroutineTaskOn(
            worker_b, [&]() { ct_buf_rc.store(ch_throw_int64->Write(707), std::memory_order_release); });
        BOOST_REQUIRE(WaitUntil([&] { return ct_buf_rc.load(std::memory_order_acquire) != -99; }));
        BOOST_CHECK_EQUAL(ct_buf_rc.load(std::memory_order_acquire), 0);

        CompletionCollector call_throw_buf_done;
        {
            LuaTaskOptions opts{};
            opts.name = "lua_validator_call_throw_buf";
            opts.on_complete = [&](const ExternalCompletionInfo& info) {
                call_throw_buf_done.Record(info);
            };
            BOOST_REQUIRE(vm->Spawn(R"lua(local st, v = ch_throw_int64:read())lua", std::move(opts)).ok);
        }
        BOOST_REQUIRE(call_throw_buf_done.WaitCount(1, 5000ms));
        BOOST_CHECK(call_throw_buf_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Failed);
        BOOST_CHECK(call_throw_buf_done.Snapshot()[0].error_message.find("validator_call_boom") != std::string::npos);
        BOOST_CHECK_EQUAL(ch_throw_int64->Stats().buffered, 0u);

        /* 5d. 同 VM 后续任务保持健康运行。 */
        vm->SetReceiveValidator(nullptr);
        CompletionCollector after_throw_healthy;
        {
            LuaTaskOptions opts{};
            opts.name = "lua_post_validator_throw_healthy";
            opts.on_complete = [&](const ExternalCompletionInfo& info) {
                after_throw_healthy.Record(info);
            };
            BOOST_REQUIRE(vm->Spawn(R"lua(bbt.yield(); assert(2 + 2 == 4))lua", std::move(opts)).ok);
        }
        BOOST_REQUIRE(after_throw_healthy.WaitCount(1, 5000ms));
        BOOST_CHECK_MESSAGE(
            after_throw_healthy.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
            after_throw_healthy.Snapshot()[0].error_message);
    }

    const auto rep2 = vm2->RequestShutdown(3000ms);
    BOOST_CHECK(rep2.drained && rep2.vm_closed && rep2.pin_released && !rep2.teardown_failed);
    const auto rep1 = vm->RequestShutdown(3000ms);
    BOOST_CHECK(rep1.drained && rep1.vm_closed && rep1.pin_released && !rep1.teardown_failed);
    BOOST_CHECK(WaitUntil(
        [&] { return GetExternalWorkerPinCount(worker_a) == 0 && GetExternalWorkerPinCount(worker_b) == 0; }));
    BOOST_CHECK_EQUAL(shared.callback_cpp_errors.load(std::memory_order_acquire), 0);
    g_mode2 = nullptr;
}

BOOST_AUTO_TEST_CASE(shutdown_and_faults)
{
    const auto [worker_a, worker_b] = StartTwoFixedWorkers();

    Mode3SharedState shared{};
    g_mode3 = &shared;

    auto shared_mutex = CoMutex::Create();
    auto shared_sig = CoSignal::Create();
    auto private_lock_sig = CoSignal::Create();
    auto ch_sel_a = ChanInt1::Create();
    auto ch_sel_b = ChanStr64::Create();
    auto ch_zero_hold = ChanInt0::Create();

    std::string init_err;
    auto vm1 = LuaVmDomain::Create(
        worker_a,
        LuaVmOptions{64, 0, 0},
        [&](LuaBindings& b) {
            b.SetMutex("shared_mutex", shared_mutex);
            b.SetSignal("shared_sig", shared_sig);
            b.SetSignal("private_lock_sig", private_lock_sig);
            b.SetChan("ch_sel_a", ch_sel_a);
            b.SetChan("ch_sel_b", ch_sel_b);
            b.SetChan("ch_zero_hold", ch_zero_hold);
            b.SetCFunction("record_unyieldable", &LuaRecordUnyieldable);
            b.SetCFunction("record_close_probe", &LuaRecordCloseProbe);
            b.SetCFunction("record_close_orig_err", &LuaRecordCloseOrigErr);
            b.SetCFunction("mark_flag", &LuaMarkMode3Flag);
        },
        &init_err);
    BOOST_REQUIRE_MESSAGE(vm1 != nullptr, init_err);

    /* 第一部分：不可让出 C 调用边界拦截（bbt.yield / mutex:lock / signal:wait）。 */
    CompletionCollector unyieldable_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_unyieldable";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            unyieldable_done.Record(info);
        };
        BOOST_REQUIRE(vm1->Spawn(
                             R"lua(
                                 local ok1, e1 = bbt.call_unyieldable(function() bbt.yield() end)
                                 assert(not ok1)
                                 local ok2, e2 = bbt.call_unyieldable(function() shared_mutex:lock() end)
                                 assert(not ok2)
                                 local ok3, e3 = bbt.call_unyieldable(function() shared_sig:wait(10) end)
                                 assert(not ok3)
                                 record_unyieldable(tostring(e1), tostring(e2), tostring(e3))
                             )lua",
                             std::move(opts))
                          .ok);
    }
    BOOST_REQUIRE(unyieldable_done.WaitCount(1, 5000ms));
    BOOST_CHECK_MESSAGE(
        unyieldable_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        unyieldable_done.Snapshot()[0].error_message);
    {
        std::lock_guard<std::mutex> lock(shared.mu);
        BOOST_CHECK(shared.unyieldable_yield_err.find("cannot yield across C-call boundary") != std::string::npos);
        BOOST_CHECK(shared.unyieldable_mutex_err.find("cannot yield across C-call boundary") != std::string::npos);
        BOOST_CHECK(shared.unyieldable_sig_err.find("cannot yield across C-call boundary") != std::string::npos);
    }

    /* 第二部分：指令预算耗尽隔离，死循环脚本终止后同 VM 其他协程继续健康执行。 */
    CompletionCollector runaway_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_runaway";
        opts.instruction_budget = 2000;
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            runaway_done.Record(info);
        };
        BOOST_REQUIRE(vm1->Spawn(R"lua(local x = 0; while true do x = x + 1 end)lua", std::move(opts)).ok);
    }
    BOOST_REQUIRE(runaway_done.WaitCount(1, 5000ms));
    const auto runaway_info = runaway_done.Snapshot()[0];
    BOOST_CHECK(runaway_info.destroy_reason == ExternalDestroyReason::Failed);
    BOOST_CHECK(runaway_info.error_message.find("lua instruction budget exhausted") != std::string::npos);
    BOOST_CHECK_GE(vm1->Stats().budget_exhausted, 1u);

    CompletionCollector post_runaway_healthy;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_post_runaway_healthy";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            post_runaway_healthy.Record(info);
        };
        BOOST_REQUIRE(vm1->Spawn(R"lua(bbt.yield(); local s = 1 + 2; assert(s == 3))lua", std::move(opts)).ok);
    }
    BOOST_REQUIRE(post_runaway_healthy.WaitCount(1, 5000ms));
    BOOST_CHECK_MESSAGE(
        post_runaway_healthy.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        post_runaway_healthy.Snapshot()[0].error_message);

    /* 第三部分：区分普通脚本错误与真实 __close 错误，确保原始错误对象传入 __close 且不误记 close_errors。 */
    const auto stats_before_plain_err = vm1->Stats();
    BOOST_CHECK_EQUAL(stats_before_plain_err.close_errors, 0u);

    CompletionCollector plain_err_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_plain_err_no_close";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            plain_err_done.Record(info);
        };
        BOOST_REQUIRE(vm1->Spawn(R"lua(error("plain_script_err_no_close"))lua", std::move(opts)).ok);
    }
    BOOST_REQUIRE(plain_err_done.WaitCount(1, 5000ms));
    BOOST_CHECK(plain_err_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Failed);
    BOOST_CHECK_EQUAL(vm1->Stats().failed_tasks, stats_before_plain_err.failed_tasks + 1);
    BOOST_CHECK_EQUAL(vm1->Stats().close_errors, stats_before_plain_err.close_errors);

    /* 裸数字 error(123) 与带正常 <close> 的数字错误均不得误记 close_errors。 */
    CompletionCollector num_err_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_numeric_err_no_close";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            num_err_done.Record(info);
        };
        BOOST_REQUIRE(vm1->Spawn(R"lua(error(123))lua", std::move(opts)).ok);
    }
    BOOST_REQUIRE(num_err_done.WaitCount(1, 5000ms));
    BOOST_CHECK(num_err_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Failed);
    BOOST_CHECK_EQUAL(vm1->Stats().close_errors, stats_before_plain_err.close_errors);

    CompletionCollector num_close_ok_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_numeric_err_close_ok";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            num_close_ok_done.Record(info);
        };
        BOOST_REQUIRE(vm1->Spawn(
                             R"lua(
                                 local guard <close> = setmetatable({}, {
                                     __close = function(_, err)
                                         record_close_orig_err(tostring(err))
                                     end
                                 })
                                 error(456)
                             )lua",
                             std::move(opts))
                          .ok);
    }
    BOOST_REQUIRE(num_close_ok_done.WaitCount(1, 5000ms));
    BOOST_CHECK(num_close_ok_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Failed);
    BOOST_CHECK_EQUAL(vm1->Stats().close_errors, stats_before_plain_err.close_errors);
    {
        std::lock_guard<std::mutex> lock(shared.mu);
        BOOST_CHECK_EQUAL(shared.close_received_orig_err, "456");
    }

    CompletionCollector close_ok_on_err_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_close_ok_receives_err";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            close_ok_on_err_done.Record(info);
        };
        BOOST_REQUIRE(vm1->Spawn(
                             R"lua(
                                 local guard <close> = setmetatable({}, {
                                     __close = function(_, err)
                                         record_close_orig_err(tostring(err))
                                     end
                                 })
                                 error("orig_err_for_close")
                             )lua",
                             std::move(opts))
                          .ok);
    }
    BOOST_REQUIRE(close_ok_on_err_done.WaitCount(1, 5000ms));
    BOOST_CHECK(close_ok_on_err_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Failed);
    BOOST_CHECK_EQUAL(vm1->Stats().failed_tasks, stats_before_plain_err.failed_tasks + 4);
    BOOST_CHECK_EQUAL(vm1->Stats().close_errors, stats_before_plain_err.close_errors);
    {
        std::lock_guard<std::mutex> lock(shared.mu);
        BOOST_CHECK_MESSAGE(
            shared.close_received_orig_err.find("orig_err_for_close") != std::string::npos,
            "__close should receive original script error, got: " << shared.close_received_orig_err);
    }

    CompletionCollector close_fault_done;
    {
        LuaTaskOptions opts{};
        opts.name = "lua_close_fault";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            close_fault_done.Record(info);
        };
        BOOST_REQUIRE(vm1->Spawn(
                             R"lua(
                                 local guard <close> = setmetatable({}, {
                                     __close = function(_, err)
                                         record_close_orig_err(tostring(err))
                                         local ok_w, ew = pcall(function() shared_sig:wait(10) end)
                                         local ok_y, ey = pcall(function() bbt.yield() end)
                                         assert(not ok_w and not ok_y)
                                         record_close_probe(tostring(ew), tostring(ey))
                                         error("custom_close_metamethod_boom")
                                     end
                                 })
                                 error("orig_err_before_close_boom")
                             )lua",
                             std::move(opts))
                          .ok);
    }
    BOOST_REQUIRE(close_fault_done.WaitCount(1, 5000ms));
    BOOST_CHECK(close_fault_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Failed);
    BOOST_REQUIRE(WaitUntil([&] { return shared.close_pcall_observed.load(std::memory_order_acquire) == 1; }));
    {
        std::lock_guard<std::mutex> lock(shared.mu);
        BOOST_CHECK(shared.close_received_orig_err.find("orig_err_before_close_boom") != std::string::npos);
        BOOST_CHECK(shared.close_wait_err.find("cannot wait during coroutine close") != std::string::npos);
        BOOST_CHECK(shared.close_yield_err.find("cannot yield during coroutine close") != std::string::npos);
    }
    BOOST_CHECK_EQUAL(vm1->Stats().close_errors, stats_before_plain_err.close_errors + 1);
    {
        const auto errs = vm1->CloseErrorMessages();
        bool found_custom_close = false;
        for (const auto& m : errs) {
            if (m.find("custom_close_metamethod_boom") != std::string::npos)
                found_custom_close = true;
        }
        BOOST_CHECK_MESSAGE(found_custom_close, "Expected custom __close error in CloseErrorMessages()");
    }

    /* R2-P2-02 回归：验证布尔错误变化（false -> true）与 64 位大整数错误变化（2^60 -> 2^60 + 1）
     * 能被精确区分，同时原样保留相同布尔/大整数错误时不误计为 __close 错误。 */
    {
        const uint64_t ce_base = vm1->Stats().close_errors;
        CompletionCollector typed_close_done;
        auto spawn_typed_close = [&](const char* name, const char* script) {
            LuaTaskOptions opts{};
            opts.name = name;
            opts.on_complete = [&](const ExternalCompletionInfo& info) {
                typed_close_done.Record(info);
            };
            BOOST_REQUIRE(vm1->Spawn(script, std::move(opts)).ok);
        };

        spawn_typed_close(
            "close_bool_retained",
            R"lua(
                local g <close> = setmetatable({}, { __close = function() end })
                error(false)
            )lua");
        spawn_typed_close(
            "close_bool_changed",
            R"lua(
                local g <close> = setmetatable({}, { __close = function() error(true) end })
                error(false)
            )lua");
        spawn_typed_close(
            "close_int64_retained",
            R"lua(
                local g <close> = setmetatable({}, { __close = function() end })
                error(1 << 60)
            )lua");
        spawn_typed_close(
            "close_int64_changed",
            R"lua(
                local g <close> = setmetatable({}, { __close = function() error((1 << 60) + 1) end })
                error(1 << 60)
            )lua");
        BOOST_REQUIRE(typed_close_done.WaitCount(4, 5000ms));
        BOOST_CHECK_EQUAL(vm1->Stats().close_errors, ce_base + 2);
    }

    /* R2-P0-01 回归：空闲 VM 在 RunOnOwner 回调、嵌套 RunOnOwner 及回调内放弃最后一份 shared_ptr 时，
     * 绝不在活动 lua_pcall 栈内同步 lua_close()，而是在最外层受保护 Lua 调用完整返回后收口。 */
    const std::thread::id tid_a = vm1->OwnerThreadId();
    {
        const size_t pins_before = GetExternalWorkerPinCount(worker_a);

        // (a) 空闲 VM：RunOnOwner 回调内调用 RequestShutdown()
        {
            OwnerGcProbeState gc_probe{};
            gc_probe.expected_tid = tid_a;
            auto vm_reent = LuaVmDomain::Create(
                worker_a, LuaVmOptions{8, 0, 0}, [&](LuaBindings& b) { InstallOwnerGcProbe(b, &gc_probe); }, &init_err);
            BOOST_REQUIRE_MESSAGE(vm_reent != nullptr, init_err);

            LuaShutdownReport rep_inside{};
            int gc_inside = -1;
            lua_Integer read_back = 0;
            const bool run_ok = vm_reent->RunOnOwner([&](LuaBindings& b) {
                rep_inside = vm_reent->RequestShutdown(100ms);
                gc_inside = gc_probe.gc_runs.load(std::memory_order_acquire);
                b.SetInt("alive_after_req", 42);
                lua_getglobal(b.RawState(), "alive_after_req");
                read_back = lua_tointeger(b.RawState(), -1);
                lua_pop(b.RawState(), 1);
            });
            BOOST_CHECK(run_ok);
            BOOST_CHECK_EQUAL(read_back, 42);
            BOOST_CHECK(!rep_inside.vm_closed);
            BOOST_CHECK(!rep_inside.pin_released);
            BOOST_CHECK(!rep_inside.teardown_failed);
            BOOST_CHECK_EQUAL(gc_inside, 0);
            BOOST_CHECK(vm_reent->Stats().vm_closed);
            BOOST_CHECK(!vm_reent->Stats().teardown_failed);
            BOOST_CHECK_EQUAL(gc_probe.gc_runs.load(std::memory_order_acquire), 1);
            BOOST_CHECK_EQUAL(gc_probe.bad_tid.load(std::memory_order_acquire), 0);
            BOOST_CHECK_EQUAL(gc_probe.bad_extraspace.load(std::memory_order_acquire), 0);
            BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == pins_before; }));
        }

        // (b) 嵌套 RunOnOwner：内层触发 RequestShutdown()，内层返回后外层 lua_pcall 仍存活，外层返回后才 lua_close
        {
            OwnerGcProbeState gc_probe{};
            gc_probe.expected_tid = tid_a;
            auto vm_nested = LuaVmDomain::Create(
                worker_a, LuaVmOptions{8, 0, 0}, [&](LuaBindings& b) { InstallOwnerGcProbe(b, &gc_probe); }, &init_err);
            BOOST_REQUIRE_MESSAGE(vm_nested != nullptr, init_err);

            bool inner_ok = false;
            bool second_nested_ok = true;
            bool closed_after_inner = true;
            int gc_after_inner = -1;
            LuaShutdownReport inner_rep{};
            lua_Integer outer_read_back = 0;

            const bool outer_ok = vm_nested->RunOnOwner([&](LuaBindings& b) {
                inner_ok = vm_nested->RunOnOwner([&](LuaBindings& b2) {
                    inner_rep = vm_nested->RequestShutdown(100ms);
                    b2.SetInt("inner_alive", 11);
                });
                closed_after_inner = vm_nested->Stats().vm_closed;
                gc_after_inner = gc_probe.gc_runs.load(std::memory_order_acquire);
                b.SetInt("outer_alive_after_inner", 77);
                lua_getglobal(b.RawState(), "outer_alive_after_inner");
                outer_read_back = lua_tointeger(b.RawState(), -1);
                lua_pop(b.RawState(), 1);
                second_nested_ok = vm_nested->RunOnOwner([](LuaBindings&) {});
            });
            BOOST_CHECK(outer_ok);
            BOOST_CHECK(inner_ok);
            BOOST_CHECK(!inner_rep.vm_closed);
            BOOST_CHECK(!closed_after_inner);
            BOOST_CHECK_EQUAL(gc_after_inner, 0);
            BOOST_CHECK_EQUAL(outer_read_back, 77);
            BOOST_CHECK(!second_nested_ok);
            BOOST_CHECK(vm_nested->Stats().vm_closed);
            BOOST_CHECK_EQUAL(gc_probe.gc_runs.load(std::memory_order_acquire), 1);
            BOOST_CHECK_EQUAL(gc_probe.bad_tid.load(std::memory_order_acquire), 0);
            BOOST_CHECK_EQUAL(gc_probe.bad_extraspace.load(std::memory_order_acquire), 0);
            BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == pins_before; }));
        }

        // (c) RunOnOwner 回调内释放最后一份 shared_ptr<LuaVmDomain>（~LuaVmDomain 在活动 lua_pcall 内触发）
        {
            OwnerGcProbeState gc_probe{};
            gc_probe.expected_tid = tid_a;
            auto vm_drop_in_cb = LuaVmDomain::Create(
                worker_a, LuaVmOptions{8, 0, 0}, [&](LuaBindings& b) { InstallOwnerGcProbe(b, &gc_probe); }, &init_err);
            BOOST_REQUIRE_MESSAGE(vm_drop_in_cb != nullptr, init_err);

            struct DropInCbResult {
                bool run_ok{false};
                int gc_inside{-1};
                lua_Integer read_back{0};
            };

            auto drop_res = std::make_shared<DropInCbResult>();
            CompletionCollector drop_cb_done;

            struct OwnerDropLastRefCtx {
                std::shared_ptr<LuaVmDomain> vm_last;
                OwnerGcProbeState* gc_probe;
                std::shared_ptr<DropInCbResult> res;

                ExternalAction Resume(const ExternalResumeInput&)
                {
                    res->run_ok = vm_last->RunOnOwner([this](LuaBindings& b) {
                        vm_last.reset();
                        res->gc_inside = gc_probe->gc_runs.load(std::memory_order_acquire);
                        b.SetInt("after_last_ref_drop", 99);
                        lua_getglobal(b.RawState(), "after_last_ref_drop");
                        res->read_back = lua_tointeger(b.RawState(), -1);
                        lua_pop(b.RawState(), 1);
                    });
                    return ExternalAction::Complete();
                }

                void Destroy(ExternalDestroyReason) noexcept {}
            };

            ExternalTaskOptions opts{};
            opts.placement = ExternalPlacement::FixedWorker;
            opts.worker_pin = vm1->WorkerPin();
            opts.desc = "lua_run_on_owner_drop_last_ref";
            opts.on_complete = [&](const ExternalCompletionInfo& info) {
                drop_cb_done.Record(info);
            };
            BOOST_REQUIRE(
                SubmitExternalTask(opts, OwnerDropLastRefCtx{std::move(vm_drop_in_cb), &gc_probe, drop_res}).ok);
            BOOST_REQUIRE(drop_cb_done.WaitCount(1, 5000ms));
            BOOST_CHECK(drop_res->run_ok);
            BOOST_CHECK_EQUAL(drop_res->gc_inside, 0);
            BOOST_CHECK_EQUAL(drop_res->read_back, 99);
            BOOST_CHECK(WaitUntil([&] { return gc_probe.gc_runs.load(std::memory_order_acquire) == 1; }));
            BOOST_CHECK_EQUAL(gc_probe.bad_tid.load(std::memory_order_acquire), 0);
            BOOST_CHECK_EQUAL(gc_probe.bad_extraspace.load(std::memory_order_acquire), 0);
            BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == pins_before; }));
        }
    }

    /* R2-P1-02 回归：LuaVmDomain::Create() 全路径分配失败扫描（core/domain/promise/OneShot/Adapter）与
     * init_bindings 抛错 / Lua 初始化 OOM，验证无 pin 残留、无未关闭 VM、无 init_future 永久阻塞。 */
    {
        const size_t pins_before_create = GetExternalWorkerPinCount(worker_a);
#if defined(__linux__)
        int oom_hits_total = 0;
        int create_failed_under_oom = 0;
        for (int fail_on = 1; fail_on <= 24; ++fail_on) {
            std::string create_err;
            std::shared_ptr<LuaVmDomain> vm_try;
            int hits = 0;
            {
                ScopedLuaHostOom oom(fail_on, false);
                vm_try = LuaVmDomain::Create(worker_a, LuaVmOptions{8, 0, 0}, nullptr, &create_err);
                hits = oom.Hits();
            }
            oom_hits_total += hits;
            if (vm_try) {
                const auto rep = vm_try->RequestShutdown(2000ms);
                BOOST_CHECK(rep.drained && rep.vm_closed && rep.pin_released && !rep.teardown_failed);
                vm_try.reset();
            } else if (hits > 0) {
                ++create_failed_under_oom;
            }
            BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == pins_before_create; }));
            BOOST_CHECK_EQUAL(LuaVmDomain::PendingTeardownCount(), 0u);
        }
        BOOST_CHECK_GE(oom_hits_total, 4);
        BOOST_CHECK_GE(create_failed_under_oom, 4);
#endif

        // init_bindings 抛出 C++ 异常：必须安全回收 L 与 pin 且不挂死。
        std::string bind_err;
        auto vm_bind_throw = LuaVmDomain::Create(
            worker_a,
            LuaVmOptions{8, 0, 0},
            [](LuaBindings&) { throw std::runtime_error("init_bindings_boom"); },
            &bind_err);
        BOOST_CHECK(vm_bind_throw == nullptr);
        BOOST_CHECK(bind_err.find("init_bindings_boom") != std::string::npos);
        BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == pins_before_create; }));

        // Lua 堆配额极小导致 lua_newstate/标准库初始化失败：必须无泄漏无挂死。
        std::string mem_err;
        auto vm_tiny_mem = LuaVmDomain::Create(worker_a, LuaVmOptions{8, 256, 0}, nullptr, &mem_err);
        BOOST_CHECK(vm_tiny_mem == nullptr);
        BOOST_CHECK(!mem_err.empty());
        BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == pins_before_create; }));
    }

    /* R2-P1-03 回归：
     * (a) 空闲 VM 释放最后一份宿主引用期间，调用线程全部 operator new 失败（全量 OOM），
     *     预装零分配哨兵仍唤醒所属 Worker 完成 lua_close() 与 pin 释放；
     * (b) owner Worker 暂停推进超过 dtor_wait_timeout，~LuaVmDomain() 超时返回后恢复推进仍完成最终关闭。 */
    {
        const size_t pins_before = GetExternalWorkerPinCount(worker_a);

#if defined(__linux__)
        {
            OwnerGcProbeState gc_probe{};
            gc_probe.expected_tid = tid_a;
            auto vm_oom_drop = LuaVmDomain::Create(
                worker_a, LuaVmOptions{8, 0, 0}, [&](LuaBindings& b) { InstallOwnerGcProbe(b, &gc_probe); }, &init_err);
            BOOST_REQUIRE_MESSAGE(vm_oom_drop != nullptr, init_err);
            BOOST_CHECK_EQUAL(GetExternalWorkerPinCount(worker_a), pins_before + 1);
            {
                ScopedLuaHostOom oom_all(0, true);
                vm_oom_drop.reset();
            }
            BOOST_CHECK(WaitUntil([&] { return gc_probe.gc_runs.load(std::memory_order_acquire) == 1; }));
            BOOST_CHECK_EQUAL(gc_probe.bad_tid.load(std::memory_order_acquire), 0);
            BOOST_CHECK_EQUAL(gc_probe.bad_extraspace.load(std::memory_order_acquire), 0);
            BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == pins_before; }));
            BOOST_CHECK_EQUAL(LuaVmDomain::PendingTeardownCount(), 0u);
        }
#endif

        // (b) owner Worker 阻塞超过 dtor_wait_timeout（40ms），宿主析构先返回，解除阻塞后哨兵完成 lua_close
        {
            OwnerGcProbeState gc_probe{};
            gc_probe.expected_tid = tid_a;
            auto vm_delayed = LuaVmDomain::Create(
                worker_a,
                LuaVmOptions{8, 0, 0, 40ms},
                [&](LuaBindings& b) { InstallOwnerGcProbe(b, &gc_probe); },
                &init_err);
            BOOST_REQUIRE_MESSAGE(vm_delayed != nullptr, init_err);

            struct PauseWorkerState {
                std::mutex mu;
                std::condition_variable cv;
                std::atomic<bool> entered{false};
                bool release{false};
            };

            auto pause_st = std::make_shared<PauseWorkerState>();
            ExternalWorkerPinToken pause_pin{};
            BOOST_REQUIRE(AcquireExternalWorkerPin(worker_a, pause_pin) == ExternalWorkerPinStatus::Ok);

            struct PauseWorkerCtx {
                std::shared_ptr<PauseWorkerState> st;

                ExternalAction Resume(const ExternalResumeInput&)
                {
                    st->entered.store(true, std::memory_order_release);
                    std::unique_lock<std::mutex> lock(st->mu);
                    st->cv.wait_for(lock, 5000ms, [&] { return st->release; });
                    return ExternalAction::Complete();
                }

                void Destroy(ExternalDestroyReason) noexcept {}
            };

            CompletionCollector pause_done;
            ExternalTaskOptions popts{};
            popts.placement = ExternalPlacement::FixedWorker;
            popts.worker_pin = pause_pin;
            popts.desc = "pause_owner_worker_for_dtor_timeout";
            popts.on_complete = [&](const ExternalCompletionInfo& info) {
                pause_done.Record(info);
            };
            BOOST_REQUIRE(SubmitExternalTask(popts, PauseWorkerCtx{pause_st}).ok);
            BOOST_REQUIRE(WaitUntil([&] { return pause_st->entered.load(std::memory_order_acquire); }));

            // 在 owner 暂停推进期间释放最后一份 LuaVmDomain：析构函数等待 40ms 超时后返回，此时 L 尚未关闭。
            vm_delayed.reset();
            BOOST_CHECK_EQUAL(gc_probe.gc_runs.load(std::memory_order_acquire), 0);
            std::this_thread::sleep_for(30ms);
            BOOST_CHECK_EQUAL(gc_probe.gc_runs.load(std::memory_order_acquire), 0);

            // 恢复 owner Worker 推进，预装哨兵保活 VmSharedCore 直至真正 lua_close 完成并释放 pin。
            {
                std::lock_guard<std::mutex> lock(pause_st->mu);
                pause_st->release = true;
            }
            pause_st->cv.notify_all();
            BOOST_REQUIRE(pause_done.WaitCount(1, 5000ms));
            BOOST_REQUIRE(ReleaseExternalWorkerPin(pause_pin) == ExternalWorkerPinStatus::Ok);

            BOOST_CHECK(WaitUntil([&] { return gc_probe.gc_runs.load(std::memory_order_acquire) == 1; }));
            BOOST_CHECK_EQUAL(gc_probe.bad_tid.load(std::memory_order_acquire), 0);
            BOOST_CHECK_EQUAL(gc_probe.bad_extraspace.load(std::memory_order_acquire), 0);
            BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == pins_before; }));
            BOOST_CHECK_EQUAL(LuaVmDomain::PendingTeardownCount(), 0u);
        }
    }

    /* 未显式调用 RequestShutdown 直接析构持有活跃 userdata 与在途延迟任务的 LuaVmDomain，
     * 校验 VmSharedCore 独立保活直至真正 lua_close 完成、无悬空 extraspace 且共享原语仍可用。 */
    {
        const size_t pins_before_drop = GetExternalWorkerPinCount(worker_a);
        auto drop_ch = ChanInt1::Create();
        auto drop_mtx = CoMutex::Create();
        auto drop_sig = CoSignal::Create();
        CompletionCollector drop_task_done;
        shared.implicit_drop_started.store(0, std::memory_order_release);
        {
            auto vm_drop = LuaVmDomain::Create(
                worker_a,
                LuaVmOptions{8, 0, 0},
                [&](LuaBindings& b) {
                    b.SetChan("drop_ch", drop_ch);
                    b.SetMutex("drop_mtx", drop_mtx);
                    b.SetSignal("drop_sig", drop_sig);
                    b.SetCFunction("mark_flag", &LuaMarkMode3Flag);
                },
                &init_err);
            BOOST_REQUIRE_MESSAGE(vm_drop != nullptr, init_err);
            BOOST_CHECK_EQUAL(GetExternalWorkerPinCount(worker_a), pins_before_drop + 1);
            LuaTaskOptions opts{};
            opts.name = "lua_inflight_during_implicit_dtor";
            opts.on_complete = [&](const ExternalCompletionInfo& info) {
                drop_task_done.Record(info);
            };
            BOOST_REQUIRE(vm_drop
                              ->Spawn(
                                  R"lua(
                                         assert(getmetatable(drop_ch) == "protected")
                                         assert(getmetatable(drop_mtx) == "protected")
                                         assert(getmetatable(drop_sig) == "protected")
                                         mark_flag(4)
                                         bbt.sleep_ms(30)
                                     )lua",
                                  std::move(opts))
                              .ok);
            BOOST_REQUIRE(WaitUntil([&] { return shared.implicit_drop_started.load(std::memory_order_acquire) == 1; }));
        }
        BOOST_REQUIRE(drop_task_done.WaitCount(1, 5000ms));
        BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == pins_before_drop; }));
        BOOST_CHECK_EQUAL(drop_ch->TryWrite(71), 0);
        int drop_out = 0;
        BOOST_CHECK_EQUAL(drop_ch->TryRead(drop_out), 0);
        BOOST_CHECK_EQUAL(drop_out, 71);
        drop_sig->Notify();
        std::atomic<bool> drop_mtx_ok{false};
        g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
            drop_mtx->Lock();
            drop_mtx->UnLock();
            drop_mtx_ok.store(true, std::memory_order_release);
        });
        BOOST_REQUIRE(WaitUntil([&] { return drop_mtx_ok.load(std::memory_order_acquire); }));
    }

    /* 并发提交 32 条进入信号等待的 Lua 任务并同时触发 RequestShutdown，验证 100% 已接纳任务完整排空。 */
    {
        const size_t pins_before_race = GetExternalWorkerPinCount(worker_a);
        for (int round = 0; round < 3; ++round) {
            auto race_sig = CoSignal::Create();
            auto vm_race = LuaVmDomain::Create(
                worker_a,
                LuaVmOptions{64, 0, 0},
                [&](LuaBindings& b) { b.SetSignal("race_sig", race_sig); },
                &init_err);
            BOOST_REQUIRE_MESSAGE(vm_race != nullptr, init_err);

            std::atomic<int> admitted{0};
            std::atomic<int> settled{0};
            std::atomic<bool> first_admitted{false};
            LuaShutdownReport race_rep{};

            std::thread spawner([&]() {
                for (int i = 0; i < 32; ++i) {
                    LuaTaskOptions opts{};
                    opts.name = "race_spawn_" + std::to_string(i);
                    opts.on_complete = [&](const ExternalCompletionInfo&) {
                        settled.fetch_add(1, std::memory_order_acq_rel);
                    };
                    const auto sub = vm_race->Spawn(R"lua(race_sig:wait(5000))lua", std::move(opts));
                    if (sub.ok) {
                        admitted.fetch_add(1, std::memory_order_acq_rel);
                        first_admitted.store(true, std::memory_order_release);
                    }
                }
            });

            std::thread closer([&]() {
                if (round > 0)
                    (void)WaitUntil([&] { return first_admitted.load(std::memory_order_acquire); }, 1000ms);
                if (round == 2)
                    std::this_thread::sleep_for(1ms);
                race_rep = vm_race->RequestShutdown(5000ms);
            });

            spawner.join();
            closer.join();

            BOOST_CHECK(race_rep.drained);
            BOOST_CHECK(race_rep.vm_closed);
            BOOST_CHECK(race_rep.pin_released);
            BOOST_CHECK(!race_rep.teardown_failed);
            BOOST_CHECK_EQUAL(race_rep.pending_tasks, 0u);
            BOOST_CHECK_EQUAL(settled.load(std::memory_order_acquire), admitted.load(std::memory_order_acquire));
            BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == pins_before_race; }));
        }
    }

    /* 验证并发在途任务上限 max_inflight_tasks 与空闲 VM 独立关闭路径。 */
    {
        const size_t pins_before_idle = GetExternalWorkerPinCount(worker_a);
        auto vm_idle = LuaVmDomain::Create(worker_a, LuaVmOptions{2, 0, 0}, nullptr, &init_err);
        BOOST_REQUIRE_MESSAGE(vm_idle != nullptr, init_err);
        BOOST_CHECK_EQUAL(GetExternalWorkerPinCount(worker_a), pins_before_idle + 1);
        const auto idle_rep = vm_idle->RequestShutdown(2000ms);
        BOOST_CHECK(idle_rep.drained);
        BOOST_CHECK_EQUAL(idle_rep.pending_tasks, 0u);
        BOOST_CHECK(idle_rep.vm_closed);
        BOOST_CHECK(idle_rep.pin_released);
        BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == pins_before_idle; }));

        auto limit_sig = CoSignal::Create();
        auto vm_limit = LuaVmDomain::Create(
            worker_a, LuaVmOptions{2, 0, 0}, [&](LuaBindings& b) { b.SetSignal("limit_sig", limit_sig); }, &init_err);
        BOOST_REQUIRE_MESSAGE(vm_limit != nullptr, init_err);
        BOOST_REQUIRE(vm_limit->Spawn(R"lua(limit_sig:wait(5000))lua").ok);
        BOOST_REQUIRE(vm_limit->Spawn(R"lua(limit_sig:wait(5000))lua").ok);
        const auto third = vm_limit->Spawn(R"lua(return 1)lua");
        BOOST_CHECK(!third.ok);
        BOOST_CHECK(third.error.find("inflight task limit") != std::string::npos);
        limit_sig->Notify();
        const auto lim_rep = vm_limit->RequestShutdown(2000ms);
        BOOST_CHECK(lim_rep.drained && lim_rep.vm_closed && lim_rep.pin_released);
        BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == pins_before_idle; }));
    }

    /* 第四部分：独立 VM 关闭（持锁 + 等信号 + 多路 select + 已配对零缓冲发送方未回执）。 */
    const size_t pins_with_vm1 = GetExternalWorkerPinCount(worker_a);
    BOOST_CHECK_EQUAL(pins_with_vm1, 1u);

    CompletionCollector vm1_active_done;
    {
        LuaTaskOptions o_lock{};
        o_lock.name = "vm1_hold_mutex";
        o_lock.on_complete = [&](const ExternalCompletionInfo& info) {
            vm1_active_done.Record(info);
        };
        BOOST_REQUIRE(vm1->Spawn(
                             R"lua(
                                 local st, lease = shared_mutex:lock()
                                 assert(st == "ok" and lease:valid())
                                 mark_flag(1)
                                 private_lock_sig:wait(5000)
                             )lua",
                             std::move(o_lock))
                          .ok);

        LuaTaskOptions o_sig{};
        o_sig.name = "vm1_wait_signal";
        o_sig.on_complete = [&](const ExternalCompletionInfo& info) {
            vm1_active_done.Record(info);
        };
        BOOST_REQUIRE(vm1->Spawn(
                             R"lua(
                                 mark_flag(2)
                                 shared_sig:wait(5000)
                             )lua",
                             std::move(o_sig))
                          .ok);

        LuaTaskOptions o_sel{};
        o_sel.name = "vm1_wait_select";
        o_sel.on_complete = [&](const ExternalCompletionInfo& info) {
            vm1_active_done.Record(info);
        };
        BOOST_REQUIRE(vm1->Spawn(
                             R"lua(
                                 mark_flag(3)
                                 bbt.select({
                                     cases = {
                                         { op = "read", chan = ch_sel_a },
                                         { op = "read", chan = ch_sel_b },
                                     },
                                 })
                             )lua",
                             std::move(o_sel))
                          .ok);

        LuaTaskOptions o_send{};
        o_send.name = "vm1_zero_sender";
        o_send.on_complete = [&](const ExternalCompletionInfo& info) {
            vm1_active_done.Record(info);
        };
        BOOST_REQUIRE(vm1->Spawn(R"lua(ch_zero_hold:write(999))lua", std::move(o_send)).ok);
    }

    BOOST_REQUIRE(WaitUntil([&] {
        return shared.lock_held_flag.load(std::memory_order_acquire) == 1
               && shared.sig_waiting_flag.load(std::memory_order_acquire) == 1
               && shared.sel_waiting_flag.load(std::memory_order_acquire) == 1 && ch_sel_a->Stats().recv_waiters == 1
               && ch_zero_hold->Stats().send_waiters == 1;
    }));
    std::this_thread::sleep_for(15ms);

    /* 在 Worker B 用受控外部读端配对 ch_zero_hold，拿住未确认回执，冻结 vm1 的零缓冲发送方。 */
    ExternalWorkerPinToken pin_b{};
    BOOST_REQUIRE(AcquireExternalWorkerPin(worker_b, pin_b) == ExternalWorkerPinStatus::Ok);

    struct HoldReceiptState {
        std::atomic<bool> matched{false};
        std::atomic<int> received_value{0};
        std::mutex mu;
        ExternalOneShotHandle release_handle;
    };

    auto hold_state = std::make_shared<HoldReceiptState>();

    struct HoldReceiptReader {
        ChanInt0::SPtr ch;
        std::shared_ptr<HoldReceiptState> state;
        int step{0};
        std::optional<ExternalChannelDelivery<int, 0>> held_delivery;

        ExternalAction Resume(const ExternalResumeInput& input)
        {
            if (step == 0) {
                step = 1;
                return ExternalAction::Wait(ExternalWaitChanRead(ch));
            }
            if (step == 1) {
                step = 2;
                auto* r = input.wait_result.TryGet<ExternalChannelReadResult<int, 0>>();
                if (!r || !r->delivery || !r->delivery->Valid())
                    return ExternalAction::Fail("expected valid zero-buffer delivery");
                state->received_value.store(r->delivery->ValueRef(), std::memory_order_release);
                held_delivery.emplace(std::move(*r->delivery));
                ExternalOneShotHandle handle;
                auto wait_req = ExternalWait::OneShot(handle);
                {
                    std::lock_guard<std::mutex> lock(state->mu);
                    state->release_handle = handle;
                }
                state->matched.store(true, std::memory_order_release);
                return ExternalAction::Wait(std::move(wait_req));
            }
            if (held_delivery && held_delivery->Valid())
                held_delivery->Confirm();
            held_delivery.reset();
            return ExternalAction::Complete();
        }

        void Destroy(ExternalDestroyReason) noexcept
        {
            if (held_delivery && held_delivery->Valid())
                held_delivery->Fail();
            held_delivery.reset();
        }
    };

    CompletionCollector hold_reader_done;
    {
        ExternalTaskOptions ropts{};
        ropts.placement = ExternalPlacement::FixedWorker;
        ropts.worker_pin = pin_b;
        ropts.desc = "hold_zero_receipt_reader";
        ropts.on_complete = [&](const ExternalCompletionInfo& info) {
            hold_reader_done.Record(info);
        };
        BOOST_REQUIRE(SubmitExternalTask(ropts, HoldReceiptReader{ch_zero_hold, hold_state, 0, std::nullopt}).ok);
    }

    BOOST_REQUIRE(WaitUntil([&] { return hold_state->matched.load(std::memory_order_acquire); }));
    BOOST_CHECK_EQUAL(hold_state->received_value.load(std::memory_order_acquire), 999);

    /* 对端回执未到时发起独立关闭：已配对发送方不得被强删，但其余 3 条任务应立刻取消并清理锁与等待。 */
    const auto partial_rep = vm1->RequestShutdown(150ms);
    BOOST_CHECK(!partial_rep.drained);
    BOOST_CHECK_GE(partial_rep.pending_tasks, 1u);
    BOOST_CHECK(!partial_rep.vm_closed);
    BOOST_CHECK(!partial_rep.pin_released);

    /* 关闭后禁止继续向 vm1 提交新任务。 */
    const auto late_spawn = vm1->Spawn("return 1");
    BOOST_CHECK(!late_spawn.ok);

    /* vm1 持锁任务已确定性放锁、select 落败等待已撤除、共享原语未关闭，C++ 与第二独立 VM2 可继续复用。 */
    BOOST_CHECK(!ch_sel_a->IsClosed());
    BOOST_CHECK(!ch_sel_b->IsClosed());
    BOOST_CHECK(WaitUntil([&] { return ch_sel_a->Stats().recv_waiters == 0 && ch_sel_b->Stats().recv_waiters == 0; }));

    std::atomic<bool> cpp_reacquired_ok{false};
    g_scheduler->RegistCoroutineTaskOn(worker_b, [&]() {
        shared_mutex->Lock();
        shared_mutex->UnLock();
        BOOST_CHECK_EQUAL(ch_sel_a->Write(555), 0);
        cpp_reacquired_ok.store(true, std::memory_order_release);
    });
    BOOST_REQUIRE(WaitUntil([&] { return cpp_reacquired_ok.load(std::memory_order_acquire); }));

    auto vm2 = LuaVmDomain::Create(
        worker_a,
        LuaVmOptions{32, 0, 0},
        [&](LuaBindings& b) {
            b.SetMutex("shared_mutex", shared_mutex);
            b.SetSignal("shared_sig", shared_sig);
            b.SetChan("ch_sel_a", ch_sel_a);
            b.SetChan("ch_sel_b", ch_sel_b);
            b.SetCFunction("record_vm2", &LuaRecordVm2Result);
        },
        &init_err);
    BOOST_REQUIRE_MESSAGE(vm2 != nullptr, init_err);

    CompletionCollector vm2_done;
    {
        LuaTaskOptions opts{};
        opts.name = "vm2_reuse_shared";
        opts.on_complete = [&](const ExternalCompletionInfo& info) {
            vm2_done.Record(info);
        };
        BOOST_REQUIRE(vm2->Spawn(
                             R"lua(
                                 local st, lease = shared_mutex:lock()
                                 assert(st == "ok" and lease:valid())
                                 local rs, val = ch_sel_a:read()
                                 assert(rs == "ok" and val == 555)
                                 assert(lease:unlock() == "ok")
                                 local ws = ch_sel_b:write("vm2-alive")
                                 assert(ws == "ok")
                                 record_vm2("ok:" .. tostring(val))
                             )lua",
                             std::move(opts))
                          .ok);
    }
    BOOST_REQUIRE(vm2_done.WaitCount(1, 5000ms));
    BOOST_CHECK_MESSAGE(
        vm2_done.Snapshot()[0].destroy_reason == ExternalDestroyReason::Completed,
        vm2_done.Snapshot()[0].error_message);
    {
        std::string from_vm2;
        BOOST_CHECK_EQUAL(ch_sel_b->TryRead(from_vm2), 0);
        BOOST_CHECK_EQUAL(from_vm2, "vm2-alive");
        std::lock_guard<std::mutex> lock(shared.mu);
        BOOST_CHECK_EQUAL(shared.vm2_result, "ok:555");
    }

    /* 此时放行 Worker B 读端提交 Confirm()，vm1 的最后一条发送任务结算并触发最终关闭与归属释放。 */
    {
        std::lock_guard<std::mutex> lock(hold_state->mu);
        BOOST_CHECK_EQUAL(hold_state->release_handle.Notify(), 0);
    }
    BOOST_REQUIRE(hold_reader_done.WaitCount(1, 5000ms));
    BOOST_REQUIRE(vm1_active_done.WaitCount(4, 5000ms));
    BOOST_REQUIRE(vm1->WaitClosed(2000ms));
    BOOST_CHECK(vm1->Stats().vm_closed);

    /* vm1 释放归属后，worker_a 上仅剩 vm2 的 1 枚归属凭证。 */
    BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == 1; }));

    /* vm1 已关闭后对共享原语迟到写与广播，不得引发崩溃或悬空访问。 */
    shared_sig->Notify();
    BOOST_CHECK_EQUAL(ch_sel_a->TryWrite(666), 0);
    int drain_late = 0;
    BOOST_CHECK_EQUAL(ch_sel_a->TryRead(drain_late), 0);
    BOOST_CHECK_EQUAL(drain_late, 666);

    BOOST_REQUIRE(ReleaseExternalWorkerPin(pin_b) == ExternalWorkerPinStatus::Ok);
    const auto vm2_rep = vm2->RequestShutdown(3000ms);
    BOOST_CHECK(vm2_rep.drained && vm2_rep.vm_closed && vm2_rep.pin_released && !vm2_rep.teardown_failed);
    BOOST_CHECK(WaitUntil(
        [&] { return GetExternalWorkerPinCount(worker_a) == 0 && GetExternalWorkerPinCount(worker_b) == 0; }));
    BOOST_CHECK_EQUAL(shared.callback_cpp_errors.load(std::memory_order_acquire), 0);
    g_mode3 = nullptr;
}

/**
 * 独立冷启动进程回归（R3-P1-01 / R3-P1-02 / R3-P2-01）：
 * 1. 冷启动进程未调用任何 PendingRegistry 查询 API 前，覆盖 owner Worker 与调用线程双侧 OOM 下的首次正常关闭，
 *    以及极端哨兵退出 + 投递 OOM 触发的首次冷启动 PendingRegistry 初始化与恢复；
 * 2. 确定性屏障精确构造「fallback 投递失败 -> 并发 owner 完成最终关闭 -> 迟到登记」交错，验证无永久自引用；
 * 3. 40 个待关闭项（>32 批次上限）下链首 34 个驻留暂停 Worker A、队尾 6 个归属空闲 Worker B，
 *    验证 RetryPendingTeardowns() 轮转推进不饥饿后批且全部核心释放。
 */
BOOST_AUTO_TEST_CASE(teardown_registry_faults)
{
    const auto [worker_a, worker_b] = StartTwoFixedWorkers();
    const std::thread::id tid_a = ProbeWorkerOsThreadId(worker_a);
    const std::thread::id tid_b = ProbeWorkerOsThreadId(worker_b);
    BOOST_REQUIRE(tid_a != tid_b);

#if defined(__linux__)
    /* 第一部分（冷启动 R3-P1-01a）：进程尚未访问任何 PendingRegistry 接口的前提下，
     * 在 owner Worker 线程自身开启全量 operator new OOM 执行首次正常关闭（含 lua_close + pin 释放），
     * 验证正常关闭路径在冷启动与 owner OOM 下零堆分配且绝不触发 std::terminate。 */
    {
        OwnerGcProbeState gc_probe{};
        gc_probe.expected_tid = tid_a;
        std::string err;
        auto vm_cold = LuaVmDomain::Create(
            worker_a, LuaVmOptions{8, 0, 0}, [&](LuaBindings& b) { InstallOwnerGcProbe(b, &gc_probe); }, &err);
        BOOST_REQUIRE_MESSAGE(vm_cold != nullptr, err);
        std::weak_ptr<LuaVmDomain::VmSharedCore> weak_cold = LuaVmDomainTestAccess::Core(vm_cold);

        ExternalWorkerPinToken owner_pin{};
        BOOST_REQUIRE(AcquireExternalWorkerPin(worker_a, owner_pin) == ExternalWorkerPinStatus::Ok);
        CompletionCollector cold_close_done;

        struct ColdOwnerCloseRes {
            LuaShutdownReport rep{};
            int owner_oom_hits{-1};
            bool ran_on_owner{false};
        };

        auto cold_res = std::make_shared<ColdOwnerCloseRes>();

        struct ColdOwnerCloseCtx {
            std::shared_ptr<LuaVmDomain> vm;
            std::thread::id expected_tid;
            std::shared_ptr<ColdOwnerCloseRes> out;

            ExternalAction Resume(const ExternalResumeInput&)
            {
                out->ran_on_owner = (std::this_thread::get_id() == expected_tid);
                {
                    ScopedLuaHostOom owner_oom(0, true);
                    out->rep = vm->RequestShutdown(0ms);
                    out->owner_oom_hits = owner_oom.Hits();
                }
                vm.reset();
                return ExternalAction::Complete();
            }

            void Destroy(ExternalDestroyReason) noexcept { vm.reset(); }
        };

        ExternalTaskOptions cold_opts{};
        cold_opts.placement = ExternalPlacement::FixedWorker;
        cold_opts.worker_pin = owner_pin;
        cold_opts.desc = "r3_p1_01_cold_owner_oom_close";
        cold_opts.on_complete = [&](const ExternalCompletionInfo& info) {
            cold_close_done.Record(info);
        };
        BOOST_REQUIRE(SubmitExternalTask(cold_opts, ColdOwnerCloseCtx{std::move(vm_cold), tid_a, cold_res}).ok);
        BOOST_REQUIRE(cold_close_done.WaitCount(1, 5000ms));
        BOOST_REQUIRE(ReleaseExternalWorkerPin(owner_pin) == ExternalWorkerPinStatus::Ok);

        BOOST_CHECK(cold_res->ran_on_owner);
        BOOST_CHECK_EQUAL(cold_res->owner_oom_hits, 0);
        BOOST_CHECK(
            cold_res->rep.drained && cold_res->rep.vm_closed && cold_res->rep.pin_released
            && !cold_res->rep.teardown_failed);
        BOOST_CHECK_EQUAL(gc_probe.gc_runs.load(std::memory_order_acquire), 1);
        BOOST_CHECK_EQUAL(gc_probe.bad_tid.load(std::memory_order_acquire), 0);
        BOOST_CHECK_EQUAL(gc_probe.bad_extraspace.load(std::memory_order_acquire), 0);
        BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == 0; }));
        BOOST_CHECK(WaitUntil([&] { return weak_cold.expired(); }));
    }

    /* 第二部分（冷启动 R3-P1-01b）：在进程尚未访问任何 PendingRegistry 接口的前提下，
     * 模拟哨兵退出 + 投递全量 OOM 直接触发 PendingRegistry 首次冷启动初始化与登记，随后重试收口。 */
    {
        OwnerGcProbeState gc_probe{};
        gc_probe.expected_tid = tid_a;
        std::string err;
        auto vm_fb = LuaVmDomain::Create(
            worker_a, LuaVmOptions{8, 0, 0, 0ms}, [&](LuaBindings& b) { InstallOwnerGcProbe(b, &gc_probe); }, &err);
        BOOST_REQUIRE_MESSAGE(vm_fb != nullptr, err);
        std::weak_ptr<LuaVmDomain::VmSharedCore> weak_fb = LuaVmDomainTestAccess::Core(vm_fb);
        BOOST_REQUIRE(LuaVmDomainTestAccess::SimulateSentinelExit(vm_fb));

        int oom_hits = 0;
        {
            ScopedLuaHostOom caller_oom(0, true);
            vm_fb->RequestShutdownAsync();
            vm_fb.reset();
            oom_hits = caller_oom.Hits();
        }
        BOOST_CHECK_GE(oom_hits, 1);
        BOOST_CHECK_EQUAL(LuaVmDomain::PendingTeardownCount(), 1u);
        BOOST_CHECK_EQUAL(gc_probe.gc_runs.load(std::memory_order_acquire), 0);
        BOOST_CHECK(!weak_fb.expired());

        (void)LuaVmDomain::RetryPendingTeardowns();
        BOOST_CHECK(WaitUntil([&] { return gc_probe.gc_runs.load(std::memory_order_acquire) == 1; }));
        BOOST_CHECK_EQUAL(gc_probe.bad_tid.load(std::memory_order_acquire), 0);
        BOOST_CHECK_EQUAL(gc_probe.bad_extraspace.load(std::memory_order_acquire), 0);
        BOOST_CHECK(WaitUntil([&] { return LuaVmDomain::PendingTeardownCount() == 0; }));
        BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == 0; }));
        BOOST_CHECK(WaitUntil([&] { return weak_fb.expired(); }));
    }

    /* 第三部分（R3-P1-02 确定性交错屏障）：线程 A fallback 投递 OOM 失败后暂停于登记前，
     * 线程 B 在 owner Worker 完成 lua_close + pin 释放 + vm_closed=true，随后放行线程 A，
     * 验证线程 A 拒绝将已关闭 VM 入链、不遗留永久自保活，且 core 可彻底销毁。 */
    {
        OwnerGcProbeState gc_probe{};
        gc_probe.expected_tid = tid_a;
        std::string err;
        auto vm_race = LuaVmDomain::Create(
            worker_a, LuaVmOptions{8, 0, 0}, [&](LuaBindings& b) { InstallOwnerGcProbe(b, &gc_probe); }, &err);
        BOOST_REQUIRE_MESSAGE(vm_race != nullptr, err);
        auto core_race = LuaVmDomainTestAccess::Core(vm_race);
        std::weak_ptr<LuaVmDomain::VmSharedCore> weak_race = core_race;
        BOOST_REQUIRE(LuaVmDomainTestAccess::SimulateSentinelExit(vm_race));

        struct BarrierState {
            std::mutex mu;
            std::condition_variable cv;
            std::atomic<bool> reached{false};
            bool release{false};
        };

        BarrierState barrier{};
        auto barrier_hook = [](void* ctx) noexcept {
            auto* b = static_cast<BarrierState*>(ctx);
            b->reached.store(true, std::memory_order_release);
            std::unique_lock<std::mutex> lock(b->mu);
            b->cv.wait_for(lock, 5000ms, [b] { return b->release; });
        };
        LuaVmDomainTestAccess::SetBeforePendingRegisterHook(vm_race, barrier_hook, &barrier);

        int thread_a_oom_hits = 0;
        std::thread thread_a([&]() {
            ScopedLuaHostOom oom_all(0, true);
            vm_race->RequestShutdownAsync();
            thread_a_oom_hits = oom_all.Hits();
        });

        BOOST_REQUIRE(WaitUntil([&] { return barrier.reached.load(std::memory_order_acquire); }));

        /* 线程 B 经 owner Worker 完成最终关闭（lua_close + pin 释放 + vm_closed=true）。 */
        ExternalWorkerPinToken helper_pin{};
        BOOST_REQUIRE(AcquireExternalWorkerPin(worker_a, helper_pin) == ExternalWorkerPinStatus::Ok);
        CompletionCollector close_done;

        struct ForceOwnerCloseCtx {
            std::shared_ptr<LuaVmDomain::VmSharedCore> core;

            ExternalAction Resume(const ExternalResumeInput&)
            {
                core->TryFinalizeVmOnOwner();
                return ExternalAction::Complete();
            }

            void Destroy(ExternalDestroyReason) noexcept {}
        };

        ExternalTaskOptions close_opts{};
        close_opts.placement = ExternalPlacement::FixedWorker;
        close_opts.worker_pin = helper_pin;
        close_opts.desc = "r3_p1_02_owner_close";
        close_opts.on_complete = [&](const ExternalCompletionInfo& info) {
            close_done.Record(info);
        };
        BOOST_REQUIRE(SubmitExternalTask(close_opts, ForceOwnerCloseCtx{core_race}).ok);
        BOOST_REQUIRE(close_done.WaitCount(1, 5000ms));
        BOOST_REQUIRE(ReleaseExternalWorkerPin(helper_pin) == ExternalWorkerPinStatus::Ok);
        BOOST_CHECK_EQUAL(gc_probe.gc_runs.load(std::memory_order_acquire), 1);
        BOOST_CHECK(vm_race->Stats().vm_closed);

        /* 放行线程 A，令其进入 RegisterPendingTeardownIfUnclosed()。 */
        {
            std::lock_guard<std::mutex> lock(barrier.mu);
            barrier.release = true;
        }
        barrier.cv.notify_all();
        thread_a.join();
        LuaVmDomainTestAccess::SetBeforePendingRegisterHook(vm_race, nullptr, nullptr);

        /* 释放全部外部强引用，校验无迟到入链、无永久自引用、仅关闭与放 pin 各一次。 */
        BOOST_CHECK_GE(thread_a_oom_hits, 1);
        BOOST_CHECK(!vm_race->Stats().teardown_failed);
        core_race.reset();
        vm_race.reset();

        BOOST_CHECK_EQUAL(gc_probe.gc_runs.load(std::memory_order_acquire), 1);
        BOOST_CHECK_EQUAL(gc_probe.bad_tid.load(std::memory_order_acquire), 0);
        BOOST_CHECK_EQUAL(gc_probe.bad_extraspace.load(std::memory_order_acquire), 0);
        BOOST_CHECK_EQUAL(LuaVmDomain::PendingTeardownCount(), 0u);
        BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == 0; }));
        BOOST_CHECK(WaitUntil([&] { return weak_race.expired(); }));
    }

    /* 第四部分（R3-P2-01 >32 轮转公平性回归）：
     * 34 个队首待关闭 VM 驻留暂停中的 Worker A，6 个队尾待关闭 VM 归属空闲 Worker B；
     * 在 Worker A 仍暂停时，两轮 RetryPendingTeardowns() 必须覆盖并关闭全部 6 个 Worker B 队尾 VM，
     * 恢复 Worker A 后全部 34 个剩余 VM 彻底收口且弱引用归零。 */
    {
        constexpr size_t kHeadCount = 34;
        constexpr size_t kTailCount = 6;
        auto probes_a = std::make_unique<OwnerGcProbeState[]>(kHeadCount);
        auto probes_b = std::make_unique<OwnerGcProbeState[]>(kTailCount);
        std::vector<std::shared_ptr<LuaVmDomain>> vms_a;
        std::vector<std::shared_ptr<LuaVmDomain>> vms_b;
        std::vector<std::weak_ptr<LuaVmDomain::VmSharedCore>> weak_a;
        std::vector<std::weak_ptr<LuaVmDomain::VmSharedCore>> weak_b;
        vms_a.reserve(kHeadCount);
        vms_b.reserve(kTailCount);

        for (size_t i = 0; i < kHeadCount; ++i) {
            probes_a[i].expected_tid = tid_a;
            std::string err;
            auto vm = LuaVmDomain::Create(
                worker_a,
                LuaVmOptions{4, 0, 0, 0ms},
                [&, i](LuaBindings& b) { InstallOwnerGcProbe(b, &probes_a[i]); },
                &err);
            BOOST_REQUIRE_MESSAGE(vm != nullptr, err);
            weak_a.push_back(LuaVmDomainTestAccess::Core(vm));
            BOOST_REQUIRE(LuaVmDomainTestAccess::SimulateSentinelExit(vm));
            vms_a.push_back(std::move(vm));
        }
        for (size_t i = 0; i < kTailCount; ++i) {
            probes_b[i].expected_tid = tid_b;
            std::string err;
            auto vm = LuaVmDomain::Create(
                worker_b,
                LuaVmOptions{4, 0, 0, 0ms},
                [&, i](LuaBindings& b) { InstallOwnerGcProbe(b, &probes_b[i]); },
                &err);
            BOOST_REQUIRE_MESSAGE(vm != nullptr, err);
            weak_b.push_back(LuaVmDomainTestAccess::Core(vm));
            BOOST_REQUIRE(LuaVmDomainTestAccess::SimulateSentinelExit(vm));
            vms_b.push_back(std::move(vm));
        }

        /* 暂停 Worker A 推进，使队首 34 个 VM 的关闭任务在 Worker A 恢复前无法完成摘链。 */
        struct PauseAState {
            std::mutex mu;
            std::condition_variable cv;
            std::atomic<bool> entered{false};
            bool release{false};
        };

        auto pause_a = std::make_shared<PauseAState>();
        ExternalWorkerPinToken pause_pin{};
        BOOST_REQUIRE(AcquireExternalWorkerPin(worker_a, pause_pin) == ExternalWorkerPinStatus::Ok);
        CompletionCollector pause_done;

        struct PauseACtx {
            std::shared_ptr<PauseAState> st;

            ExternalAction Resume(const ExternalResumeInput&)
            {
                st->entered.store(true, std::memory_order_release);
                std::unique_lock<std::mutex> lock(st->mu);
                st->cv.wait_for(lock, 15000ms, [&] { return st->release; });
                return ExternalAction::Complete();
            }

            void Destroy(ExternalDestroyReason) noexcept {}
        };

        ExternalTaskOptions popts{};
        popts.placement = ExternalPlacement::FixedWorker;
        popts.worker_pin = pause_pin;
        popts.desc = "r3_p2_01_pause_worker_a";
        popts.on_complete = [&](const ExternalCompletionInfo& info) {
            pause_done.Record(info);
        };
        BOOST_REQUIRE(SubmitExternalTask(popts, PauseACtx{pause_a}).ok);
        BOOST_REQUIRE(WaitUntil([&] { return pause_a->entered.load(std::memory_order_acquire); }));

        /* 在全量 OOM 下依序登记 34 个 Worker A + 6 个 Worker B VM，并同步释放全部外部句柄。 */
        {
            ScopedLuaHostOom oom_all(0, true);
            for (auto& vm : vms_a)
                vm->RequestShutdownAsync();
            for (auto& vm : vms_b)
                vm->RequestShutdownAsync();
            vms_a.clear();
            vms_b.clear();
        }
        BOOST_REQUIRE_EQUAL(LuaVmDomain::PendingTeardownCount(), kHeadCount + kTailCount);

        /* Worker A 仍暂停：连续两轮 RetryPendingTeardowns() 须通过轮转覆盖队尾全部 6 个 Worker B VM。 */
        (void)LuaVmDomain::RetryPendingTeardowns();
        (void)LuaVmDomain::RetryPendingTeardowns();

        auto count_gc = [](const OwnerGcProbeState* ps, size_t n) {
            size_t total = 0;
            for (size_t i = 0; i < n; ++i)
                total += static_cast<size_t>(ps[i].gc_runs.load(std::memory_order_acquire));
            return total;
        };
        BOOST_CHECK(WaitUntil([&] { return count_gc(probes_b.get(), kTailCount) == kTailCount; }));
        BOOST_CHECK(WaitUntil([&] { return LuaVmDomain::PendingTeardownCount() == kHeadCount; }));
        BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_b) == 0; }));
        for (size_t i = 0; i < kTailCount; ++i) {
            BOOST_CHECK_EQUAL(probes_b[i].bad_tid.load(std::memory_order_acquire), 0);
            BOOST_CHECK_EQUAL(probes_b[i].bad_extraspace.load(std::memory_order_acquire), 0);
            BOOST_CHECK(WaitUntil([&] { return weak_b[i].expired(); }));
        }
        BOOST_CHECK_EQUAL(count_gc(probes_a.get(), kHeadCount), 0u);

        /* 恢复 Worker A 并重试剩余项，全部 34 个 Worker A VM 彻底收口且弱引用归零。 */
        {
            std::lock_guard<std::mutex> lock(pause_a->mu);
            pause_a->release = true;
        }
        pause_a->cv.notify_all();
        BOOST_REQUIRE(pause_done.WaitCount(1, 5000ms));
        BOOST_REQUIRE(ReleaseExternalWorkerPin(pause_pin) == ExternalWorkerPinStatus::Ok);

        for (int iter = 0; iter < 4 && LuaVmDomain::PendingTeardownCount() > 0; ++iter) {
            (void)LuaVmDomain::RetryPendingTeardowns();
            std::this_thread::sleep_for(10ms);
        }
        BOOST_CHECK(WaitUntil([&] { return count_gc(probes_a.get(), kHeadCount) == kHeadCount; }));
        BOOST_CHECK(WaitUntil([&] { return LuaVmDomain::PendingTeardownCount() == 0; }));
        BOOST_CHECK(WaitUntil([&] { return GetExternalWorkerPinCount(worker_a) == 0; }));
        for (size_t i = 0; i < kHeadCount; ++i) {
            BOOST_CHECK_EQUAL(probes_a[i].bad_tid.load(std::memory_order_acquire), 0);
            BOOST_CHECK_EQUAL(probes_a[i].bad_extraspace.load(std::memory_order_acquire), 0);
            BOOST_CHECK(WaitUntil([&] { return weak_a[i].expired(); }));
        }
    }
#endif
}

BOOST_AUTO_TEST_SUITE_END()
