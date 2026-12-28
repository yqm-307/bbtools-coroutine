/**
 * @file LuaCoroutineHost.hpp
 * @brief 基于公开接口实现的真实 Lua 5.4.9 外部协程宿主适配器（零 detail 依赖）。
 *
 * 每个 LuaVmDomain 绑定单个 FixedWorker 归属凭证，同一 VM 内所有子协程均在所属
 * Worker 串行创建、恢复、关闭与析构；每条 Lua 子协程对应独立调度实体，共享同一批
 * CoSignal、CoMutex、Chan<T, 0/N> 与 CoSelect 实例，不申请原生协程栈。
 *
 * 所有 Lua 可访问状态集中保存在独立保活的 VmSharedCore 中，确保即使异步析构延迟，
 * Lua extraspace 指针在真正的 lua_close() 结束前始终有效；所有宿主 userdata 元表均设
 * __metatable 保护并用 UdBox<T> 保证 __gc 幂等销毁恰好一次。
 */
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <future>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <bbt/coroutine/ExternalContext.hpp>
#include <bbt/coroutine/ExternalSync.hpp>
#include <bbt/coroutine/coroutine.hpp>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

static_assert(LUA_VERSION_NUM == 504, "LuaCoroutineHost requires real Lua 5.4.x C headers");
static_assert(LUA_VERSION_RELEASE_NUM == 50409, "LuaCoroutineHost expects real Lua 5.4.9 C headers");

namespace bbt::co::lua_host {

using ChanInt0 = sync::Chan<int, 0>;
using ChanInt1 = sync::Chan<int, 1>;
using ChanInt64 = sync::Chan<int, 64>;
using ChanStr0 = sync::Chan<std::string, 0>;
using ChanStr1 = sync::Chan<std::string, 1>;
using ChanStr64 = sync::Chan<std::string, 64>;

enum class LuaChanKind {
    Int0 = 0,
    Int1 = 1,
    Int64 = 2,
    Str0 = 3,
    Str1 = 4,
    Str64 = 5,
};

/**
 * @brief Lua VM 内存统计与受控配额状态（由自定义 lua_Alloc 维护）。
 */
struct LuaVmMemoryState {
    std::atomic<size_t> current_bytes{0};
    std::atomic<size_t> peak_bytes{0};
    std::atomic<size_t> alloc_failures{0};
    std::atomic<size_t> limit_bytes{0};
    std::atomic<int> fail_next_allocs{0};

    static void* Alloc(void* ud, void* ptr, size_t osize, size_t nsize) noexcept
    {
        auto* self = static_cast<LuaVmMemoryState*>(ud);
        const size_t old_bytes = (ptr == nullptr) ? 0 : osize;
        if (nsize == 0) {
            if (ptr != nullptr) {
                std::free(ptr);
                self->current_bytes.fetch_sub(old_bytes, std::memory_order_relaxed);
            }
            return nullptr;
        }

        if (nsize > old_bytes) {
            int remaining = self->fail_next_allocs.load(std::memory_order_acquire);
            while (remaining > 0) {
                if (self->fail_next_allocs.compare_exchange_weak(
                        remaining, remaining - 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    self->alloc_failures.fetch_add(1, std::memory_order_relaxed);
                    return nullptr;
                }
            }
            const size_t limit = self->limit_bytes.load(std::memory_order_acquire);
            if (limit > 0) {
                const size_t cur = self->current_bytes.load(std::memory_order_relaxed);
                const size_t delta = nsize - old_bytes;
                if (delta > limit || cur > limit - delta) {
                    self->alloc_failures.fetch_add(1, std::memory_order_relaxed);
                    return nullptr;
                }
            }
        }

        void* next = std::realloc(ptr, nsize);
        if (next == nullptr) {
            self->alloc_failures.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }

        size_t updated = 0;
        if (nsize >= old_bytes) {
            updated = self->current_bytes.fetch_add(nsize - old_bytes, std::memory_order_relaxed) + (nsize - old_bytes);
        } else {
            updated = self->current_bytes.fetch_sub(old_bytes - nsize, std::memory_order_relaxed) - (old_bytes - nsize);
        }
        size_t prev_peak = self->peak_bytes.load(std::memory_order_relaxed);
        while (updated > prev_peak
               && !self->peak_bytes.compare_exchange_weak(prev_peak, updated, std::memory_order_relaxed)) {
        }
        return next;
    }
};

struct LuaVmOptions {
    size_t max_inflight_tasks{256};
    size_t memory_limit_bytes{0};
    int default_instruction_budget{0};
    std::chrono::milliseconds dtor_wait_timeout{5000};
};

struct LuaTaskOptions {
    std::string name{"lua_coro"};
    int instruction_budget{-1};
    bool fail_on_delivery_error{true};
    std::function<void(const ExternalCompletionInfo&)> on_complete;
};

struct LuaVmStatsSnapshot {
    uint64_t submitted_tasks{0};
    uint64_t completed_tasks{0};
    uint64_t failed_tasks{0};
    uint64_t resume_slices{0};
    uint64_t delivery_confirmed{0};
    uint64_t delivery_failed{0};
    uint64_t close_errors{0};
    uint64_t budget_exhausted{0};
    size_t active_tasks{0};
    size_t lua_alloc_bytes{0};
    size_t lua_peak_bytes{0};
    size_t lua_gc_bytes{0};
    size_t lua_alloc_failures{0};
    bool vm_closed{false};
    bool teardown_failed{false};
};

struct LuaShutdownReport {
    bool drained{false};
    size_t pending_tasks{0};
    bool vm_closed{false};
    bool pin_released{false};
    bool teardown_failed{false};
};

struct LuaTaskResult {
    bool ok{false};
    detail::CoroutineId id{BBT_COROUTINE_INVALID_COROUTINE_ID};
    ExternalCancelToken cancel_token{};
    std::string error{};
};

class LuaVmDomain;

/**
 * @brief 将非平凡 C++ 对象与独立生命周期标记分离，保证 Lua userdata 的 __gc 幂等销毁恰好一次。
 */
template <class T> struct UdBox {
    bool alive{false};
    alignas(T) unsigned char storage[sizeof(T)];

    template <class... Args> void Construct(Args&&... args)
    {
        ::new (static_cast<void*>(storage)) T(std::forward<Args>(args)...);
        alive = true;
    }

    T* Get() noexcept { return alive ? std::launder(reinterpret_cast<T*>(storage)) : nullptr; }

    void DestroyOnce() noexcept
    {
        if (alive) {
            alive = false;
            std::launder(reinterpret_cast<T*>(storage))->~T();
        }
    }
};

/**
 * @brief 仅在所属 Worker 的受保护 Lua 边界内使用的全局绑定助手。
 */
class LuaBindings {
public:
    explicit LuaBindings(lua_State* L) noexcept
        : m_L(L)
    {
    }

    void SetSignal(const char* global_name, const sync::CoSignal::SPtr& signal);
    void SetMutex(const char* global_name, const sync::CoMutex::SPtr& mutex);
    void SetChan(const char* global_name, const ChanInt0::SPtr& ch);
    void SetChan(const char* global_name, const ChanInt1::SPtr& ch);
    void SetChan(const char* global_name, const ChanInt64::SPtr& ch);
    void SetChan(const char* global_name, const ChanStr0::SPtr& ch);
    void SetChan(const char* global_name, const ChanStr1::SPtr& ch);
    void SetChan(const char* global_name, const ChanStr64::SPtr& ch);
    void SetInt(const char* global_name, lua_Integer value);
    void SetString(const char* global_name, const std::string& value);
    void SetCFunction(const char* global_name, lua_CFunction fn);

    lua_State* RawState() const noexcept { return m_L; }

private:
    lua_State* m_L;
};

/**
 * @brief 单个 Lua 5.4.9 VM 执行域（固定绑定到一个 Worker，托管多条独立 Lua 协程）。
 */
class LuaVmDomain {
public:
    static constexpr const char* kMtSignal = "bbt.Signal";
    static constexpr const char* kMtMutex = "bbt.Mutex";
    static constexpr const char* kMtLease = "bbt.MutexLease";
    static constexpr const char* kMtChan = "bbt.Chan";

    using ChanVariant =
        std::variant<ChanInt0::SPtr, ChanInt1::SPtr, ChanInt64::SPtr, ChanStr0::SPtr, ChanStr1::SPtr, ChanStr64::SPtr>;

    struct SignalUd {
        sync::CoSignal::SPtr signal;
    };

    struct MutexUd {
        sync::CoMutex::SPtr mutex;
    };

    /**
     * 仅存任务与租约编号，不在 Lua GC 中直接持有 ExternalMutexLease；
     * 真实锁租约由任务析构与关闭路径确定性释放。
     */
    struct LeaseUd {
        detail::CoroutineId owner_task_id{BBT_COROUTINE_INVALID_COROUTINE_ID};
        uint64_t lease_id{0};
    };

    struct ChanUd {
        LuaChanKind kind{LuaChanKind::Int0};
        ChanVariant chan;
    };

    enum class YieldKind {
        None = 0,
        Ready = 1,
        Wait = 2,
    };

    enum class PendingOp {
        None = 0,
        Sleep = 1,
        Signal = 2,
        MutexLock = 3,
        ChanRead = 4,
        ChanWrite = 5,
        Select = 6,
    };

    struct SelectBranchMeta {
        bool is_write{false};
        LuaChanKind kind{LuaChanKind::Int0};
    };

    struct ParsedSelectCase {
        bool is_write{false};
        LuaChanKind kind{LuaChanKind::Int0};
        ChanVariant chan;
        int int_val{0};
        std::string str_val;
    };

    using ReceiveValidator =
        std::function<bool(const std::string& str_val, int int_val, bool is_str, std::string& err)>;

    struct VmSharedCore;

    struct SlotRecord {
        detail::CoroutineId id{BBT_COROUTINE_INVALID_COROUTINE_ID};
        ExternalCancelToken token{};
        std::atomic<bool> released{false};
        bool terminal{false};
        bool cancel_issued{false};
        bool in_list{false};
        std::list<std::shared_ptr<SlotRecord>>::iterator list_it{};
    };

    struct TaskState {
        std::shared_ptr<VmSharedCore> core;
        std::string script;
        std::string name;
        int instruction_budget{0};
        bool fail_on_delivery_error{true};

        detail::CoroutineId id{BBT_COROUTINE_INVALID_COROUTINE_ID};
        lua_State* co_L{nullptr};
        int thread_ref{LUA_NOREF};
        bool closing{false};
        bool had_resume_error{false};
        int resume_error_rc{LUA_OK};
        int resume_error_type{LUA_TNONE};
        const void* resume_error_ptr{nullptr};
        bool resume_error_bool{false};
        bool resume_error_is_int{false};
        lua_Integer resume_error_int{0};
        lua_Number resume_error_num{0};
        const char* resume_error_str_ptr{nullptr};
        size_t resume_error_str_len{0};
        std::string resume_error_msg;

        YieldKind yield_kind{YieldKind::None};
        PendingOp pending_op{PendingOp::None};
        LuaChanKind pending_chan_kind{LuaChanKind::Int0};
        std::vector<SelectBranchMeta> pending_select_meta;
        std::vector<ParsedSelectCase> select_scratch;
        ExternalWaitRequest pending_wait;
        std::string error_scratch;
        std::string close_error;

        uint64_t next_lease_id{1};
        std::unordered_map<uint64_t, ExternalMutexLease> held_leases;
    };

    /**
     * @brief 由 LuaVmDomain、受管任务及异步析构清理任务共同保活的核心宿主状态。
     *
     * Lua extraspace 指向 VmSharedCore*（而非 LuaVmDomain*），保证即使宿主句柄析构或
     * 等待超时，在真正的 lua_close() 完成前 extraspace 指针与全部回调依赖始终有效。
     */
    struct VmSharedCore : std::enable_shared_from_this<VmSharedCore> {
        /* lightuserdata 注册表键零分配，OOM 与 Destroy 期间恒安全。 */
        static inline char kManagedYieldTag = 0;
        static inline char kManagedThreadsRegKey = 0;
        static inline char kOrigResumeRegKey = 0;
        static inline char kOrigCloseRegKey = 0;

        /**
         * @brief 进程级侵入式待收口登记表（静态 BSS 原地构造零堆分配，且不随静态析构销毁）。
         *
         * 严格锁序：始终先取 core->mutex，再取 PendingRegistry().mutex（绝不反向加锁）；
         * RetryPendingTeardowns() 仅持 reg.mutex 做固定栈批次快照与队尾轮转，解锁后再操作各 core。
         */
        struct PendingTeardownRegistry {
            std::mutex mutex;
            VmSharedCore* head{nullptr};
            VmSharedCore* tail{nullptr};
            size_t count{0};
        };

        struct ImmortalPendingRegistryHolder {
            alignas(PendingTeardownRegistry) unsigned char storage[sizeof(PendingTeardownRegistry)];

            ImmortalPendingRegistryHolder() noexcept { ::new (static_cast<void*>(storage)) PendingTeardownRegistry(); }

            /* 进程生命期内不析构，避免 __cxa_finalize 期间与滞后线程产生静态析构顺序竞争。 */
            ~ImmortalPendingRegistryHolder() noexcept = default;

            PendingTeardownRegistry& Get() noexcept
            {
                return *std::launder(reinterpret_cast<PendingTeardownRegistry*>(storage));
            }
        };

        static PendingTeardownRegistry& PendingRegistry() noexcept
        {
            static ImmortalPendingRegistryHolder holder;
            return holder.Get();
        }

        VmSharedCore(detail::ProcesserId worker_id, LuaVmOptions opts)
            : worker_id(worker_id)
            , options(opts)
        {
            memory.limit_bytes.store(opts.memory_limit_bytes, std::memory_order_release);
        }

        VmSharedCore(const VmSharedCore&) = delete;
        VmSharedCore& operator=(const VmSharedCore&) = delete;
        VmSharedCore(VmSharedCore&&) = delete;
        VmSharedCore& operator=(VmSharedCore&&) = delete;

        bool IsReadyToFinalizeLocked() const noexcept
        {
            return shutting_down.load(std::memory_order_acquire) && active_tasks == 0 && active_lua_calls == 0
                   && !finalizing && !vm_closed.load(std::memory_order_acquire);
        }

        bool IsReadyToFinalize() noexcept
        {
            std::lock_guard<std::mutex> lock(mutex);
            return IsReadyToFinalizeLocked();
        }

        void LinkIntoPendingRegistryLocked(PendingTeardownRegistry& reg) noexcept
        {
            if (in_pending_teardown)
                return;
            in_pending_teardown = true;
            pending_prev = reg.tail;
            pending_next = nullptr;
            if (reg.tail)
                reg.tail->pending_next = this;
            else
                reg.head = this;
            reg.tail = this;
            ++reg.count;
            pending_self_keepalive = shared_from_this();
        }

        std::shared_ptr<VmSharedCore> UnlinkFromPendingRegistryLocked(PendingTeardownRegistry& reg) noexcept
        {
            if (!in_pending_teardown)
                return {};
            if (pending_prev)
                pending_prev->pending_next = pending_next;
            else
                reg.head = pending_next;
            if (pending_next)
                pending_next->pending_prev = pending_prev;
            else
                reg.tail = pending_prev;
            pending_prev = nullptr;
            pending_next = nullptr;
            in_pending_teardown = false;
            if (reg.count > 0)
                --reg.count;
            return std::move(pending_self_keepalive);
        }

        /**
         * @brief 在统一锁序（core->mutex -> reg.mutex）下原子校验未关闭并登记自保活，杜绝已关闭 VM 迟到入链。
         */
        void RegisterPendingTeardownIfUnclosed() noexcept
        {
            std::lock_guard<std::mutex> core_lock(mutex);
            if (vm_closed.load(std::memory_order_acquire) || finalizing)
                return;
            teardown_failed.store(true, std::memory_order_release);
            auto& reg = PendingRegistry();
            std::lock_guard<std::mutex> reg_lock(reg.mutex);
            LinkIntoPendingRegistryLocked(reg);
        }

        /**
         * @brief 若 VM 已关闭且仍在待关闭链表中，在统一锁序下摘链并于锁外释放自保活引用。
         */
        void UnregisterPendingTeardownIfClosed() noexcept
        {
            std::shared_ptr<VmSharedCore> drop_outside_lock;
            {
                std::lock_guard<std::mutex> core_lock(mutex);
                if (!vm_closed.load(std::memory_order_acquire) || !in_pending_teardown)
                    return;
                auto& reg = PendingRegistry();
                std::lock_guard<std::mutex> reg_lock(reg.mutex);
                drop_outside_lock = UnlinkFromPendingRegistryLocked(reg);
            }
        }

        struct ScopedLuaCall {
            std::shared_ptr<VmSharedCore> core;
            bool entered{false};

            explicit ScopedLuaCall(VmSharedCore& owner) noexcept
            {
                {
                    std::lock_guard<std::mutex> lock(owner.mutex);
                    ++owner.active_lua_calls;
                }
                core = owner.shared_from_this();
                entered = true;
            }

            ScopedLuaCall(const ScopedLuaCall&) = delete;
            ScopedLuaCall& operator=(const ScopedLuaCall&) = delete;

            ~ScopedLuaCall() noexcept
            {
                if (!entered || !core)
                    return;
                bool should_finalize = false;
                {
                    std::lock_guard<std::mutex> lock(core->mutex);
                    if (core->active_lua_calls > 0)
                        --core->active_lua_calls;
                    should_finalize = core->IsReadyToFinalizeLocked();
                }
                if (should_finalize && std::this_thread::get_id() == core->owner_thread_id)
                    core->TryFinalizeVmOnOwner();
            }
        };

        struct ScopedCurrentTask {
            VmSharedCore& core;
            TaskState* prev{nullptr};

            ScopedCurrentTask(VmSharedCore& owner, TaskState* next) noexcept
                : core(owner)
                , prev(owner.current_task)
            {
                core.current_task = next;
            }

            ~ScopedCurrentTask() noexcept { core.current_task = prev; }
        };

        static VmSharedCore* GetCoreFromExtraSpace(lua_State* th) noexcept
        {
            if (!th)
                return nullptr;
            VmSharedCore* core = nullptr;
            std::memcpy(&core, lua_getextraspace(th), sizeof(core));
            return core;
        }

        static std::string ReadStackErrorNoAlloc(lua_State* th, int idx, const char* fallback) noexcept
        {
            try {
                if (th && lua_gettop(th) > 0 && lua_type(th, idx) == LUA_TSTRING) {
                    size_t len = 0;
                    const char* s = lua_tolstring(th, idx, &len);
                    if (s)
                        return std::string(s, len);
                }
                return fallback ? std::string(fallback) : std::string("lua error");
            } catch (...) {
                return {};
            }
        }

        static const char* ChannelStatusName(ExternalChannelStatus status) noexcept
        {
            switch (status) {
            case ExternalChannelStatus::Ok:
                return "ok";
            case ExternalChannelStatus::Closed:
                return "closed";
            case ExternalChannelStatus::TimedOut:
                return "timeout";
            case ExternalChannelStatus::Cancelled:
                return "cancelled";
            case ExternalChannelStatus::Unavailable:
                return "unavailable";
            default:
                return "failed";
            }
        }

        static const char* MutexUnlockStatusName(ExternalMutexUnlockStatus status) noexcept
        {
            switch (status) {
            case ExternalMutexUnlockStatus::Ok:
                return "ok";
            case ExternalMutexUnlockStatus::AlreadyReleased:
                return "already_released";
            case ExternalMutexUnlockStatus::WrongCoroutine:
                return "wrong_coroutine";
            default:
                return "invalid_lease";
            }
        }

        static const char* MutexTryStatusName(ExternalMutexTryStatus status) noexcept
        {
            switch (status) {
            case ExternalMutexTryStatus::Acquired:
                return "ok";
            case ExternalMutexTryStatus::Busy:
                return "busy";
            case ExternalMutexTryStatus::ReentryRejected:
                return "reentry";
            case ExternalMutexTryStatus::InvalidContext:
                return "invalid_context";
            default:
                return "invalid_mutex";
            }
        }

        static void InstructionBudgetHook(lua_State* th, lua_Debug*)
        {
            VmSharedCore* core = GetCoreFromExtraSpace(th);
            if (core && core->current_task)
                core->budget_exhausted.fetch_add(1, std::memory_order_relaxed);
            luaL_error(th, "lua instruction budget exhausted");
        }

        static int ContinueAfterYield(lua_State*, int, lua_KContext ctx) { return static_cast<int>(ctx); }

        static int LuaGuardedCoroutineResume(lua_State* th)
        {
            lua_State* target = lua_tothread(th, 1);
            if (target != nullptr) {
                lua_rawgetp(th, LUA_REGISTRYINDEX, &kManagedThreadsRegKey);
                lua_pushvalue(th, 1);
                lua_rawget(th, -2);
                const bool is_managed = lua_toboolean(th, -1) != 0;
                lua_pop(th, 2);
                if (is_managed)
                    return luaL_error(th, "cannot call coroutine.resume on scheduler-managed Lua coroutine");
            }
            lua_rawgetp(th, LUA_REGISTRYINDEX, &kOrigResumeRegKey);
            lua_insert(th, 1);
            lua_call(th, lua_gettop(th) - 1, LUA_MULTRET);
            return lua_gettop(th);
        }

        static int LuaGuardedCoroutineClose(lua_State* th)
        {
            lua_State* target = lua_tothread(th, 1);
            if (target != nullptr) {
                lua_rawgetp(th, LUA_REGISTRYINDEX, &kManagedThreadsRegKey);
                lua_pushvalue(th, 1);
                lua_rawget(th, -2);
                const bool is_managed = lua_toboolean(th, -1) != 0;
                lua_pop(th, 2);
                if (is_managed)
                    return luaL_error(th, "cannot call coroutine.close on scheduler-managed Lua coroutine");
            }
            lua_rawgetp(th, LUA_REGISTRYINDEX, &kOrigCloseRegKey);
            lua_insert(th, 1);
            lua_call(th, lua_gettop(th) - 1, LUA_MULTRET);
            return lua_gettop(th);
        }

        static int LuaSignalGc(lua_State* th)
        {
            auto* box = static_cast<UdBox<SignalUd>*>(luaL_testudata(th, 1, kMtSignal));
            if (box)
                box->DestroyOnce();
            return 0;
        }

        static int LuaMutexGc(lua_State* th)
        {
            auto* box = static_cast<UdBox<MutexUd>*>(luaL_testudata(th, 1, kMtMutex));
            if (box)
                box->DestroyOnce();
            return 0;
        }

        static int LuaChanGc(lua_State* th)
        {
            auto* box = static_cast<UdBox<ChanUd>*>(luaL_testudata(th, 1, kMtChan));
            if (box)
                box->DestroyOnce();
            return 0;
        }

        static int LuaSignalNotify(lua_State* th)
        {
            auto* box = static_cast<UdBox<SignalUd>*>(luaL_testudata(th, 1, kMtSignal));
            SignalUd* ud = box ? box->Get() : nullptr;
            if (!ud || !ud->signal)
                return luaL_error(th, "invalid or finalized signal handle");
            ud->signal->Notify();
            return 0;
        }

        static int LuaSignalWait(lua_State* th)
        {
            const bool has_timeout = (lua_gettop(th) >= 2 && !lua_isnil(th, 2));
            const lua_Integer timeout_ms = has_timeout ? lua_tointeger(th, 2) : 0;
            const int yieldable = lua_isyieldable(th);
            auto* box = static_cast<UdBox<SignalUd>*>(luaL_testudata(th, 1, kMtSignal));
            SignalUd* ud = box ? box->Get() : nullptr;
            const char* err_cstr = nullptr;
            {
                VmSharedCore* core = GetCoreFromExtraSpace(th);
                TaskState* task = core ? core->current_task : nullptr;
                if (!task || task->co_L != th) {
                    err_cstr = "signal:wait requires top-level managed Lua coroutine";
                } else if (task->closing) {
                    err_cstr = "cannot wait during coroutine close";
                } else if (!yieldable) {
                    err_cstr = "cannot yield across C-call boundary";
                } else if (!ud || !ud->signal) {
                    err_cstr = "invalid or finalized signal handle";
                } else {
                    try {
                        WaitOptions opts{};
                        if (has_timeout)
                            opts.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
                        task->pending_wait = ExternalWaitSignal(ud->signal, opts);
                        task->yield_kind = YieldKind::Wait;
                        task->pending_op = PendingOp::Signal;
                    } catch (const std::exception& ex) {
                        try {
                            task->error_scratch = ex.what();
                            err_cstr = task->error_scratch.c_str();
                        } catch (...) {
                            err_cstr = "signal wait preparation failed";
                        }
                    } catch (...) {
                        err_cstr = "signal wait preparation failed";
                    }
                }
            }
            if (err_cstr != nullptr)
                return luaL_error(th, "%s", err_cstr);
            lua_pushlightuserdata(th, &kManagedYieldTag);
            return lua_yieldk(th, 1, 1, &ContinueAfterYield);
        }

        static int LuaLeaseUnlock(lua_State* th)
        {
            auto* ud = static_cast<LeaseUd*>(luaL_testudata(th, 1, kMtLease));
            const char* status_name = "invalid_lease";
            {
                VmSharedCore* core = GetCoreFromExtraSpace(th);
                TaskState* task = core ? core->current_task : nullptr;
                if (ud && task) {
                    if (ud->owner_task_id != task->id) {
                        status_name = "wrong_coroutine";
                    } else {
                        auto it = task->held_leases.find(ud->lease_id);
                        if (it == task->held_leases.end()) {
                            status_name = "already_released";
                        } else {
                            const auto rc = it->second.Unlock();
                            status_name = MutexUnlockStatusName(rc);
                            if (rc == ExternalMutexUnlockStatus::Ok || rc == ExternalMutexUnlockStatus::AlreadyReleased)
                                task->held_leases.erase(it);
                        }
                    }
                }
            }
            lua_pushstring(th, status_name);
            return 1;
        }

        static int LuaLeaseValid(lua_State* th)
        {
            auto* ud = static_cast<LeaseUd*>(luaL_testudata(th, 1, kMtLease));
            bool valid = false;
            {
                VmSharedCore* core = GetCoreFromExtraSpace(th);
                TaskState* task = core ? core->current_task : nullptr;
                if (ud && task && ud->owner_task_id == task->id) {
                    auto it = task->held_leases.find(ud->lease_id);
                    valid = (it != task->held_leases.end() && it->second.Valid());
                }
            }
            lua_pushboolean(th, valid ? 1 : 0);
            return 1;
        }

        struct ProtectedLeasePushArg {
            detail::CoroutineId owner_id;
            uint64_t lease_id;
        };

        static int ProtectedPushLeaseResult(lua_State* th)
        {
            auto* arg = static_cast<ProtectedLeasePushArg*>(lua_touserdata(th, 1));
            lua_pushliteral(th, "ok");
            auto* ud = static_cast<LeaseUd*>(lua_newuserdatauv(th, sizeof(LeaseUd), 0));
            ud->owner_task_id = arg->owner_id;
            ud->lease_id = arg->lease_id;
            luaL_setmetatable(th, kMtLease);
            return 2;
        }

        struct ProtectedStatusPushArg {
            const char* first{nullptr};
            const char* second{nullptr};
            size_t second_len{0};
            bool push_nil_second{false};
        };

        static int ProtectedPushStatusValues(lua_State* th)
        {
            auto* arg = static_cast<ProtectedStatusPushArg*>(lua_touserdata(th, 1));
            lua_pushstring(th, arg->first ? arg->first : "failed");
            if (arg->second != nullptr) {
                lua_pushlstring(th, arg->second, arg->second_len);
                return 2;
            }
            if (arg->push_nil_second) {
                lua_pushnil(th);
                return 2;
            }
            return 1;
        }

        static bool PushStatusProtected(
            lua_State* th,
            const char* first,
            bool push_nil_second = false,
            const std::string* second_str = nullptr) noexcept
        {
            ProtectedStatusPushArg arg{};
            arg.first = first;
            arg.push_nil_second = push_nil_second;
            if (second_str != nullptr) {
                arg.second = second_str->data();
                arg.second_len = second_str->size();
            }
            const int nres = (second_str != nullptr || push_nil_second) ? 2 : 1;
            lua_pushcfunction(th, &ProtectedPushStatusValues);
            lua_pushlightuserdata(th, &arg);
            if (lua_pcall(th, 1, nres, 0) != LUA_OK) {
                if (lua_gettop(th) > 0)
                    lua_pop(th, 1);
                return false;
            }
            return true;
        }

        static int LuaMutexTryLock(lua_State* th)
        {
            auto* box = static_cast<UdBox<MutexUd>*>(luaL_testudata(th, 1, kMtMutex));
            MutexUd* ud = box ? box->Get() : nullptr;
            const char* status_name = "invalid_mutex";
            bool acquired = false;
            uint64_t lease_id = 0;
            detail::CoroutineId owner_id = BBT_COROUTINE_INVALID_COROUTINE_ID;
            {
                VmSharedCore* core = GetCoreFromExtraSpace(th);
                TaskState* task = core ? core->current_task : nullptr;
                if (!task) {
                    status_name = "invalid_context";
                } else if (!ud || !ud->mutex) {
                    status_name = "invalid_mutex";
                } else {
                    try {
                        ExternalMutexLease lease;
                        const auto rc = TryLockExternalMutex(ud->mutex, lease);
                        status_name = MutexTryStatusName(rc);
                        if (rc == ExternalMutexTryStatus::Acquired) {
                            lease_id = task->next_lease_id++;
                            owner_id = task->id;
                            task->held_leases.emplace(lease_id, std::move(lease));
                            acquired = true;
                        }
                    } catch (...) {
                        status_name = "failed";
                    }
                }
            }
            if (!acquired) {
                lua_pushstring(th, status_name);
                lua_pushnil(th);
                return 2;
            }
            ProtectedLeasePushArg arg{owner_id, lease_id};
            lua_pushcfunction(th, &ProtectedPushLeaseResult);
            lua_pushlightuserdata(th, &arg);
            if (lua_pcall(th, 1, 2, 0) != LUA_OK) {
                {
                    VmSharedCore* core = GetCoreFromExtraSpace(th);
                    TaskState* task = core ? core->current_task : nullptr;
                    if (task)
                        task->held_leases.erase(lease_id);
                }
                if (lua_gettop(th) > 0)
                    lua_pop(th, 1);
                lua_pushliteral(th, "failed");
                lua_pushnil(th);
                return 2;
            }
            return 2;
        }

        static int LuaMutexLockImpl(lua_State* th, bool timed)
        {
            const lua_Integer ms = timed ? lua_tointeger(th, 2) : 0;
            const int yieldable = lua_isyieldable(th);
            auto* box = static_cast<UdBox<MutexUd>*>(luaL_testudata(th, 1, kMtMutex));
            MutexUd* ud = box ? box->Get() : nullptr;
            const char* err_cstr = nullptr;
            {
                VmSharedCore* core = GetCoreFromExtraSpace(th);
                TaskState* task = core ? core->current_task : nullptr;
                if (!task || task->co_L != th) {
                    err_cstr = "mutex:lock requires top-level managed Lua coroutine";
                } else if (task->closing) {
                    err_cstr = "cannot wait during coroutine close";
                } else if (!yieldable) {
                    err_cstr = "cannot yield across C-call boundary";
                } else if (!ud || !ud->mutex) {
                    err_cstr = "invalid or finalized mutex handle";
                } else {
                    try {
                        if (timed) {
                            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
                            task->pending_wait = ExternalWaitMutexTryLock(ud->mutex, deadline);
                        } else {
                            task->pending_wait = ExternalWaitMutexLock(ud->mutex);
                        }
                        task->yield_kind = YieldKind::Wait;
                        task->pending_op = PendingOp::MutexLock;
                    } catch (const std::exception& ex) {
                        try {
                            task->error_scratch = ex.what();
                            err_cstr = task->error_scratch.c_str();
                        } catch (...) {
                            err_cstr = "mutex wait preparation failed";
                        }
                    } catch (...) {
                        err_cstr = "mutex wait preparation failed";
                    }
                }
            }
            if (err_cstr != nullptr)
                return luaL_error(th, "%s", err_cstr);
            lua_pushlightuserdata(th, &kManagedYieldTag);
            return lua_yieldk(th, 1, 2, &ContinueAfterYield);
        }

        static int LuaMutexLock(lua_State* th) { return LuaMutexLockImpl(th, false); }

        static int LuaMutexTryLockFor(lua_State* th) { return LuaMutexLockImpl(th, true); }

        struct ProtectedDeliverArg {
            VmSharedCore* core{nullptr};
            bool is_string{false};
            int int_val{0};
            const std::string* str_val{nullptr};
            bool as_select_table{false};
            int select_index{-1};
            std::string* err_out{nullptr};
        };

        static int ProtectedPushConvertedValue(lua_State* th)
        {
            auto* arg = static_cast<ProtectedDeliverArg*>(lua_touserdata(th, 1));
            bool rejected = false;
            /* 全部锁、shared_ptr 快照与 validator 调用均封闭在单个 try/catch 作用域内，
             * 绝不允许任何 C++ 异常穿越 C Lua 调用帧；离开作用域后再进入 lua_error。 */
            {
                try {
                    if (arg && arg->core) {
                        std::shared_ptr<const ReceiveValidator> validator;
                        {
                            std::lock_guard<std::mutex> lock(arg->core->validator_mutex);
                            validator = arg->core->receive_validator;
                        }
                        if (validator && *validator) {
                            std::string local_err;
                            const bool ok = (*validator)(
                                arg->is_string && arg->str_val ? *arg->str_val : std::string(),
                                arg->int_val,
                                arg->is_string,
                                local_err);
                            if (!ok) {
                                rejected = true;
                                if (arg->err_out) {
                                    *arg->err_out =
                                        local_err.empty() ? "receive converter rejected value" : std::move(local_err);
                                }
                            }
                        }
                    }
                } catch (const std::exception& ex) {
                    rejected = true;
                    if (arg && arg->err_out) {
                        try {
                            *arg->err_out = ex.what();
                        } catch (...) {
                        }
                    }
                } catch (...) {
                    rejected = true;
                    if (arg && arg->err_out) {
                        try {
                            *arg->err_out = "receive converter threw exception";
                        } catch (...) {
                        }
                    }
                }
            }
            if (rejected) {
                if (arg && arg->err_out && !arg->err_out->empty())
                    lua_pushlstring(th, arg->err_out->data(), arg->err_out->size());
                else
                    lua_pushliteral(th, "receive converter rejected value");
                return lua_error(th);
            }

            if (arg->as_select_table) {
                lua_createtable(th, 0, 5);
                lua_pushliteral(th, "selected");
                lua_setfield(th, -2, "status");
                lua_pushinteger(th, arg->select_index);
                lua_setfield(th, -2, "index");
                lua_pushboolean(th, 0);
                lua_setfield(th, -2, "closed");
                lua_pushboolean(th, 1);
                lua_setfield(th, -2, "has_value");
                if (arg->is_string)
                    lua_pushlstring(th, arg->str_val->data(), arg->str_val->size());
                else
                    lua_pushinteger(th, arg->int_val);
                lua_setfield(th, -2, "value");
                return 1;
            }

            lua_pushliteral(th, "ok");
            if (arg->is_string)
                lua_pushlstring(th, arg->str_val->data(), arg->str_val->size());
            else
                lua_pushinteger(th, arg->int_val);
            return 2;
        }

        template <class TItem, int Max>
        int DeliverReadResultToStack(
            lua_State* th,
            TaskState& task,
            ExternalChannelReadResult<TItem, Max>& res,
            bool& out_abort_task,
            std::string& out_abort_err)
        {
            out_abort_task = false;
            if (res.status != ExternalChannelStatus::Ok || !res.delivery.has_value() || !res.delivery->Valid()) {
                if (!PushStatusProtected(th, ChannelStatusName(res.status), true)) {
                    out_abort_task = true;
                    out_abort_err = "lua OOM pushing channel status";
                    return 0;
                }
                return 2;
            }

            auto& delivery = *res.delivery;
            std::string validator_err;
            ProtectedDeliverArg arg{};
            arg.core = this;
            arg.as_select_table = false;
            arg.err_out = &validator_err;
            if constexpr (std::is_same_v<TItem, std::string>) {
                arg.is_string = true;
                arg.str_val = &delivery.ValueRef();
            } else {
                arg.is_string = false;
                arg.int_val = delivery.ValueRef();
            }

            lua_pushcfunction(th, &ProtectedPushConvertedValue);
            lua_pushlightuserdata(th, &arg);
            const int rc = lua_pcall(th, 1, 2, 0);
            if (rc == LUA_OK) {
                delivery.Confirm();
                delivery_confirmed.fetch_add(1, std::memory_order_relaxed);
                return 2;
            }

            delivery.Fail();
            delivery_failed.fetch_add(1, std::memory_order_relaxed);
            out_abort_err = ReadStackErrorNoAlloc(
                th, -1, validator_err.empty() ? "lua delivery conversion failed" : validator_err.c_str());
            if (lua_gettop(th) > 0)
                lua_pop(th, 1);
            if (task.fail_on_delivery_error) {
                out_abort_task = true;
                return 0;
            }
            if (!PushStatusProtected(th, "delivery_failed", false, &out_abort_err)) {
                out_abort_task = true;
                return 0;
            }
            return 2;
        }

        static int LuaChanClose(lua_State* th)
        {
            auto* box = static_cast<UdBox<ChanUd>*>(luaL_testudata(th, 1, kMtChan));
            ChanUd* ud = box ? box->Get() : nullptr;
            if (!ud)
                return luaL_error(th, "invalid or finalized channel handle");
            std::visit(
                [](const auto& ch) {
                    if (ch)
                        ch->Close();
                },
                ud->chan);
            return 0;
        }

        static int LuaChanIsClosed(lua_State* th)
        {
            auto* box = static_cast<UdBox<ChanUd>*>(luaL_testudata(th, 1, kMtChan));
            ChanUd* ud = box ? box->Get() : nullptr;
            if (!ud)
                return luaL_error(th, "invalid or finalized channel handle");
            const bool closed = std::visit([](const auto& ch) { return ch ? ch->IsClosed() : true; }, ud->chan);
            lua_pushboolean(th, closed ? 1 : 0);
            return 1;
        }

        static int LuaChanRead(lua_State* th)
        {
            const int yieldable = lua_isyieldable(th);
            auto* box = static_cast<UdBox<ChanUd>*>(luaL_testudata(th, 1, kMtChan));
            ChanUd* ud = box ? box->Get() : nullptr;
            const char* err_cstr = nullptr;
            {
                VmSharedCore* core = GetCoreFromExtraSpace(th);
                TaskState* task = core ? core->current_task : nullptr;
                if (!task || task->co_L != th) {
                    err_cstr = "chan:read requires top-level managed Lua coroutine";
                } else if (task->closing) {
                    err_cstr = "cannot wait during coroutine close";
                } else if (!yieldable) {
                    err_cstr = "cannot yield across C-call boundary";
                } else if (!ud) {
                    err_cstr = "invalid or finalized channel handle";
                } else {
                    try {
                        task->pending_chan_kind = ud->kind;
                        task->pending_wait =
                            std::visit([](const auto& ch) { return ExternalWaitChanRead(ch); }, ud->chan);
                        task->yield_kind = YieldKind::Wait;
                        task->pending_op = PendingOp::ChanRead;
                    } catch (const std::exception& ex) {
                        try {
                            task->error_scratch = ex.what();
                            err_cstr = task->error_scratch.c_str();
                        } catch (...) {
                            err_cstr = "chan read preparation failed";
                        }
                    } catch (...) {
                        err_cstr = "chan read preparation failed";
                    }
                }
            }
            if (err_cstr != nullptr)
                return luaL_error(th, "%s", err_cstr);
            lua_pushlightuserdata(th, &kManagedYieldTag);
            return lua_yieldk(th, 1, 2, &ContinueAfterYield);
        }

        static int LuaChanTryRead(lua_State* th)
        {
            const bool has_timeout = (lua_gettop(th) >= 2 && !lua_isnil(th, 2));
            auto* box = static_cast<UdBox<ChanUd>*>(luaL_testudata(th, 1, kMtChan));
            ChanUd* ud = box ? box->Get() : nullptr;
            if (!has_timeout) {
                const char* err_cstr = nullptr;
                int nret = 2;
                {
                    VmSharedCore* core = GetCoreFromExtraSpace(th);
                    TaskState* task = core ? core->current_task : nullptr;
                    if (!core || !task || task->co_L != th) {
                        err_cstr = "chan:try_read requires top-level managed Lua coroutine";
                    } else if (!ud) {
                        err_cstr = "invalid or finalized channel handle";
                    } else {
                        try {
                            bool abort_task = false;
                            std::string abort_err;
                            nret = std::visit(
                                [&](const auto& ch) -> int {
                                    auto res = TryReadExternalChan(ch);
                                    return core->DeliverReadResultToStack(th, *task, res, abort_task, abort_err);
                                },
                                ud->chan);
                            if (abort_task) {
                                task->error_scratch = std::move(abort_err);
                                err_cstr = task->error_scratch.c_str();
                            }
                        } catch (const std::exception& ex) {
                            try {
                                task->error_scratch = ex.what();
                                err_cstr = task->error_scratch.c_str();
                            } catch (...) {
                                err_cstr = "chan try_read failed";
                            }
                        } catch (...) {
                            err_cstr = "chan try_read failed";
                        }
                    }
                }
                if (err_cstr != nullptr)
                    return luaL_error(th, "%s", err_cstr);
                return nret;
            }

            const int timeout_ms = static_cast<int>(lua_tointeger(th, 2));
            const int yieldable = lua_isyieldable(th);
            const char* err_cstr = nullptr;
            {
                VmSharedCore* core = GetCoreFromExtraSpace(th);
                TaskState* task = core ? core->current_task : nullptr;
                if (!task || task->co_L != th) {
                    err_cstr = "chan:try_read(timeout) requires top-level managed Lua coroutine";
                } else if (task->closing) {
                    err_cstr = "cannot wait during coroutine close";
                } else if (!yieldable) {
                    err_cstr = "cannot yield across C-call boundary";
                } else if (!ud) {
                    err_cstr = "invalid or finalized channel handle";
                } else {
                    try {
                        task->pending_chan_kind = ud->kind;
                        task->pending_wait = std::visit(
                            [timeout_ms](const auto& ch) { return ExternalWaitChanTryRead(ch, timeout_ms); }, ud->chan);
                        task->yield_kind = YieldKind::Wait;
                        task->pending_op = PendingOp::ChanRead;
                    } catch (const std::exception& ex) {
                        try {
                            task->error_scratch = ex.what();
                            err_cstr = task->error_scratch.c_str();
                        } catch (...) {
                            err_cstr = "chan try_read preparation failed";
                        }
                    } catch (...) {
                        err_cstr = "chan try_read preparation failed";
                    }
                }
            }
            if (err_cstr != nullptr)
                return luaL_error(th, "%s", err_cstr);
            lua_pushlightuserdata(th, &kManagedYieldTag);
            return lua_yieldk(th, 1, 2, &ContinueAfterYield);
        }

        static bool ExtractLuaScalarNoAlloc(
            lua_State* th, int idx, LuaChanKind kind, int& out_int, const char*& out_str, size_t& out_len) noexcept
        {
            if (kind == LuaChanKind::Int0 || kind == LuaChanKind::Int1 || kind == LuaChanKind::Int64) {
                int isnum = 0;
                const lua_Integer v = lua_tointegerx(th, idx, &isnum);
                if (!isnum)
                    return false;
                out_int = static_cast<int>(v);
                return true;
            }
            if (lua_type(th, idx) != LUA_TSTRING)
                return false;
            out_str = lua_tolstring(th, idx, &out_len);
            return out_str != nullptr;
        }

        static int LuaChanWrite(lua_State* th)
        {
            const int yieldable = lua_isyieldable(th);
            auto* box = static_cast<UdBox<ChanUd>*>(luaL_testudata(th, 1, kMtChan));
            ChanUd* ud = box ? box->Get() : nullptr;
            int ival = 0;
            const char* sptr = nullptr;
            size_t slen = 0;
            const bool val_ok = ud != nullptr && ExtractLuaScalarNoAlloc(th, 2, ud->kind, ival, sptr, slen);
            const char* err_cstr = nullptr;
            {
                VmSharedCore* core = GetCoreFromExtraSpace(th);
                TaskState* task = core ? core->current_task : nullptr;
                if (!task || task->co_L != th) {
                    err_cstr = "chan:write requires top-level managed Lua coroutine";
                } else if (task->closing) {
                    err_cstr = "cannot wait during coroutine close";
                } else if (!yieldable) {
                    err_cstr = "cannot yield across C-call boundary";
                } else if (!ud) {
                    err_cstr = "invalid or finalized channel handle";
                } else if (!val_ok) {
                    err_cstr = "channel value type mismatch";
                } else {
                    try {
                        task->pending_chan_kind = ud->kind;
                        task->pending_wait = std::visit(
                            [&](const auto& ch) -> ExternalWaitRequest {
                                using Elem = typename std::decay_t<decltype(*ch)>::ItemType;
                                if constexpr (std::is_same_v<Elem, std::string>)
                                    return ExternalWaitChanWrite(ch, std::string(sptr, slen));
                                else
                                    return ExternalWaitChanWrite(ch, ival);
                            },
                            ud->chan);
                        task->yield_kind = YieldKind::Wait;
                        task->pending_op = PendingOp::ChanWrite;
                    } catch (const std::exception& ex) {
                        try {
                            task->error_scratch = ex.what();
                            err_cstr = task->error_scratch.c_str();
                        } catch (...) {
                            err_cstr = "chan write preparation failed";
                        }
                    } catch (...) {
                        err_cstr = "chan write preparation failed";
                    }
                }
            }
            if (err_cstr != nullptr)
                return luaL_error(th, "%s", err_cstr);
            lua_pushlightuserdata(th, &kManagedYieldTag);
            return lua_yieldk(th, 1, 1, &ContinueAfterYield);
        }

        static int LuaChanTryWrite(lua_State* th)
        {
            const bool has_timeout = (lua_gettop(th) >= 3 && !lua_isnil(th, 3));
            auto* box = static_cast<UdBox<ChanUd>*>(luaL_testudata(th, 1, kMtChan));
            ChanUd* ud = box ? box->Get() : nullptr;
            int ival = 0;
            const char* sptr = nullptr;
            size_t slen = 0;
            const bool val_ok = ud != nullptr && ExtractLuaScalarNoAlloc(th, 2, ud->kind, ival, sptr, slen);
            if (!has_timeout) {
                const char* err_cstr = nullptr;
                const char* status_name = "failed";
                {
                    VmSharedCore* core = GetCoreFromExtraSpace(th);
                    TaskState* task = core ? core->current_task : nullptr;
                    if (!task || task->co_L != th) {
                        err_cstr = "chan:try_write requires top-level managed Lua coroutine";
                    } else if (!ud) {
                        err_cstr = "invalid or finalized channel handle";
                    } else if (!val_ok) {
                        err_cstr = "channel value type mismatch";
                    } else {
                        try {
                            const auto res = std::visit(
                                [&](const auto& ch) -> ExternalChannelWriteResult {
                                    using Elem = typename std::decay_t<decltype(*ch)>::ItemType;
                                    if constexpr (std::is_same_v<Elem, std::string>)
                                        return TryWriteExternalChan(ch, std::string(sptr, slen));
                                    else
                                        return TryWriteExternalChan(ch, ival);
                                },
                                ud->chan);
                            status_name = ChannelStatusName(res.status);
                        } catch (const std::exception& ex) {
                            try {
                                task->error_scratch = ex.what();
                                err_cstr = task->error_scratch.c_str();
                            } catch (...) {
                                err_cstr = "chan try_write failed";
                            }
                        } catch (...) {
                            err_cstr = "chan try_write failed";
                        }
                    }
                }
                if (err_cstr != nullptr)
                    return luaL_error(th, "%s", err_cstr);
                lua_pushstring(th, status_name);
                return 1;
            }

            const int timeout_ms = static_cast<int>(lua_tointeger(th, 3));
            const int yieldable = lua_isyieldable(th);
            const char* err_cstr = nullptr;
            {
                VmSharedCore* core = GetCoreFromExtraSpace(th);
                TaskState* task = core ? core->current_task : nullptr;
                if (!task || task->co_L != th) {
                    err_cstr = "chan:try_write(timeout) requires top-level managed Lua coroutine";
                } else if (task->closing) {
                    err_cstr = "cannot wait during coroutine close";
                } else if (!yieldable) {
                    err_cstr = "cannot yield across C-call boundary";
                } else if (!ud) {
                    err_cstr = "invalid or finalized channel handle";
                } else if (!val_ok) {
                    err_cstr = "channel value type mismatch";
                } else {
                    try {
                        task->pending_chan_kind = ud->kind;
                        task->pending_wait = std::visit(
                            [&](const auto& ch) -> ExternalWaitRequest {
                                using Elem = typename std::decay_t<decltype(*ch)>::ItemType;
                                if constexpr (std::is_same_v<Elem, std::string>)
                                    return ExternalWaitChanTryWrite(ch, std::string(sptr, slen), timeout_ms);
                                else
                                    return ExternalWaitChanTryWrite(ch, ival, timeout_ms);
                            },
                            ud->chan);
                        task->yield_kind = YieldKind::Wait;
                        task->pending_op = PendingOp::ChanWrite;
                    } catch (const std::exception& ex) {
                        try {
                            task->error_scratch = ex.what();
                            err_cstr = task->error_scratch.c_str();
                        } catch (...) {
                            err_cstr = "chan try_write preparation failed";
                        }
                    } catch (...) {
                        err_cstr = "chan try_write preparation failed";
                    }
                }
            }
            if (err_cstr != nullptr)
                return luaL_error(th, "%s", err_cstr);
            lua_pushlightuserdata(th, &kManagedYieldTag);
            return lua_yieldk(th, 1, 1, &ContinueAfterYield);
        }

        static int LuaBbtId(lua_State* th)
        {
            VmSharedCore* core = GetCoreFromExtraSpace(th);
            const detail::CoroutineId id = (core && core->current_task) ? core->current_task->id : 0;
            lua_pushinteger(th, static_cast<lua_Integer>(id));
            return 1;
        }

        static int LuaBbtWorkerId(lua_State* th)
        {
            VmSharedCore* core = GetCoreFromExtraSpace(th);
            lua_pushinteger(th, core ? static_cast<lua_Integer>(core->worker_id) : -1);
            return 1;
        }

        static int LuaBbtYield(lua_State* th)
        {
            const int yieldable = lua_isyieldable(th);
            const char* err_cstr = nullptr;
            {
                VmSharedCore* core = GetCoreFromExtraSpace(th);
                TaskState* task = core ? core->current_task : nullptr;
                if (!task || task->co_L != th) {
                    err_cstr = "bbt.yield requires top-level managed Lua coroutine";
                } else if (task->closing) {
                    err_cstr = "cannot yield during coroutine close";
                } else if (!yieldable) {
                    err_cstr = "cannot yield across C-call boundary";
                } else {
                    task->yield_kind = YieldKind::Ready;
                    task->pending_op = PendingOp::None;
                }
            }
            if (err_cstr != nullptr)
                return luaL_error(th, "%s", err_cstr);
            lua_pushlightuserdata(th, &kManagedYieldTag);
            return lua_yieldk(th, 1, 0, &ContinueAfterYield);
        }

        static int LuaBbtSleepMs(lua_State* th)
        {
            const lua_Integer ms = lua_tointeger(th, 1);
            const int yieldable = lua_isyieldable(th);
            const char* err_cstr = nullptr;
            {
                VmSharedCore* core = GetCoreFromExtraSpace(th);
                TaskState* task = core ? core->current_task : nullptr;
                if (!task || task->co_L != th) {
                    err_cstr = "bbt.sleep_ms requires top-level managed Lua coroutine";
                } else if (task->closing) {
                    err_cstr = "cannot wait during coroutine close";
                } else if (!yieldable) {
                    err_cstr = "cannot yield across C-call boundary";
                } else {
                    try {
                        task->pending_wait = ExternalWait::SleepFor(std::chrono::milliseconds(ms));
                        task->yield_kind = YieldKind::Wait;
                        task->pending_op = PendingOp::Sleep;
                    } catch (const std::exception& ex) {
                        try {
                            task->error_scratch = ex.what();
                            err_cstr = task->error_scratch.c_str();
                        } catch (...) {
                            err_cstr = "sleep_ms preparation failed";
                        }
                    } catch (...) {
                        err_cstr = "sleep_ms preparation failed";
                    }
                }
            }
            if (err_cstr != nullptr)
                return luaL_error(th, "%s", err_cstr);
            lua_pushlightuserdata(th, &kManagedYieldTag);
            return lua_yieldk(th, 1, 1, &ContinueAfterYield);
        }

        static int LuaBbtCallUnyieldable(lua_State* th)
        {
            luaL_checktype(th, 1, LUA_TFUNCTION);
            const int rc = lua_pcall(th, 0, 1, 0);
            if (rc != LUA_OK) {
                lua_pushboolean(th, 0);
                lua_insert(th, -2);
                return 2;
            }
            lua_pushboolean(th, 1);
            lua_insert(th, -2);
            return 2;
        }

        static int LuaBbtSelect(lua_State* th)
        {
            VmSharedCore* core = GetCoreFromExtraSpace(th);
            TaskState* task = core ? core->current_task : nullptr;
            if (!task || task->co_L != th)
                return luaL_error(th, "bbt.select requires top-level managed Lua coroutine");
            if (task->closing)
                return luaL_error(th, "cannot wait during coroutine close");
            if (!lua_isyieldable(th))
                return luaL_error(th, "cannot yield across C-call boundary");
            if (!lua_istable(th, 1))
                return luaL_error(th, "bbt.select expects a spec table");

            task->select_scratch.clear();
            const char* err_cstr = nullptr;
            bool has_timeout = false;
            int timeout_ms = -1;
            bool has_default = false;

            lua_getfield(th, 1, "cases");
            if (!lua_istable(th, -1)) {
                lua_pop(th, 1);
                return luaL_error(th, "bbt.select spec missing cases array");
            }
            const int cases_idx = lua_gettop(th);
            const lua_Integer ncases = static_cast<lua_Integer>(lua_rawlen(th, cases_idx));

            for (lua_Integer i = 1; i <= ncases; ++i) {
                lua_rawgeti(th, cases_idx, i);
                if (!lua_istable(th, -1)) {
                    lua_pop(th, 2);
                    task->select_scratch.clear();
                    return luaL_error(th, "bbt.select case entry must be a table");
                }
                const int entry_idx = lua_gettop(th);

                lua_getfield(th, entry_idx, "op");
                const char* op_str = (lua_type(th, -1) == LUA_TSTRING) ? lua_tostring(th, -1) : nullptr;
                const bool is_read = (op_str != nullptr && std::strcmp(op_str, "read") == 0);
                const bool is_write = (op_str != nullptr && std::strcmp(op_str, "write") == 0);
                lua_pop(th, 1);
                if (!is_read && !is_write) {
                    lua_pop(th, 2);
                    task->select_scratch.clear();
                    return luaL_error(th, "bbt.select case op must be 'read' or 'write'");
                }

                lua_getfield(th, entry_idx, "chan");
                auto* box = static_cast<UdBox<ChanUd>*>(luaL_testudata(th, -1, kMtChan));
                ChanUd* ud = box ? box->Get() : nullptr;
                if (!ud) {
                    lua_pop(th, 3);
                    task->select_scratch.clear();
                    return luaL_error(th, "bbt.select case missing valid chan");
                }

                int ival = 0;
                const char* sptr = nullptr;
                size_t slen = 0;
                bool val_ok = true;
                if (is_write) {
                    lua_getfield(th, entry_idx, "value");
                    val_ok = ExtractLuaScalarNoAlloc(th, -1, ud->kind, ival, sptr, slen);
                }

                if (!val_ok) {
                    lua_pop(th, is_write ? 4 : 3);
                    task->select_scratch.clear();
                    return luaL_error(th, "bbt.select write value type mismatch");
                }

                {
                    try {
                        ParsedSelectCase item{};
                        item.is_write = is_write;
                        item.kind = ud->kind;
                        item.chan = ud->chan;
                        item.int_val = ival;
                        if (is_write && sptr != nullptr)
                            item.str_val.assign(sptr, slen);
                        task->select_scratch.push_back(std::move(item));
                    } catch (const std::exception& ex) {
                        try {
                            task->error_scratch = ex.what();
                            err_cstr = task->error_scratch.c_str();
                        } catch (...) {
                            err_cstr = "bbt.select out of memory";
                        }
                    } catch (...) {
                        err_cstr = "bbt.select out of memory";
                    }
                }

                lua_pop(th, is_write ? 3 : 2);
                if (err_cstr != nullptr) {
                    lua_pop(th, 1);
                    task->select_scratch.clear();
                    return luaL_error(th, "%s", err_cstr);
                }
            }
            lua_pop(th, 1);

            lua_getfield(th, 1, "timeout_ms");
            if (!lua_isnil(th, -1)) {
                has_timeout = true;
                timeout_ms = static_cast<int>(lua_tointeger(th, -1));
            }
            lua_pop(th, 1);

            lua_getfield(th, 1, "default");
            has_default = (lua_toboolean(th, -1) != 0);
            lua_pop(th, 1);

            {
                try {
                    ExternalSelectBuilder builder;
                    std::vector<SelectBranchMeta> meta;
                    meta.reserve(task->select_scratch.size());
                    for (auto& entry : task->select_scratch) {
                        if (!entry.is_write) {
                            std::visit([&](const auto& ch) { builder.CaseRead(ch); }, entry.chan);
                        } else {
                            std::visit(
                                [&](const auto& ch) {
                                    using Elem = typename std::decay_t<decltype(*ch)>::ItemType;
                                    if constexpr (std::is_same_v<Elem, std::string>)
                                        builder.CaseWrite(ch, std::move(entry.str_val));
                                    else
                                        builder.CaseWrite(ch, entry.int_val);
                                },
                                entry.chan);
                        }
                        meta.push_back(SelectBranchMeta{entry.is_write, entry.kind});
                    }
                    task->select_scratch.clear();
                    if (has_timeout)
                        builder.CaseTimeout(timeout_ms);
                    if (has_default)
                        builder.Default();

                    task->pending_select_meta = std::move(meta);
                    task->pending_wait = builder.BuildWaitRequest();
                    task->yield_kind = YieldKind::Wait;
                    task->pending_op = PendingOp::Select;
                } catch (const std::exception& ex) {
                    task->select_scratch.clear();
                    try {
                        task->error_scratch = ex.what();
                        err_cstr = task->error_scratch.c_str();
                    } catch (...) {
                        err_cstr = "select preparation failed";
                    }
                } catch (...) {
                    task->select_scratch.clear();
                    err_cstr = "select preparation failed";
                }
            }
            if (err_cstr != nullptr)
                return luaL_error(th, "%s", err_cstr);
            lua_pushlightuserdata(th, &kManagedYieldTag);
            return lua_yieldk(th, 1, 1, &ContinueAfterYield);
        }

        static int ProtectedPushSimpleSelectTable(lua_State* th)
        {
            const char* status = static_cast<const char*>(lua_touserdata(th, 1));
            const lua_Integer idx = lua_tointeger(th, 2);
            const int closed = static_cast<int>(lua_tointeger(th, 3));
            lua_createtable(th, 0, 4);
            lua_pushstring(th, status);
            lua_setfield(th, -2, "status");
            lua_pushinteger(th, idx);
            lua_setfield(th, -2, "index");
            lua_pushboolean(th, closed);
            lua_setfield(th, -2, "closed");
            lua_pushboolean(th, 0);
            lua_setfield(th, -2, "has_value");
            return 1;
        }

        template <class TItem, int Max>
        int DeliverSelectBranchValue(
            TaskState& task, ExternalSelectResult& sel, bool& out_abort_task, std::string& out_abort_err)
        {
            auto* delivery = sel.delivery.TryGet<ExternalChannelDelivery<TItem, Max>>();
            if (!delivery || !delivery->Valid()) {
                lua_pushcfunction(task.co_L, &ProtectedPushSimpleSelectTable);
                lua_pushlightuserdata(task.co_L, const_cast<char*>("failed"));
                lua_pushinteger(task.co_L, sel.index);
                lua_pushinteger(task.co_L, 0);
                if (lua_pcall(task.co_L, 3, 1, 0) != LUA_OK) {
                    if (lua_gettop(task.co_L) > 0)
                        lua_pop(task.co_L, 1);
                    out_abort_task = true;
                    out_abort_err = "lua select table alloc failed";
                    return 0;
                }
                return 1;
            }

            std::string validator_err;
            ProtectedDeliverArg arg{};
            arg.core = this;
            arg.as_select_table = true;
            arg.select_index = sel.index;
            arg.err_out = &validator_err;
            if constexpr (std::is_same_v<TItem, std::string>) {
                arg.is_string = true;
                arg.str_val = &delivery->ValueRef();
            } else {
                arg.is_string = false;
                arg.int_val = delivery->ValueRef();
            }

            lua_pushcfunction(task.co_L, &ProtectedPushConvertedValue);
            lua_pushlightuserdata(task.co_L, &arg);
            const int rc = lua_pcall(task.co_L, 1, 1, 0);
            if (rc == LUA_OK) {
                delivery->Confirm();
                delivery_confirmed.fetch_add(1, std::memory_order_relaxed);
                return 1;
            }

            delivery->Fail();
            delivery_failed.fetch_add(1, std::memory_order_relaxed);
            out_abort_err = ReadStackErrorNoAlloc(
                task.co_L, -1, validator_err.empty() ? "lua select delivery conversion failed" : validator_err.c_str());
            if (lua_gettop(task.co_L) > 0)
                lua_pop(task.co_L, 1);
            if (task.fail_on_delivery_error) {
                out_abort_task = true;
                return 0;
            }
            lua_pushcfunction(task.co_L, &ProtectedPushSimpleSelectTable);
            lua_pushlightuserdata(task.co_L, const_cast<char*>("delivery_failed"));
            lua_pushinteger(task.co_L, sel.index);
            lua_pushinteger(task.co_L, 0);
            if (lua_pcall(task.co_L, 3, 1, 0) != LUA_OK) {
                if (lua_gettop(task.co_L) > 0)
                    lua_pop(task.co_L, 1);
                out_abort_task = true;
                return 0;
            }
            return 1;
        }

        struct ProtectedBindingsArg {
            const std::function<void(LuaBindings&)>* fn{nullptr};
            std::string* err_out{nullptr};
        };

        static int ProtectedRunBindingsThunk(lua_State* L)
        {
            auto* arg = static_cast<ProtectedBindingsArg*>(lua_touserdata(L, 1));
            bool threw = false;
            {
                try {
                    LuaBindings bindings(L);
                    if (arg && arg->fn && *arg->fn)
                        (*arg->fn)(bindings);
                } catch (const std::exception& ex) {
                    threw = true;
                    if (arg && arg->err_out) {
                        try {
                            *arg->err_out = ex.what();
                        } catch (...) {
                        }
                    }
                } catch (...) {
                    threw = true;
                    if (arg && arg->err_out) {
                        try {
                            *arg->err_out = "binding callback threw exception";
                        } catch (...) {
                        }
                    }
                }
            }
            if (threw) {
                if (arg && arg->err_out && !arg->err_out->empty())
                    lua_pushlstring(L, arg->err_out->data(), arg->err_out->size());
                else
                    lua_pushliteral(L, "binding callback failed");
                return lua_error(L);
            }
            return 0;
        }

        static bool RunBindingsProtectedRaw(
            lua_State* L, const std::function<void(LuaBindings&)>& fn, std::string* out_err) noexcept
        {
            if (!L)
                return false;
            std::string cpp_err;
            ProtectedBindingsArg arg{&fn, &cpp_err};
            lua_pushcfunction(L, &ProtectedRunBindingsThunk);
            lua_pushlightuserdata(L, &arg);
            if (lua_pcall(L, 1, 0, 0) != LUA_OK) {
                if (out_err) {
                    try {
                        *out_err =
                            ReadStackErrorNoAlloc(L, -1, cpp_err.empty() ? "lua bindings error" : cpp_err.c_str());
                    } catch (...) {
                    }
                }
                if (lua_gettop(L) > 0)
                    lua_pop(L, 1);
                return false;
            }
            return true;
        }

        /**
         * @brief 在所属 Worker 线程的受保护 Lua 边界内执行绑定/查询回调，计入活动 Lua 调用深度。
         *
         * 回调内部若调用 RequestShutdown() 或释放最后一份 LuaVmDomain 引用，TryFinalizeVmOnOwner()
         * 会因 active_lua_calls > 0 延后至外层 lua_pcall 完整返回后再执行 lua_close()，杜绝栈内 UAF。
         */
        bool RunBindingsProtectedOnOwner(
            const std::function<void(LuaBindings&)>& fn, std::string* out_err, bool require_open = true) noexcept
        {
            if (std::this_thread::get_id() != owner_thread_id)
                return false;

            std::shared_ptr<VmSharedCore> keepalive;
            lua_State* state = nullptr;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!L || finalizing || vm_closed.load(std::memory_order_acquire))
                    return false;
                if (require_open && shutting_down.load(std::memory_order_acquire))
                    return false;
                ++active_lua_calls;
                state = L;
                keepalive = shared_from_this();
            }

            struct OwnerCallGuard {
                std::shared_ptr<VmSharedCore> core;

                ~OwnerCallGuard() noexcept
                {
                    bool should_finalize = false;
                    {
                        std::lock_guard<std::mutex> lock(core->mutex);
                        if (core->active_lua_calls > 0)
                            --core->active_lua_calls;
                        should_finalize = core->IsReadyToFinalizeLocked();
                    }
                    if (should_finalize && std::this_thread::get_id() == core->owner_thread_id)
                        core->TryFinalizeVmOnOwner();
                }
            } call_guard{std::move(keepalive)};

            return RunBindingsProtectedRaw(state, fn, out_err);
        }

        static void RegisterMetatables(lua_State* L)
        {
            luaL_newmetatable(L, kMtSignal);
            lua_pushliteral(L, "protected");
            lua_setfield(L, -2, "__metatable");
            lua_pushcfunction(L, &LuaSignalGc);
            lua_setfield(L, -2, "__gc");
            lua_newtable(L);
            lua_pushcfunction(L, &LuaSignalNotify);
            lua_setfield(L, -2, "notify");
            lua_pushcfunction(L, &LuaSignalWait);
            lua_setfield(L, -2, "wait");
            lua_setfield(L, -2, "__index");
            lua_pop(L, 1);

            luaL_newmetatable(L, kMtMutex);
            lua_pushliteral(L, "protected");
            lua_setfield(L, -2, "__metatable");
            lua_pushcfunction(L, &LuaMutexGc);
            lua_setfield(L, -2, "__gc");
            lua_newtable(L);
            lua_pushcfunction(L, &LuaMutexTryLock);
            lua_setfield(L, -2, "try_lock");
            lua_pushcfunction(L, &LuaMutexLock);
            lua_setfield(L, -2, "lock");
            lua_pushcfunction(L, &LuaMutexTryLockFor);
            lua_setfield(L, -2, "try_lock_for");
            lua_setfield(L, -2, "__index");
            lua_pop(L, 1);

            luaL_newmetatable(L, kMtLease);
            lua_pushliteral(L, "protected");
            lua_setfield(L, -2, "__metatable");
            lua_newtable(L);
            lua_pushcfunction(L, &LuaLeaseUnlock);
            lua_setfield(L, -2, "unlock");
            lua_pushcfunction(L, &LuaLeaseValid);
            lua_setfield(L, -2, "valid");
            lua_setfield(L, -2, "__index");
            lua_pop(L, 1);

            luaL_newmetatable(L, kMtChan);
            lua_pushliteral(L, "protected");
            lua_setfield(L, -2, "__metatable");
            lua_pushcfunction(L, &LuaChanGc);
            lua_setfield(L, -2, "__gc");
            lua_newtable(L);
            lua_pushcfunction(L, &LuaChanRead);
            lua_setfield(L, -2, "read");
            lua_pushcfunction(L, &LuaChanTryRead);
            lua_setfield(L, -2, "try_read");
            lua_pushcfunction(L, &LuaChanWrite);
            lua_setfield(L, -2, "write");
            lua_pushcfunction(L, &LuaChanTryWrite);
            lua_setfield(L, -2, "try_write");
            lua_pushcfunction(L, &LuaChanClose);
            lua_setfield(L, -2, "close");
            lua_pushcfunction(L, &LuaChanIsClosed);
            lua_setfield(L, -2, "is_closed");
            lua_setfield(L, -2, "__index");
            lua_pop(L, 1);
        }

        static int ProtectedInitializeVm(lua_State* L)
        {
            static const luaL_Reg kSafeLibs[] = {
                {LUA_GNAME, luaopen_base},
                {LUA_COLIBNAME, luaopen_coroutine},
                {LUA_TABLIBNAME, luaopen_table},
                {LUA_STRLIBNAME, luaopen_string},
                {LUA_UTF8LIBNAME, luaopen_utf8},
                {LUA_MATHLIBNAME, luaopen_math},
                {nullptr, nullptr},
            };
            for (const luaL_Reg* lib = kSafeLibs; lib->func != nullptr; ++lib) {
                luaL_requiref(L, lib->name, lib->func, 1);
                lua_pop(L, 1);
            }

            lua_newtable(L);
            lua_newtable(L);
            lua_pushliteral(L, "k");
            lua_setfield(L, -2, "__mode");
            lua_setmetatable(L, -2);
            lua_rawsetp(L, LUA_REGISTRYINDEX, &kManagedThreadsRegKey);

            lua_getglobal(L, "coroutine");
            if (lua_istable(L, -1)) {
                lua_getfield(L, -1, "resume");
                lua_rawsetp(L, LUA_REGISTRYINDEX, &kOrigResumeRegKey);
                lua_pushcfunction(L, &LuaGuardedCoroutineResume);
                lua_setfield(L, -2, "resume");

                lua_getfield(L, -1, "close");
                lua_rawsetp(L, LUA_REGISTRYINDEX, &kOrigCloseRegKey);
                lua_pushcfunction(L, &LuaGuardedCoroutineClose);
                lua_setfield(L, -2, "close");
            }
            lua_pop(L, 1);

            RegisterMetatables(L);

            lua_newtable(L);
            lua_pushcfunction(L, &LuaBbtId);
            lua_setfield(L, -2, "id");
            lua_pushcfunction(L, &LuaBbtWorkerId);
            lua_setfield(L, -2, "worker_id");
            lua_pushcfunction(L, &LuaBbtYield);
            lua_setfield(L, -2, "yield");
            lua_pushcfunction(L, &LuaBbtSleepMs);
            lua_setfield(L, -2, "sleep_ms");
            lua_pushcfunction(L, &LuaBbtSelect);
            lua_setfield(L, -2, "select");
            lua_pushcfunction(L, &LuaBbtCallUnyieldable);
            lua_setfield(L, -2, "call_unyieldable");
            lua_setglobal(L, "bbt");
            return 0;
        }

        bool InitializeOnOwner(const std::function<void(LuaBindings&)>& init_bindings, std::string& out_err)
        {
            owner_thread_id = std::this_thread::get_id();
            L = lua_newstate(&LuaVmMemoryState::Alloc, &memory);
            if (!L) {
                try {
                    out_err = "lua_newstate returned null";
                } catch (...) {
                }
                return false;
            }

            struct InitStateGuard {
                VmSharedCore& core;
                bool armed{true};

                ~InitStateGuard() noexcept
                {
                    if (armed && core.L != nullptr) {
                        lua_State* st = core.L;
                        core.L = nullptr;
                        lua_close(st);
                    }
                }
            } init_guard{*this, true};

            VmSharedCore* self_ptr = this;
            std::memcpy(lua_getextraspace(L), &self_ptr, sizeof(self_ptr));

            {
                ScopedLuaCall lua_call_guard(*this);
                lua_pushcfunction(L, &ProtectedInitializeVm);
                if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
                    out_err = ReadStackErrorNoAlloc(L, -1, "lua vm protected init failed");
                    return false;
                }
            }

            if (init_bindings && !RunBindingsProtectedOnOwner(init_bindings, &out_err, false))
                return false;

            initialized.store(true, std::memory_order_release);
            init_guard.armed = false;
            return true;
        }

        struct ProtectedInitTaskArg {
            VmSharedCore* core{nullptr};
            TaskState* task{nullptr};
        };

        static int ProtectedCreateAndLoadThread(lua_State* state)
        {
            auto* arg = static_cast<ProtectedInitTaskArg*>(lua_touserdata(state, 1));
            lua_State* co_L = lua_newthread(state);
            VmSharedCore* self_ptr = arg->core;
            std::memcpy(lua_getextraspace(co_L), &self_ptr, sizeof(self_ptr));

            lua_rawgetp(state, LUA_REGISTRYINDEX, &kManagedThreadsRegKey);
            lua_pushvalue(state, -2);
            lua_pushboolean(state, 1);
            lua_rawset(state, -3);
            lua_pop(state, 1);

            const int ref = luaL_ref(state, LUA_REGISTRYINDEX);
            arg->task->co_L = co_L;
            arg->task->thread_ref = ref;

            const int load_rc =
                luaL_loadbuffer(co_L, arg->task->script.data(), arg->task->script.size(), arg->task->name.c_str());
            if (load_rc != LUA_OK) {
                if (lua_type(co_L, -1) == LUA_TSTRING) {
                    size_t len = 0;
                    const char* s = lua_tolstring(co_L, -1, &len);
                    lua_pushlstring(state, s, len);
                } else {
                    lua_pushliteral(state, "luaL_loadbuffer failed");
                }
                return lua_error(state);
            }
            return 0;
        }

        void InitTaskOnOwner(TaskState& task)
        {
            if (std::this_thread::get_id() != owner_thread_id)
                throw std::logic_error("Lua task initialized on wrong OS thread");
            if (!L || shutting_down.load(std::memory_order_acquire) || vm_closed.load(std::memory_order_acquire))
                throw std::runtime_error("Lua VM unavailable during task init");

            std::string fail_msg;
            bool failed = false;
            {
                ScopedLuaCall lua_call_guard(*this);
                ProtectedInitTaskArg arg{this, &task};
                lua_pushcfunction(L, &ProtectedCreateAndLoadThread);
                lua_pushlightuserdata(L, &arg);
                if (lua_pcall(L, 1, 0, 0) != LUA_OK) {
                    failed = true;
                    fail_msg = ReadStackErrorNoAlloc(L, -1, "lua task init failed");
                    if (lua_gettop(L) > 0)
                        lua_pop(L, 1);
                }
            }
            if (failed) {
                DestroyTaskOnOwner(task, ExternalDestroyReason::Failed);
                throw std::runtime_error(std::move(fail_msg));
            }
        }

        ExternalAction ResumeTask(TaskState& task, const ExternalResumeInput& input)
        {
            if (std::this_thread::get_id() != owner_thread_id)
                return ExternalAction::Fail("Lua task resumed on wrong OS thread");
            task.id = input.id;
            resume_slices.fetch_add(1, std::memory_order_relaxed);

            {
                std::function<void(detail::CoroutineId, std::thread::id)> hook;
                {
                    std::lock_guard<std::mutex> lock(validator_mutex);
                    hook = trace_thread_hook;
                }
                if (hook)
                    hook(input.id, std::this_thread::get_id());
            }

            if (!L || !task.co_L || shutting_down.load(std::memory_order_acquire))
                return ExternalAction::Fail("lua vm domain shutdown");

            ScopedLuaCall lua_call_guard(*this);
            ScopedCurrentTask guard(*this, &task);

            int nargs = 0;
            if (input.reason == ExternalResumeReason::FirstRun || input.reason == ExternalResumeReason::Yielded) {
                nargs = 0;
            } else {
                const PendingOp op = task.pending_op;
                task.pending_op = PendingOp::None;

                switch (op) {
                case PendingOp::Sleep:
                case PendingOp::Signal: {
                    const char* status = "failed";
                    if (input.reason == ExternalResumeReason::WaitCompleted)
                        status = "ok";
                    else if (input.reason == ExternalResumeReason::WaitTimedOut)
                        status = "timeout";
                    else if (input.reason == ExternalResumeReason::WaitCancelled)
                        status = "cancelled";
                    if (!PushStatusProtected(task.co_L, status))
                        return ExternalAction::Fail("lua OOM pushing wait status");
                    nargs = 1;
                    break;
                }
                case PendingOp::MutexLock: {
                    if (input.reason == ExternalResumeReason::WaitCompleted) {
                        auto* lease = input.wait_result.TryGet<ExternalMutexLease>();
                        if (lease && lease->Valid()) {
                            const uint64_t lease_id = task.next_lease_id++;
                            task.held_leases.emplace(lease_id, std::move(*lease));
                            ProtectedLeasePushArg arg{task.id, lease_id};
                            lua_pushcfunction(task.co_L, &ProtectedPushLeaseResult);
                            lua_pushlightuserdata(task.co_L, &arg);
                            if (lua_pcall(task.co_L, 1, 2, 0) != LUA_OK) {
                                task.held_leases.erase(lease_id);
                                if (lua_gettop(task.co_L) > 0)
                                    lua_pop(task.co_L, 1);
                                return ExternalAction::Fail("lua mutex lease userdata allocation failed");
                            }
                            nargs = 2;
                        } else {
                            if (!PushStatusProtected(task.co_L, "failed", true))
                                return ExternalAction::Fail("lua OOM pushing mutex failure");
                            nargs = 2;
                        }
                    } else {
                        const char* status =
                            input.reason == ExternalResumeReason::WaitTimedOut
                                ? "timeout"
                                : (input.reason == ExternalResumeReason::WaitCancelled ? "cancelled" : "failed");
                        if (!PushStatusProtected(task.co_L, status, true))
                            return ExternalAction::Fail("lua OOM pushing mutex status");
                        nargs = 2;
                    }
                    break;
                }
                case PendingOp::ChanRead: {
                    bool abort_task = false;
                    std::string abort_err;
                    switch (task.pending_chan_kind) {
                    case LuaChanKind::Int0:
                        if (auto* r = input.wait_result.TryGet<ExternalChannelReadResult<int, 0>>())
                            nargs = DeliverReadResultToStack(task.co_L, task, *r, abort_task, abort_err);
                        break;
                    case LuaChanKind::Int1:
                        if (auto* r = input.wait_result.TryGet<ExternalChannelReadResult<int, 1>>())
                            nargs = DeliverReadResultToStack(task.co_L, task, *r, abort_task, abort_err);
                        break;
                    case LuaChanKind::Int64:
                        if (auto* r = input.wait_result.TryGet<ExternalChannelReadResult<int, 64>>())
                            nargs = DeliverReadResultToStack(task.co_L, task, *r, abort_task, abort_err);
                        break;
                    case LuaChanKind::Str0:
                        if (auto* r = input.wait_result.TryGet<ExternalChannelReadResult<std::string, 0>>())
                            nargs = DeliverReadResultToStack(task.co_L, task, *r, abort_task, abort_err);
                        break;
                    case LuaChanKind::Str1:
                        if (auto* r = input.wait_result.TryGet<ExternalChannelReadResult<std::string, 1>>())
                            nargs = DeliverReadResultToStack(task.co_L, task, *r, abort_task, abort_err);
                        break;
                    case LuaChanKind::Str64:
                        if (auto* r = input.wait_result.TryGet<ExternalChannelReadResult<std::string, 64>>())
                            nargs = DeliverReadResultToStack(task.co_L, task, *r, abort_task, abort_err);
                        break;
                    }
                    if (abort_task)
                        return ExternalAction::Fail(std::move(abort_err));
                    if (nargs == 0) {
                        if (!PushStatusProtected(task.co_L, "failed", true))
                            return ExternalAction::Fail("lua OOM pushing chan read failure");
                        nargs = 2;
                    }
                    break;
                }
                case PendingOp::ChanWrite: {
                    const char* status = "failed";
                    if (auto* w = input.wait_result.TryGet<ExternalChannelWriteResult>())
                        status = ChannelStatusName(w->status);
                    else if (input.reason == ExternalResumeReason::WaitTimedOut)
                        status = "timeout";
                    else if (input.reason == ExternalResumeReason::WaitCancelled)
                        status = "cancelled";
                    if (!PushStatusProtected(task.co_L, status))
                        return ExternalAction::Fail("lua OOM pushing chan write status");
                    nargs = 1;
                    break;
                }
                case PendingOp::Select: {
                    auto meta = std::move(task.pending_select_meta);
                    task.pending_select_meta.clear();
                    auto* sel = input.wait_result.TryGet<ExternalSelectResult>();
                    if (!sel) {
                        lua_pushcfunction(task.co_L, &ProtectedPushSimpleSelectTable);
                        lua_pushlightuserdata(task.co_L, const_cast<char*>("failed"));
                        lua_pushinteger(task.co_L, -1);
                        lua_pushinteger(task.co_L, 0);
                        if (lua_pcall(task.co_L, 3, 1, 0) != LUA_OK) {
                            if (lua_gettop(task.co_L) > 0)
                                lua_pop(task.co_L, 1);
                            return ExternalAction::Fail("lua select fallback alloc failed");
                        }
                        nargs = 1;
                    } else if (
                        sel->status == ExternalSelectStatus::Selected && sel->has_value && sel->index >= 0
                        && static_cast<size_t>(sel->index) < meta.size()) {
                        bool abort_task = false;
                        std::string abort_err;
                        switch (meta[static_cast<size_t>(sel->index)].kind) {
                        case LuaChanKind::Int0:
                            nargs = DeliverSelectBranchValue<int, 0>(task, *sel, abort_task, abort_err);
                            break;
                        case LuaChanKind::Int1:
                            nargs = DeliverSelectBranchValue<int, 1>(task, *sel, abort_task, abort_err);
                            break;
                        case LuaChanKind::Int64:
                            nargs = DeliverSelectBranchValue<int, 64>(task, *sel, abort_task, abort_err);
                            break;
                        case LuaChanKind::Str0:
                            nargs = DeliverSelectBranchValue<std::string, 0>(task, *sel, abort_task, abort_err);
                            break;
                        case LuaChanKind::Str1:
                            nargs = DeliverSelectBranchValue<std::string, 1>(task, *sel, abort_task, abort_err);
                            break;
                        case LuaChanKind::Str64:
                            nargs = DeliverSelectBranchValue<std::string, 64>(task, *sel, abort_task, abort_err);
                            break;
                        }
                        if (abort_task)
                            return ExternalAction::Fail(std::move(abort_err));
                    } else {
                        const char* status = "failed";
                        if (sel->status == ExternalSelectStatus::Selected)
                            status = "selected";
                        else if (sel->status == ExternalSelectStatus::Default)
                            status = "default";
                        else if (sel->status == ExternalSelectStatus::TimedOut)
                            status = "timeout";
                        else if (sel->status == ExternalSelectStatus::Cancelled)
                            status = "cancelled";
                        lua_pushcfunction(task.co_L, &ProtectedPushSimpleSelectTable);
                        lua_pushlightuserdata(task.co_L, const_cast<char*>(status));
                        lua_pushinteger(task.co_L, sel->index);
                        lua_pushinteger(task.co_L, sel->closed ? 1 : 0);
                        if (lua_pcall(task.co_L, 3, 1, 0) != LUA_OK) {
                            if (lua_gettop(task.co_L) > 0)
                                lua_pop(task.co_L, 1);
                            return ExternalAction::Fail("lua select result alloc failed");
                        }
                        nargs = 1;
                    }
                    break;
                }
                default:
                    nargs = 0;
                    break;
                }
            }

            if (task.instruction_budget > 0)
                lua_sethook(task.co_L, &InstructionBudgetHook, LUA_MASKCOUNT, task.instruction_budget);
            else
                lua_sethook(task.co_L, nullptr, 0, 0);

            task.yield_kind = YieldKind::None;
            int nresults = 0;
            const int rc = lua_resume(task.co_L, L, nargs, &nresults);
            lua_sethook(task.co_L, nullptr, 0, 0);

            if (rc == LUA_OK) {
                if (nresults > 0)
                    lua_pop(task.co_L, nresults);
                ReleaseAllHeldLeases(task);
                return ExternalAction::Complete();
            }

            if (rc == LUA_YIELD) {
                const bool valid_tag =
                    (nresults == 1 && lua_islightuserdata(task.co_L, -1)
                     && lua_touserdata(task.co_L, -1) == &kManagedYieldTag);
                if (nresults > 0)
                    lua_pop(task.co_L, nresults);
                if (!valid_tag || task.yield_kind == YieldKind::None) {
                    task.pending_wait = ExternalWaitRequest{};
                    task.pending_op = PendingOp::None;
                    return ExternalAction::Fail("uncontrolled Lua coroutine.yield rejected");
                }
                const YieldKind kind = task.yield_kind;
                task.yield_kind = YieldKind::None;
                if (kind == YieldKind::Ready)
                    return ExternalAction::Ready();
                if (kind == YieldKind::Wait && task.pending_wait.Valid())
                    return ExternalAction::Wait(std::move(task.pending_wait));
                return ExternalAction::Fail("invalid pending wait request");
            }

            /* 保留栈顶错误对象供 DestroyTaskOnOwner 的 lua_closethread 传给 __close(obj, err)。 */
            task.had_resume_error = true;
            task.resume_error_rc = rc;
            task.resume_error_type = (lua_gettop(task.co_L) > 0) ? lua_type(task.co_L, -1) : LUA_TNONE;
            task.resume_error_ptr = (lua_gettop(task.co_L) > 0) ? lua_topointer(task.co_L, -1) : nullptr;
            task.resume_error_bool =
                (task.resume_error_type == LUA_TBOOLEAN) ? (lua_toboolean(task.co_L, -1) != 0) : false;
            task.resume_error_is_int = (task.resume_error_type == LUA_TNUMBER) && (lua_isinteger(task.co_L, -1) != 0);
            task.resume_error_int = task.resume_error_is_int ? lua_tointeger(task.co_L, -1) : 0;
            task.resume_error_num = (task.resume_error_type == LUA_TNUMBER && !task.resume_error_is_int)
                                        ? lua_tonumber(task.co_L, -1)
                                        : static_cast<lua_Number>(0);
            task.resume_error_str_len = 0;
            task.resume_error_str_ptr = (task.resume_error_type == LUA_TSTRING)
                                            ? lua_tolstring(task.co_L, -1, &task.resume_error_str_len)
                                            : nullptr;
            std::string fallback = "lua error code " + std::to_string(rc);
            task.resume_error_msg = ReadStackErrorNoAlloc(task.co_L, -1, fallback.c_str());
            return ExternalAction::Fail(task.resume_error_msg);
        }

        static void ReleaseAllHeldLeases(TaskState& task) noexcept
        {
            for (auto& kv : task.held_leases)
                (void)kv.second.Unlock();
            task.held_leases.clear();
        }

        void DestroyTaskOnOwner(TaskState& task, ExternalDestroyReason) noexcept
        {
            if (task.co_L != nullptr && L != nullptr) {
                ScopedLuaCall lua_call_guard(*this);
                task.closing = true;
                ScopedCurrentTask guard(*this, &task);
                const int close_budget = task.instruction_budget > 0 ? task.instruction_budget : 100000;
                lua_sethook(task.co_L, &InstructionBudgetHook, LUA_MASKCOUNT, close_budget);
                const int close_rc = lua_closethread(task.co_L, L);
                lua_sethook(task.co_L, nullptr, 0, 0);
                if (close_rc != LUA_OK) {
                    /*
                     * 尽力归因（best-effort attribution）：先用完全 noexcept 的基础值比较判定是否保留了原错误，
                     * 再无条件递增 close_errors，避免字符串格式化 OOM 吞掉计数。
                     * 局限：Lua 5.4 lua_closethread C API 不暴露独立 "__close 报错" 位；若已出错协程的
                     * __close 重抛与原错误不可区分的值（同驻留短串、同值布尔/数值/nil、同对象引用，或 GC 后
                     * 复用同地址且同内容的字符串），无法将其与保留的原错误区分。
                     */
                    const int after_type = (lua_gettop(task.co_L) > 0) ? lua_type(task.co_L, -1) : LUA_TNONE;
                    const void* after_ptr = (lua_gettop(task.co_L) > 0) ? lua_topointer(task.co_L, -1) : nullptr;
                    const bool after_bool = (after_type == LUA_TBOOLEAN) ? (lua_toboolean(task.co_L, -1) != 0) : false;
                    const bool after_is_int = (after_type == LUA_TNUMBER) && (lua_isinteger(task.co_L, -1) != 0);
                    const lua_Integer after_int = after_is_int ? lua_tointeger(task.co_L, -1) : 0;
                    const lua_Number after_num = (after_type == LUA_TNUMBER && !after_is_int)
                                                     ? lua_tonumber(task.co_L, -1)
                                                     : static_cast<lua_Number>(0);
                    size_t after_str_len = 0;
                    const char* after_str_ptr =
                        (after_type == LUA_TSTRING) ? lua_tolstring(task.co_L, -1, &after_str_len) : nullptr;

                    bool is_retained_resume_error = false;
                    if (task.had_resume_error && close_rc == task.resume_error_rc
                        && after_type == task.resume_error_type) {
                        if (after_type == LUA_TBOOLEAN) {
                            is_retained_resume_error = (after_bool == task.resume_error_bool);
                        } else if (after_type == LUA_TNUMBER) {
                            if (after_is_int && task.resume_error_is_int) {
                                is_retained_resume_error = (after_int == task.resume_error_int);
                            } else if (!after_is_int && !task.resume_error_is_int) {
                                is_retained_resume_error =
                                    (std::memcmp(&after_num, &task.resume_error_num, sizeof(lua_Number)) == 0);
                            }
                        } else if (after_type == LUA_TSTRING) {
                            is_retained_resume_error =
                                (after_str_ptr != nullptr && after_str_ptr == task.resume_error_str_ptr
                                 && after_str_len == task.resume_error_str_len
                                 && after_str_len == task.resume_error_msg.size()
                                 && std::memcmp(after_str_ptr, task.resume_error_msg.data(), after_str_len) == 0);
                        } else if (after_type == LUA_TNIL || after_type == LUA_TNONE) {
                            is_retained_resume_error = true;
                        } else if (task.resume_error_ptr != nullptr) {
                            is_retained_resume_error = (after_ptr == task.resume_error_ptr);
                        }
                    }

                    if (!is_retained_resume_error) {
                        close_errors.fetch_add(1, std::memory_order_relaxed);
                        try {
                            const std::string fallback = "lua error code " + std::to_string(close_rc);
                            std::string close_msg = ReadStackErrorNoAlloc(task.co_L, -1, fallback.c_str());
                            task.close_error = close_msg;
                            std::lock_guard<std::mutex> lock(close_err_mutex);
                            close_error_messages.push_back(std::move(close_msg));
                        } catch (...) {
                        }
                    }
                }
            }

            ReleaseAllHeldLeases(task);
            task.pending_wait = ExternalWaitRequest{};
            task.pending_select_meta.clear();
            task.select_scratch.clear();

            if (L != nullptr && task.thread_ref != LUA_NOREF) {
                ScopedLuaCall lua_call_guard(*this);
                lua_rawgeti(L, LUA_REGISTRYINDEX, task.thread_ref);
                lua_rawgetp(L, LUA_REGISTRYINDEX, &kManagedThreadsRegKey);
                if (lua_istable(L, -1)) {
                    lua_pushvalue(L, -2);
                    lua_pushnil(L);
                    lua_rawset(L, -3);
                }
                lua_pop(L, 2);
                luaL_unref(L, LUA_REGISTRYINDEX, task.thread_ref);
                task.thread_ref = LUA_NOREF;
            }
            task.co_L = nullptr;
        }

        void RecordCompletionStats(const ExternalCompletionInfo& info) noexcept
        {
            if (info.destroy_reason == ExternalDestroyReason::Completed)
                completed_tasks.fetch_add(1, std::memory_order_relaxed);
            else
                failed_tasks.fetch_add(1, std::memory_order_relaxed);
        }

        void FinishTaskSlotOnOwner(SlotRecord& tracker) noexcept
        {
            bool should_finalize = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                tracker.terminal = true;
                if (tracker.in_list) {
                    active_slots.erase(tracker.list_it);
                    tracker.in_list = false;
                }
                if (active_tasks > 0)
                    --active_tasks;
                should_finalize = IsReadyToFinalizeLocked();
            }
            if (should_finalize)
                TryFinalizeVmOnOwner();
        }

        void OnSubmitFailedSlotRelease() noexcept
        {
            bool need_finalize = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (active_tasks > 0)
                    --active_tasks;
                need_finalize = IsReadyToFinalizeLocked();
            }
            if (need_finalize)
                TriggerOwnerFinalizeNoexcept();
        }

        bool ScheduleOwnerFinalizeCheck() noexcept
        {
            try {
                auto self = shared_from_this();

                struct FinalizeCheckCtx {
                    std::shared_ptr<VmSharedCore> core;

                    ExternalAction Resume(const ExternalResumeInput&)
                    {
                        core->TryFinalizeVmOnOwner();
                        return ExternalAction::Complete();
                    }

                    void Destroy(ExternalDestroyReason) noexcept {}
                };

                ExternalTaskOptions opts{};
                opts.placement = ExternalPlacement::FixedWorker;
                opts.worker_pin = pin;
                opts.desc = "lua_vm_shutdown_check";
                auto sub = SubmitExternalTask(opts, FinalizeCheckCtx{std::move(self)});
                return sub.ok;
            } catch (...) {
                return false;
            }
        }

        /**
         * @brief 零堆分配唤醒创建期预装的所属 Worker 生命周期哨兵完成最终关闭。
         *
         * 仅在哨兵因极端 Worker OOM 提前退出时回退到 ScheduleOwnerFinalizeCheck()，
         * 若回退也失败且 VM 仍未关闭，则零分配挂入 PendingTeardownRegistry 保留所有权与重试能力，
         * 绝不覆盖已成功关闭 VM 的 teardown_failed 状态。
         */
        void TriggerOwnerFinalizeNoexcept() noexcept
        {
            ExternalOneShotHandle wake_handle{};
            bool should_notify_sentinel = false;
            bool need_fallback_submit = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!IsReadyToFinalizeLocked())
                    return;
                if (std::this_thread::get_id() == owner_thread_id) {
                    // 离开锁后直接在所属线程收口
                } else if (sentinel_alive.load(std::memory_order_acquire)) {
                    if (!sentinel_notified.exchange(true, std::memory_order_acq_rel)) {
                        wake_handle = teardown_wake_handle;
                        should_notify_sentinel = true;
                    } else {
                        return;
                    }
                } else {
                    need_fallback_submit = true;
                }
            }

            if (std::this_thread::get_id() == owner_thread_id) {
                TryFinalizeVmOnOwner();
                return;
            }

            if (should_notify_sentinel) {
                if (wake_handle.Notify() == 0)
                    return;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (vm_closed.load(std::memory_order_acquire) || finalizing
                        || sentinel_alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    need_fallback_submit = true;
                }
            }

            if (!need_fallback_submit)
                return;

            if (!ScheduleOwnerFinalizeCheck()) {
                if (auto* hook = test_before_pending_register_hook.load(std::memory_order_acquire))
                    hook(test_before_pending_register_ctx.load(std::memory_order_acquire));
                RegisterPendingTeardownIfUnclosed();
            }
        }

        void TryFinalizeVmOnOwner() noexcept
        {
            if (std::this_thread::get_id() != owner_thread_id)
                return;

            auto keepalive = shared_from_this();
            lua_State* state_to_close = nullptr;
            ExternalWorkerPinToken pin_to_release{};
            ExternalOneShotHandle wake_sentinel{};
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!IsReadyToFinalizeLocked())
                    return;
                finalizing = true;
                state_to_close = L;
                L = nullptr;
                pin_to_release = pin;
                wake_sentinel = teardown_wake_handle;
            }

            if (state_to_close != nullptr)
                lua_close(state_to_close);

            bool rel_ok = true;
            if (pin_to_release.Valid())
                rel_ok = (ReleaseExternalWorkerPin(pin_to_release) == ExternalWorkerPinStatus::Ok);

            std::shared_ptr<VmSharedCore> drop_pending_outside_lock;
            {
                std::lock_guard<std::mutex> lock(mutex);
                pin_released.store(rel_ok, std::memory_order_release);
                vm_closed.store(true, std::memory_order_release);
                teardown_failed.store(!rel_ok, std::memory_order_release);
                finalizing = false;
                if (in_pending_teardown) {
                    auto& reg = PendingRegistry();
                    std::lock_guard<std::mutex> reg_lock(reg.mutex);
                    drop_pending_outside_lock = UnlinkFromPendingRegistryLocked(reg);
                }
            }
            shutdown_cv.notify_all();
            (void)wake_sentinel.Notify();
        }

        detail::ProcesserId worker_id{BBT_COROUTINE_INVALID_PROCESSER_ID};
        LuaVmOptions options{};
        ExternalWorkerPinToken pin{};
        LuaVmMemoryState memory{};
        ExternalOneShotHandle teardown_wake_handle{};

        std::atomic<bool> initialized{false};
        std::atomic<bool> shutting_down{false};
        std::atomic<bool> vm_closed{false};
        std::atomic<bool> pin_released{false};
        std::atomic<bool> teardown_failed{false};
        std::atomic<bool> sentinel_alive{false};
        std::atomic<bool> sentinel_notified{false};
        std::atomic<bool> sentinel_exited{false};
        bool finalizing{false};

        std::thread::id owner_thread_id{};
        lua_State* L{nullptr};
        TaskState* current_task{nullptr};

        std::mutex mutex;
        std::condition_variable shutdown_cv;
        size_t active_tasks{0};
        size_t active_lua_calls{0};
        std::list<std::shared_ptr<SlotRecord>> active_slots;

        bool in_pending_teardown{false};
        VmSharedCore* pending_prev{nullptr};
        VmSharedCore* pending_next{nullptr};
        std::shared_ptr<VmSharedCore> pending_self_keepalive;
        std::atomic<void (*)(void*) noexcept> test_before_pending_register_hook{nullptr};
        std::atomic<void*> test_before_pending_register_ctx{nullptr};

        std::mutex validator_mutex;
        std::shared_ptr<const ReceiveValidator> receive_validator;
        std::function<void(detail::CoroutineId, std::thread::id)> trace_thread_hook;

        mutable std::mutex close_err_mutex;
        std::vector<std::string> close_error_messages;

        std::atomic<uint64_t> submitted_tasks{0};
        std::atomic<uint64_t> completed_tasks{0};
        std::atomic<uint64_t> failed_tasks{0};
        std::atomic<uint64_t> resume_slices{0};
        std::atomic<uint64_t> delivery_confirmed{0};
        std::atomic<uint64_t> delivery_failed{0};
        std::atomic<uint64_t> close_errors{0};
        std::atomic<uint64_t> budget_exhausted{0};
    };

    LuaVmDomain(const LuaVmDomain&) = delete;
    LuaVmDomain& operator=(const LuaVmDomain&) = delete;
    LuaVmDomain(LuaVmDomain&&) = delete;
    LuaVmDomain& operator=(LuaVmDomain&&) = delete;

    static size_t PendingTeardownCount() noexcept
    {
        auto& reg = VmSharedCore::PendingRegistry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        return reg.count;
    }

    static size_t RetryPendingTeardowns() noexcept
    {
        auto& reg = VmSharedCore::PendingRegistry();
        std::shared_ptr<VmSharedCore> batch[32];
        size_t n = 0;
        {
            std::lock_guard<std::mutex> lock(reg.mutex);
            const size_t limit = (reg.count < 32) ? reg.count : 32;
            for (size_t i = 0; i < limit && reg.head != nullptr; ++i) {
                VmSharedCore* cur = reg.head;
                if (cur->pending_self_keepalive)
                    batch[n++] = cur->pending_self_keepalive;
                /* O(1) 零分配轮转至队尾，保证队列长度超过 32 时后续待关闭项不会被链首持续饥饿。 */
                if (cur != reg.tail) {
                    reg.head = cur->pending_next;
                    if (reg.head)
                        reg.head->pending_prev = nullptr;
                    cur->pending_prev = reg.tail;
                    cur->pending_next = nullptr;
                    reg.tail->pending_next = cur;
                    reg.tail = cur;
                }
            }
        }
        for (size_t i = 0; i < n; ++i) {
            auto& c = batch[i];
            if (c->vm_closed.load(std::memory_order_acquire))
                c->UnregisterPendingTeardownIfClosed();
            else if (std::this_thread::get_id() == c->owner_thread_id)
                c->TryFinalizeVmOnOwner();
            else
                (void)c->ScheduleOwnerFinalizeCheck();
        }
        std::lock_guard<std::mutex> lock(reg.mutex);
        return reg.count;
    }

    /**
     * 析构时优先经预装哨兵以零堆分配方式唤醒所属 Worker 完成关闭：
     * - 绝不调用 shared_from_this()；
     * - 即使处于活动 Lua 调用内，也会延后至最外层受保护 Lua 调用返回后再 lua_close()；
     * - 即使等待超过 dtor_wait_timeout，VmSharedCore 仍由预装哨兵保活直至真正的 lua_close() 结束；
     * - 若哨兵因极端 Worker OOM 提前退出导致回退投递失败，PendingTeardownRegistry 以静态 BSS 零堆分配
     *   存储并与最终关闭互斥（core->mutex -> reg.mutex），支持轮转重试且不为已关闭 VM 保留永久自引用。
     */
    ~LuaVmDomain() noexcept
    {
        auto core = m_core;
        if (!core || !core->initialized.load(std::memory_order_acquire)
            || core->vm_closed.load(std::memory_order_acquire)) {
            return;
        }

        RequestShutdownAsync();

        if (std::this_thread::get_id() == core->owner_thread_id) {
            core->TryFinalizeVmOnOwner();
            return;
        }

        if (IsOnSchedulerWorkerThread())
            return;

        std::unique_lock<std::mutex> lock(core->mutex);
        (void)core->shutdown_cv.wait_for(lock, core->options.dtor_wait_timeout, [&core]() {
            return core->vm_closed.load(std::memory_order_acquire);
        });
    }

    /**
     * @brief 在指定 Worker 上创建并初始化独立 Lua 5.4.9 VM（禁止在任意调度器 Worker 线程上调用）。
     *
     * 所有宿主对象、初始化 promise 与零分配关闭哨兵均在获取 Worker pin 前预分配；
     * 获取 pin 后立即建立 RAII 回滚守卫，确保任意 OOM 或初始化失败均无 pin 残留、无未关闭 VM、无挂死。
     */
    static std::shared_ptr<LuaVmDomain> Create(
        detail::ProcesserId worker_id,
        LuaVmOptions options = {},
        std::function<void(LuaBindings&)> init_bindings = nullptr,
        std::string* out_error = nullptr)
    {
        auto assign_err = [out_error](const char* fallback, const std::string& detail = {}) noexcept {
            if (!out_error)
                return;
            try {
                if (!detail.empty())
                    *out_error = detail;
                else if (fallback)
                    *out_error = fallback;
            } catch (...) {
            }
        };

        if (IsOnSchedulerWorkerThread()) {
            assign_err("LuaVmDomain::Create cannot block on a scheduler worker thread");
            return nullptr;
        }

        struct InitOutcome {
            bool ok{false};
            const char* static_err{nullptr};
            std::string err{};
        };

        std::shared_ptr<VmSharedCore> core;
        std::shared_ptr<LuaVmDomain> domain;
        std::shared_ptr<std::promise<InitOutcome>> init_promise;
        std::future<InitOutcome> init_future;
        ExternalOneShotHandle shutdown_handle{};
        ExternalWaitRequest shutdown_wait{};
        try {
            core = std::make_shared<VmSharedCore>(worker_id, options);
            domain = std::shared_ptr<LuaVmDomain>(new LuaVmDomain(core));
            init_promise = std::make_shared<std::promise<InitOutcome>>();
            init_future = init_promise->get_future();
            shutdown_wait = ExternalWait::OneShot(shutdown_handle);
        } catch (const std::exception& ex) {
            assign_err("LuaVmDomain::Create allocation failed", ex.what());
            return nullptr;
        } catch (...) {
            assign_err("LuaVmDomain::Create allocation failed");
            return nullptr;
        }

        ExternalWorkerPinToken pin{};
        const auto pin_rc = AcquireExternalWorkerPin(worker_id, pin);
        if (pin_rc != ExternalWorkerPinStatus::Ok) {
            assign_err("AcquireExternalWorkerPin failed");
            return nullptr;
        }
        core->pin = pin;
        core->teardown_wake_handle = shutdown_handle;

        struct CreatePinGuard {
            std::shared_ptr<VmSharedCore> core;
            bool armed{true};

            ~CreatePinGuard() noexcept
            {
                if (!armed || !core)
                    return;
                ExternalWorkerPinToken p{};
                {
                    std::lock_guard<std::mutex> lock(core->mutex);
                    if (!core->vm_closed.load(std::memory_order_acquire) && core->pin.Valid())
                        p = core->pin;
                }
                bool rel_ok = true;
                if (p.Valid())
                    rel_ok = (ReleaseExternalWorkerPin(p) == ExternalWorkerPinStatus::Ok);
                {
                    std::lock_guard<std::mutex> lock(core->mutex);
                    core->pin_released.store(rel_ok, std::memory_order_release);
                    core->vm_closed.store(true, std::memory_order_release);
                    core->teardown_failed.store(!rel_ok, std::memory_order_release);
                }
                core->shutdown_cv.notify_all();
            }
        } pin_guard{core, true};

        struct InitAndFinalizeSentinelCtx {
            std::shared_ptr<VmSharedCore> core;
            std::function<void(LuaBindings&)> init_bindings;
            std::shared_ptr<std::promise<InitOutcome>> promise;
            ExternalWaitRequest shutdown_wait;
            bool init_settled{false};
            bool initialized_phase{false};

            void SettleInitNoexcept(bool ok, const char* static_err, std::string&& dynamic_err) noexcept
            {
                if (init_settled || !promise)
                    return;
                try {
                    InitOutcome out{};
                    out.ok = ok;
                    out.static_err = static_err;
                    out.err = std::move(dynamic_err);
                    promise->set_value(std::move(out));
                    init_settled = true;
                    return;
                } catch (...) {
                }
                try {
                    InitOutcome fallback{};
                    fallback.ok = ok;
                    fallback.static_err = static_err ? static_err : "lua vm init failed";
                    promise->set_value(std::move(fallback));
                    init_settled = true;
                } catch (...) {
                }
            }

            ExternalAction Resume(const ExternalResumeInput& input)
            {
                if (!initialized_phase) {
                    initialized_phase = true;
                    std::string err;
                    bool ok = false;
                    try {
                        ok = core->InitializeOnOwner(init_bindings, err);
                    } catch (const std::exception& ex) {
                        ok = false;
                        try {
                            err = ex.what();
                        } catch (...) {
                        }
                    } catch (...) {
                        ok = false;
                    }
                    init_bindings = nullptr;

                    if (!ok) {
                        SettleInitNoexcept(false, "lua vm init failed", std::move(err));
                        promise.reset();
                        return ExternalAction::Fail("lua vm init failed");
                    }

                    core->sentinel_alive.store(true, std::memory_order_release);
                    SettleInitNoexcept(true, nullptr, {});
                    promise.reset();
                    return ExternalAction::Wait(std::move(shutdown_wait));
                }

                if (core->vm_closed.load(std::memory_order_acquire)) {
                    core->sentinel_alive.store(false, std::memory_order_release);
                    return ExternalAction::Complete();
                }

                if (core->IsReadyToFinalize()) {
                    core->TryFinalizeVmOnOwner();
                    core->sentinel_alive.store(false, std::memory_order_release);
                    return ExternalAction::Complete();
                }

                if (input.reason == ExternalResumeReason::WaitFailed) {
                    try {
                        ExternalOneShotHandle next_handle{};
                        ExternalWaitRequest next_wait = ExternalWait::OneShot(next_handle);
                        bool ready_now = false;
                        {
                            std::lock_guard<std::mutex> lock(core->mutex);
                            if (core->vm_closed.load(std::memory_order_acquire)) {
                                core->sentinel_alive.store(false, std::memory_order_release);
                                return ExternalAction::Complete();
                            }
                            core->teardown_wake_handle = next_handle;
                            core->sentinel_notified.store(false, std::memory_order_release);
                            ready_now = core->IsReadyToFinalizeLocked();
                        }
                        if (ready_now) {
                            core->TryFinalizeVmOnOwner();
                            core->sentinel_alive.store(false, std::memory_order_release);
                            return ExternalAction::Complete();
                        }
                        return ExternalAction::Wait(std::move(next_wait));
                    } catch (...) {
                    }
                }

                core->sentinel_alive.store(false, std::memory_order_release);
                if (core->IsReadyToFinalize())
                    core->TryFinalizeVmOnOwner();
                return ExternalAction::Complete();
            }

            void Destroy(ExternalDestroyReason) noexcept
            {
                SettleInitNoexcept(false, "lua vm init cancelled before run", {});
                promise.reset();
                init_bindings = nullptr;
                if (core) {
                    core->sentinel_alive.store(false, std::memory_order_release);
                    core->sentinel_exited.store(true, std::memory_order_release);
                    if (std::this_thread::get_id() == core->owner_thread_id && core->IsReadyToFinalize())
                        core->TryFinalizeVmOnOwner();
                }
            }
        };

        ExternalTaskOptions task_opts{};
        task_opts.placement = ExternalPlacement::FixedWorker;
        task_opts.worker_pin = pin;
        task_opts.desc = "lua_vm_lifecycle_sentinel";

        ExternalSubmitResult sub{};
        try {
            sub = SubmitExternalTask(
                task_opts,
                InitAndFinalizeSentinelCtx{
                    core, std::move(init_bindings), std::move(init_promise), std::move(shutdown_wait), false, false});
        } catch (const std::exception& ex) {
            assign_err("SubmitExternalTask threw during LuaVmDomain::Create", ex.what());
            return nullptr;
        } catch (...) {
            assign_err("SubmitExternalTask threw during LuaVmDomain::Create");
            return nullptr;
        }

        if (!sub.ok) {
            assign_err("SubmitExternalTask failed during LuaVmDomain::Create", sub.error);
            return nullptr;
        }

        InitOutcome outcome{};
        try {
            outcome = init_future.get();
        } catch (const std::exception& ex) {
            assign_err("lua vm init future failed", ex.what());
            return nullptr;
        } catch (...) {
            assign_err("lua vm init future failed");
            return nullptr;
        }

        if (!outcome.ok) {
            assign_err(outcome.static_err ? outcome.static_err : "lua vm init failed", outcome.err);
            return nullptr;
        }

        pin_guard.armed = false;
        return domain;
    }

    detail::ProcesserId WorkerId() const noexcept { return m_core->worker_id; }

    ExternalWorkerPinToken WorkerPin() const noexcept { return m_core->pin; }

    std::thread::id OwnerThreadId() const noexcept { return m_core->owner_thread_id; }

    LuaVmMemoryState& MemoryState() noexcept { return m_core->memory; }

    void SetReceiveValidator(ReceiveValidator validator)
    {
        auto holder = validator ? std::make_shared<const ReceiveValidator>(std::move(validator))
                                : std::shared_ptr<const ReceiveValidator>{};
        std::lock_guard<std::mutex> lock(m_core->validator_mutex);
        m_core->receive_validator = std::move(holder);
    }

    void SetTraceThreadHook(std::function<void(detail::CoroutineId, std::thread::id)> hook)
    {
        std::lock_guard<std::mutex> lock(m_core->validator_mutex);
        m_core->trace_thread_hook = std::move(hook);
    }

    /**
     * @brief 在所属 Worker 的受保护 Lua 边界内同步执行一次绑定/查询操作。
     * 所属线程直接就地执行并计入活动 Lua 调用深度；其他调度器 Worker 线程拒绝同步等待并返回 false。
     */
    bool RunOnOwner(std::function<void(LuaBindings&)> fn)
    {
        auto core = m_core;
        if (!core || core->shutting_down.load(std::memory_order_acquire)
            || core->vm_closed.load(std::memory_order_acquire)) {
            return false;
        }
        if (std::this_thread::get_id() == core->owner_thread_id)
            return core->RunBindingsProtectedOnOwner(fn, nullptr);
        if (IsOnSchedulerWorkerThread())
            return false;

        std::shared_ptr<std::promise<bool>> done;
        std::future<bool> fut;
        try {
            done = std::make_shared<std::promise<bool>>();
            fut = done->get_future();
        } catch (...) {
            return false;
        }

        struct OwnerOpCtx {
            std::shared_ptr<VmSharedCore> core;
            std::function<void(LuaBindings&)> fn;
            std::shared_ptr<std::promise<bool>> done;
            bool settled{false};

            void SettleNoexcept(bool ok) noexcept
            {
                if (settled || !done)
                    return;
                try {
                    done->set_value(ok);
                    settled = true;
                } catch (...) {
                }
            }

            ExternalAction Resume(const ExternalResumeInput&)
            {
                const bool ok = core->RunBindingsProtectedOnOwner(fn, nullptr);
                fn = nullptr;
                SettleNoexcept(ok);
                done.reset();
                return ExternalAction::Complete();
            }

            void Destroy(ExternalDestroyReason) noexcept
            {
                fn = nullptr;
                SettleNoexcept(false);
                done.reset();
            }
        };

        ExternalTaskOptions opts{};
        opts.placement = ExternalPlacement::FixedWorker;
        opts.worker_pin = core->pin;
        opts.desc = "lua_vm_owner_op";
        try {
            auto sub = SubmitExternalTask(opts, OwnerOpCtx{core, std::move(fn), std::move(done), false});
            if (!sub.ok)
                return false;
            return fut.get();
        } catch (...) {
            return false;
        }
    }

    /**
     * @brief 向本 VM 域提交一条独立调度的 Lua 协程任务。
     * 追踪链表节点在提交前预分配，接纳后经 noexcept splice 入表，杜绝 OOM 丢失取消追踪。
     */
    LuaTaskResult Spawn(std::string script, LuaTaskOptions options = {})
    {
        auto core = m_core;
        LuaTaskResult res{};
        if (!core) {
            res.error = "lua vm core is null";
            return res;
        }
        std::shared_ptr<SlotRecord> tracker;
        std::list<std::shared_ptr<SlotRecord>> pending_node;
        try {
            tracker = std::make_shared<SlotRecord>();
            pending_node.push_back(tracker);
        } catch (const std::exception& ex) {
            res.error = ex.what();
            return res;
        }

        {
            std::lock_guard<std::mutex> lock(core->mutex);
            if (!core->initialized.load(std::memory_order_acquire)
                || core->shutting_down.load(std::memory_order_acquire)
                || core->vm_closed.load(std::memory_order_acquire)) {
                res.error = "lua vm is shutting down or closed";
                return res;
            }
            if (core->options.max_inflight_tasks > 0 && core->active_tasks >= core->options.max_inflight_tasks) {
                res.error = "lua vm inflight task limit exceeded";
                return res;
            }
            ++core->active_tasks;
        }

        const int budget =
            options.instruction_budget >= 0 ? options.instruction_budget : core->options.default_instruction_budget;

        auto user_on_complete = std::move(options.on_complete);

        struct TaskStateWrapper {
            std::shared_ptr<VmSharedCore> core;
            std::shared_ptr<TaskState> state;

            ExternalAction Resume(const ExternalResumeInput& input) { return core->ResumeTask(*state, input); }

            void Destroy(ExternalDestroyReason reason) noexcept { core->DestroyTaskOnOwner(*state, reason); }
        };

        ExternalSubmitResult sub{};
        try {
            ExternalTaskOptions ext_opts{};
            ext_opts.placement = ExternalPlacement::FixedWorker;
            ext_opts.worker_pin = core->pin;
            ext_opts.desc = options.name.empty() ? "lua_coro" : options.name.c_str();
            ext_opts.on_complete =
                [core, tracker, user_on_complete = std::move(user_on_complete)](const ExternalCompletionInfo& info) {
                    struct SlotReleaseGuard {
                        std::shared_ptr<VmSharedCore> core_ref;
                        std::shared_ptr<SlotRecord> tr;

                        ~SlotReleaseGuard() noexcept
                        {
                            if (!tr->released.exchange(true, std::memory_order_acq_rel))
                                core_ref->FinishTaskSlotOnOwner(*tr);
                        }
                    } release_guard{core, tracker};

                    core->RecordCompletionStats(info);
                    if (user_on_complete)
                        user_on_complete(info);
                };

            sub = SubmitExternalTaskFactory(
                ext_opts,
                [core,
                 script = std::move(script),
                 name = options.name,
                 budget,
                 fail_on_delivery_error = options.fail_on_delivery_error]() -> TaskStateWrapper {
                    auto st = std::make_shared<TaskState>();
                    st->core = core;
                    st->script = script;
                    st->name = name;
                    st->instruction_budget = budget;
                    st->fail_on_delivery_error = fail_on_delivery_error;
                    core->InitTaskOnOwner(*st);
                    return TaskStateWrapper{core, std::move(st)};
                });
        } catch (const std::exception& ex) {
            if (!tracker->released.exchange(true, std::memory_order_acq_rel))
                core->OnSubmitFailedSlotRelease();
            res.error = ex.what();
            return res;
        } catch (...) {
            if (!tracker->released.exchange(true, std::memory_order_acq_rel))
                core->OnSubmitFailedSlotRelease();
            res.error = "unknown exception during Lua task submission";
            return res;
        }

        if (!sub.ok) {
            if (!tracker->released.exchange(true, std::memory_order_acq_rel))
                core->OnSubmitFailedSlotRelease();
            res.error = sub.error;
            return res;
        }

        core->submitted_tasks.fetch_add(1, std::memory_order_relaxed);
        bool cancel_now = false;
        {
            std::lock_guard<std::mutex> lock(core->mutex);
            tracker->id = sub.id;
            tracker->token = sub.cancel_token;
            if (!tracker->terminal) {
                if (core->shutting_down.load(std::memory_order_acquire)) {
                    cancel_now = true;
                } else {
                    /* noexcept 零分配入链，绝不因登记 OOM 丢失已接纳任务的取消追踪。 */
                    core->active_slots.splice(core->active_slots.end(), pending_node);
                    tracker->in_list = true;
                    tracker->list_it = std::prev(core->active_slots.end());
                }
            }
        }
        if (cancel_now)
            (void)sub.cancel_token.RequestCancel();

        res.ok = true;
        res.id = sub.id;
        res.cancel_token = sub.cancel_token;
        return res;
    }

    /**
     * @brief 异步发起独立 VM 关闭：封新任务、零分配分批锁外取消在途等待、零分配唤醒预装所属 Worker 哨兵。
     */
    void RequestShutdownAsync() noexcept
    {
        auto core = m_core;
        if (!core)
            return;

        {
            std::lock_guard<std::mutex> lock(core->mutex);
            core->shutting_down.store(true, std::memory_order_release);
        }

        /* 固定栈批次提取未取消令牌并在锁外调用 RequestCancel()，零堆分配且不持锁回调。 */
        for (;;) {
            ExternalCancelToken batch[64];
            size_t count = 0;
            {
                std::lock_guard<std::mutex> lock(core->mutex);
                for (const auto& rec : core->active_slots) {
                    if (rec && !rec->cancel_issued && rec->token.Valid()) {
                        rec->cancel_issued = true;
                        batch[count++] = rec->token;
                        if (count == 64)
                            break;
                    }
                }
            }
            if (count == 0)
                break;
            for (size_t i = 0; i < count; ++i)
                (void)batch[i].RequestCancel();
        }

        core->TriggerOwnerFinalizeNoexcept();
    }

    /**
     * @brief 请求独立关闭本 VM，在给定超时内等待活跃任务排空并在所属 Worker 释放 VM 与归属凭证。
     * 若在任意调度器 Worker 线程调用，绝不阻塞等待条件变量；所属线程在无活动 Lua 调用时就地收口，
     * 在活动 Lua 调用内则安全延后至最外层受保护 Lua 调用返回后执行 lua_close()。
     */
    LuaShutdownReport RequestShutdown(std::chrono::milliseconds drain_timeout = std::chrono::milliseconds(3000))
    {
        auto core = m_core;
        RequestShutdownAsync();

        LuaShutdownReport report{};
        if (!core)
            return report;

        if (std::this_thread::get_id() == core->owner_thread_id) {
            core->TryFinalizeVmOnOwner();
            std::lock_guard<std::mutex> lock(core->mutex);
            report.vm_closed = core->vm_closed.load(std::memory_order_acquire);
            report.pin_released = core->pin_released.load(std::memory_order_acquire);
            report.teardown_failed = core->teardown_failed.load(std::memory_order_acquire);
            report.pending_tasks = core->active_tasks;
            report.drained = report.vm_closed && report.pending_tasks == 0;
            return report;
        }

        if (IsOnSchedulerWorkerThread()) {
            std::lock_guard<std::mutex> lock(core->mutex);
            report.vm_closed = core->vm_closed.load(std::memory_order_acquire);
            report.pin_released = core->pin_released.load(std::memory_order_acquire);
            report.teardown_failed = core->teardown_failed.load(std::memory_order_acquire);
            report.pending_tasks = core->active_tasks;
            report.drained = report.vm_closed && report.pending_tasks == 0;
            return report;
        }

        std::unique_lock<std::mutex> lock(core->mutex);
        core->shutdown_cv.wait_for(
            lock, drain_timeout, [&core]() { return core->vm_closed.load(std::memory_order_acquire); });
        report.vm_closed = core->vm_closed.load(std::memory_order_acquire);
        report.pin_released = core->pin_released.load(std::memory_order_acquire);
        report.teardown_failed = core->teardown_failed.load(std::memory_order_acquire);
        report.pending_tasks = core->active_tasks;
        report.drained = report.vm_closed && report.pending_tasks == 0;
        return report;
    }

    /**
     * @brief 等待之前未排空关闭在延迟对端完成后彻底关闭 VM（禁止在调度器 Worker 线程调用）。
     */
    bool WaitClosed(std::chrono::milliseconds timeout)
    {
        auto core = m_core;
        if (!core || IsOnSchedulerWorkerThread())
            return false;
        std::unique_lock<std::mutex> lock(core->mutex);
        return core->shutdown_cv.wait_for(
            lock, timeout, [&core]() { return core->vm_closed.load(std::memory_order_acquire); });
    }

    LuaVmStatsSnapshot Stats(bool query_lua_gc = false)
    {
        auto core = m_core;
        LuaVmStatsSnapshot snap{};
        if (!core)
            return snap;
        snap.submitted_tasks = core->submitted_tasks.load(std::memory_order_relaxed);
        snap.completed_tasks = core->completed_tasks.load(std::memory_order_relaxed);
        snap.failed_tasks = core->failed_tasks.load(std::memory_order_relaxed);
        snap.resume_slices = core->resume_slices.load(std::memory_order_relaxed);
        snap.delivery_confirmed = core->delivery_confirmed.load(std::memory_order_relaxed);
        snap.delivery_failed = core->delivery_failed.load(std::memory_order_relaxed);
        snap.close_errors = core->close_errors.load(std::memory_order_relaxed);
        snap.budget_exhausted = core->budget_exhausted.load(std::memory_order_relaxed);
        snap.lua_alloc_bytes = core->memory.current_bytes.load(std::memory_order_relaxed);
        snap.lua_peak_bytes = core->memory.peak_bytes.load(std::memory_order_relaxed);
        snap.lua_alloc_failures = core->memory.alloc_failures.load(std::memory_order_relaxed);
        snap.vm_closed = core->vm_closed.load(std::memory_order_acquire);
        snap.teardown_failed = core->teardown_failed.load(std::memory_order_acquire);
        {
            std::lock_guard<std::mutex> lock(core->mutex);
            snap.active_tasks = core->active_tasks;
        }
        if (query_lua_gc && !snap.vm_closed && !core->shutting_down.load(std::memory_order_acquire)) {
            size_t gc_bytes = 0;
            (void)RunOnOwner([&gc_bytes](LuaBindings& b) {
                lua_State* state = b.RawState();
                const int kb = lua_gc(state, LUA_GCCOUNT, 0);
                const int rem = lua_gc(state, LUA_GCCOUNTB, 0);
                gc_bytes = static_cast<size_t>(kb) * 1024U + static_cast<size_t>(rem);
            });
            snap.lua_gc_bytes = gc_bytes;
        }
        return snap;
    }

    std::vector<std::string> CloseErrorMessages() const
    {
        std::lock_guard<std::mutex> lock(m_core->close_err_mutex);
        return m_core->close_error_messages;
    }

private:
    friend struct LuaVmDomainTestAccess;

    explicit LuaVmDomain(std::shared_ptr<VmSharedCore> core) noexcept
        : m_core(std::move(core))
    {
    }

    std::shared_ptr<VmSharedCore> m_core;
};

/**
 * 先分配 UdBox 并置 alive=false、挂接带 __metatable 与幂等 __gc 的元表，
 * 再调用 Construct 构造非平凡成员，确保任何 OOM 跳转既不泄漏也不重复析构。
 */
inline void LuaBindings::SetSignal(const char* global_name, const sync::CoSignal::SPtr& signal)
{
    auto* box =
        static_cast<UdBox<LuaVmDomain::SignalUd>*>(lua_newuserdatauv(m_L, sizeof(UdBox<LuaVmDomain::SignalUd>), 0));
    box->alive = false;
    luaL_getmetatable(m_L, LuaVmDomain::kMtSignal);
    lua_setmetatable(m_L, -2);
    box->Construct(LuaVmDomain::SignalUd{signal});
    lua_setglobal(m_L, global_name);
}

inline void LuaBindings::SetMutex(const char* global_name, const sync::CoMutex::SPtr& mutex)
{
    auto* box =
        static_cast<UdBox<LuaVmDomain::MutexUd>*>(lua_newuserdatauv(m_L, sizeof(UdBox<LuaVmDomain::MutexUd>), 0));
    box->alive = false;
    luaL_getmetatable(m_L, LuaVmDomain::kMtMutex);
    lua_setmetatable(m_L, -2);
    box->Construct(LuaVmDomain::MutexUd{mutex});
    lua_setglobal(m_L, global_name);
}

template <class TChan>
inline void PushTypedChan(lua_State* L, const char* global_name, LuaChanKind kind, const std::shared_ptr<TChan>& ch)
{
    auto* box = static_cast<UdBox<LuaVmDomain::ChanUd>*>(lua_newuserdatauv(L, sizeof(UdBox<LuaVmDomain::ChanUd>), 0));
    box->alive = false;
    luaL_getmetatable(L, LuaVmDomain::kMtChan);
    lua_setmetatable(L, -2);
    box->Construct(LuaVmDomain::ChanUd{kind, ch});
    lua_setglobal(L, global_name);
}

inline void LuaBindings::SetChan(const char* global_name, const ChanInt0::SPtr& ch)
{
    PushTypedChan(m_L, global_name, LuaChanKind::Int0, ch);
}

inline void LuaBindings::SetChan(const char* global_name, const ChanInt1::SPtr& ch)
{
    PushTypedChan(m_L, global_name, LuaChanKind::Int1, ch);
}

inline void LuaBindings::SetChan(const char* global_name, const ChanInt64::SPtr& ch)
{
    PushTypedChan(m_L, global_name, LuaChanKind::Int64, ch);
}

inline void LuaBindings::SetChan(const char* global_name, const ChanStr0::SPtr& ch)
{
    PushTypedChan(m_L, global_name, LuaChanKind::Str0, ch);
}

inline void LuaBindings::SetChan(const char* global_name, const ChanStr1::SPtr& ch)
{
    PushTypedChan(m_L, global_name, LuaChanKind::Str1, ch);
}

inline void LuaBindings::SetChan(const char* global_name, const ChanStr64::SPtr& ch)
{
    PushTypedChan(m_L, global_name, LuaChanKind::Str64, ch);
}

inline void LuaBindings::SetInt(const char* global_name, lua_Integer value)
{
    lua_pushinteger(m_L, value);
    lua_setglobal(m_L, global_name);
}

inline void LuaBindings::SetString(const char* global_name, const std::string& value)
{
    lua_pushlstring(m_L, value.data(), value.size());
    lua_setglobal(m_L, global_name);
}

inline void LuaBindings::SetCFunction(const char* global_name, lua_CFunction fn)
{
    lua_pushcfunction(m_L, fn);
    lua_setglobal(m_L, global_name);
}

} /* namespace bbt::co::lua_host */
