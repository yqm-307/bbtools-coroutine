#include "MiniLuaHost.hpp"

#include <chrono>
#include <cstdio>
#include <limits>
#include <utility>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

namespace bbt::example {

namespace {

enum class PendingOp {
    None,
    Yield,
    Sleep,
    ChanRead,
    ChanWrite,
    SignalWait,
    MutexLock,
    SelectRead,
};

struct ProbeState {
    bbt::co::sync::CoSignal::SPtr done{bbt::co::sync::CoSignal::Create()};
    std::atomic<bbt::co::detail::ProcesserId> worker_id{BBT_COROUTINE_INVALID_PROCESSER_ID};
};

class ProbeTask {
public:
    explicit ProbeTask(std::shared_ptr<ProbeState> state)
        : m_state(std::move(state))
    {
    }

    bbt::co::ExternalAction Resume(const bbt::co::ExternalResumeInput& in)
    {
        m_state->worker_id.store(in.worker_id, std::memory_order_release);
        m_state->done->Notify();
        return bbt::co::ExternalAction::Complete();
    }

    void Destroy(bbt::co::ExternalDestroyReason) noexcept { m_state->done->Notify(); }

private:
    std::shared_ptr<ProbeState> m_state;
};

struct VmOwnerState {
    bbt::co::sync::CoSignal::SPtr ready{bbt::co::sync::CoSignal::Create()};
    bbt::co::sync::CoSignal::SPtr close_req{bbt::co::sync::CoSignal::Create()};
    bbt::co::sync::CoSignal::SPtr closed{bbt::co::sync::CoSignal::Create()};
    std::atomic<bool> init_ok{false};
};

} // namespace

struct MiniLuaVm::PendingYield {
    PendingOp op{PendingOp::None};
    std::string key;
    bbt::co::ExternalAction action{bbt::co::ExternalAction::Complete()};
};

class MiniLuaVm::LuaCoroutineTask {
public:
    LuaCoroutineTask(std::shared_ptr<MiniLuaVm> vm, std::string name, std::string script)
        : m_vm(std::move(vm))
        , m_name(std::move(name))
        , m_script(std::move(script))
    {
    }

    bbt::co::ExternalAction Resume(const bbt::co::ExternalResumeInput& in)
    {
        lua_State* main_L = m_vm->m_L;
        if (main_L == nullptr)
            return bbt::co::ExternalAction::Fail("Lua VM is closed");

        int narg = 0;
        if (m_co == nullptr) {
            /**
             * 首次进入：在 Lua 堆上创建独立 lua_State 线程并用 registry 引用保活。
             */
            m_co = lua_newthread(main_L);
            m_thread_ref = luaL_ref(main_L, LUA_REGISTRYINDEX);
            if (luaL_loadbuffer(m_co, m_script.data(), m_script.size(), m_name.c_str()) != LUA_OK) {
                std::string err = lua_tostring(m_co, -1) ? lua_tostring(m_co, -1) : "load error";
                lua_settop(m_co, 0);
                return bbt::co::ExternalAction::Fail(std::move(err));
            }
        } else {
            /**
             * 从等待恢复：把调度器交付的等待结果压回 Lua 栈作为 yield 返回值。
             */
            narg = _PushResumeResult(in);
        }

        PendingYield pending;
        m_vm->m_active_task = this;
        m_vm->m_active_pending = &pending;
        int nres = 0;
        const int status = lua_resume(m_co, main_L, narg, &nres);
        m_vm->m_active_pending = nullptr;
        m_vm->m_active_task = nullptr;

        if (status == LUA_OK) {
            lua_pop(m_co, nres);
            return bbt::co::ExternalAction::Complete();
        }

        if (status == LUA_YIELD) {
            lua_pop(m_co, nres);
            if (pending.op == PendingOp::None)
                return bbt::co::ExternalAction::Ready();
            m_pending_op = pending.op;
            m_pending_key = std::move(pending.key);
            return std::move(pending.action);
        }

        /**
         * 错误分支先提取栈顶错误对象，再清理协程栈，避免提前弹栈丢失诊断信息。
         */
        std::string err = lua_tostring(m_co, -1) ? lua_tostring(m_co, -1) : "runtime error";
        lua_settop(m_co, 0);
        return bbt::co::ExternalAction::Fail(std::move(err));
    }

    void Destroy(bbt::co::ExternalDestroyReason) noexcept
    {
        /**
         * 终态前确定性释放未显式解锁的租约，不依赖 Lua GC。
         */
        m_held_leases.clear();
        if (m_vm && m_vm->m_L != nullptr && m_thread_ref != LUA_NOREF) {
            luaL_unref(m_vm->m_L, LUA_REGISTRYINDEX, m_thread_ref);
        }
        m_thread_ref = LUA_NOREF;
        m_co = nullptr;
    }

    bool UnlockMutex(const std::string& name)
    {
        auto it = m_held_leases.find(name);
        if (it == m_held_leases.end())
            return false;
        const auto rc = it->second.Unlock();
        m_held_leases.erase(it);
        return rc == bbt::co::ExternalMutexUnlockStatus::Ok;
    }

private:
    int _PushResumeResult(const bbt::co::ExternalResumeInput& in)
    {
        const PendingOp op = m_pending_op;
        std::string key = std::move(m_pending_key);
        m_pending_op = PendingOp::None;
        m_pending_key.clear();

        switch (op) {
        case PendingOp::Yield:
            return 0;
        case PendingOp::Sleep:
        case PendingOp::SignalWait:
            lua_pushboolean(m_co, in.reason == bbt::co::ExternalResumeReason::WaitCompleted ? 1 : 0);
            return 1;
        case PendingOp::ChanRead: {
            if (!lua_checkstack(m_co, 2))
                return 0;
            auto* res = in.wait_result.TryGet<bbt::co::ExternalChannelReadResult<int, 4>>();
            if (res && res->status == bbt::co::ExternalChannelStatus::Ok && res->delivery) {
                const int v = res->delivery->TakeValue();
                lua_pushboolean(m_co, 1);
                lua_pushinteger(m_co, v);
                res->delivery->Confirm();
                return 2;
            }
            lua_pushboolean(m_co, 0);
            lua_pushnil(m_co);
            return 2;
        }
        case PendingOp::ChanWrite: {
            auto* res = in.wait_result.TryGet<bbt::co::ExternalChannelWriteResult>();
            const bool ok = (res && res->status == bbt::co::ExternalChannelStatus::Ok);
            lua_pushboolean(m_co, ok ? 1 : 0);
            return 1;
        }
        case PendingOp::MutexLock: {
            auto* lease = in.wait_result.TryGet<bbt::co::ExternalMutexLease>();
            if (in.reason == bbt::co::ExternalResumeReason::WaitCompleted && lease && lease->Valid()) {
                /**
                 * 跨切片持锁必须移出 wait_result 保存到任务状态中。
                 */
                m_held_leases[key] = std::move(*lease);
                lua_pushboolean(m_co, 1);
                return 1;
            }
            lua_pushboolean(m_co, 0);
            return 1;
        }
        case PendingOp::SelectRead: {
            if (!lua_checkstack(m_co, 3))
                return 0;
            auto* res = in.wait_result.TryGet<bbt::co::ExternalSelectResult>();
            if (!res) {
                lua_pushliteral(m_co, "failed");
                lua_pushinteger(m_co, 0);
                lua_pushnil(m_co);
                return 3;
            }
            if (res->status == bbt::co::ExternalSelectStatus::TimedOut) {
                lua_pushliteral(m_co, "timeout");
                lua_pushinteger(m_co, 0);
                lua_pushnil(m_co);
                return 3;
            }
            if (res->status == bbt::co::ExternalSelectStatus::Selected) {
                const int lua_idx = res->index + 1;
                if (res->closed) {
                    lua_pushliteral(m_co, "closed");
                    lua_pushinteger(m_co, lua_idx);
                    lua_pushnil(m_co);
                    return 3;
                }
                auto* delivery = res->delivery.TryGet<bbt::co::ExternalChannelDelivery<int, 4>>();
                if (res->has_value && delivery) {
                    const int v = delivery->TakeValue();
                    lua_pushliteral(m_co, "chan");
                    lua_pushinteger(m_co, lua_idx);
                    lua_pushinteger(m_co, v);
                    delivery->Confirm();
                    return 3;
                }
            }
            lua_pushliteral(m_co, "failed");
            lua_pushinteger(m_co, 0);
            lua_pushnil(m_co);
            return 3;
        }
        case PendingOp::None:
            return 0;
        }
        return 0;
    }

    std::shared_ptr<MiniLuaVm> m_vm;
    std::string m_name;
    std::string m_script;
    lua_State* m_co{nullptr};
    int m_thread_ref{LUA_NOREF};
    PendingOp m_pending_op{PendingOp::None};
    std::string m_pending_key;
    std::unordered_map<std::string, bbt::co::ExternalMutexLease> m_held_leases;
};

std::shared_ptr<MiniLuaVm> MiniLuaVm::Create()
{
    return std::shared_ptr<MiniLuaVm>(new MiniLuaVm());
}

void MiniLuaVm::BindChan(std::string name, IntChan::SPtr ch)
{
    m_chans[std::move(name)] = std::move(ch);
}

void MiniLuaVm::BindSignal(std::string name, bbt::co::sync::CoSignal::SPtr sig)
{
    m_signals[std::move(name)] = std::move(sig);
}

void MiniLuaVm::BindMutex(std::string name, bbt::co::sync::CoMutex::SPtr mtx)
{
    m_mutexes[std::move(name)] = std::move(mtx);
}

bbt_co_async bool MiniLuaVm::Open()
{
    auto probe_state = std::make_shared<ProbeState>();
    auto probe_res = bbt::co::SubmitExternalTask(bbt::co::ExternalTaskOptions{}, ProbeTask{probe_state});
    if (!probe_res.ok)
        return false;

    if ((bbt_co_await probe_state->done->Wait()) != bbt::co::WaitStatus::Completed) {
        (void)probe_res.cancel_token.RequestCancel();
        return false;
    }

    const auto worker_id = probe_state->worker_id.load(std::memory_order_acquire);
    if (worker_id == BBT_COROUTINE_INVALID_PROCESSER_ID)
        return false;

    if (bbt::co::AcquireExternalWorkerPin(worker_id, m_pin) != bbt::co::ExternalWorkerPinStatus::Ok)
        return false;

    /**
     * 在固定 Worker 上提交单一生命周期守护任务 VmOwnerTask：
     *   1. 首次 Resume 创建 lua_State 并通知 ready，随后挂起等待 close_req；
     *   2. 无论正常 Close() 触发 close_req 还是 Open() 取消触发 RequestCancel()，
     *      均由同一个已接纳任务在固定 Worker 的 Destroy() 中唯一执行 lua_close()，
     *      不依赖二次 SubmitExternalTask。
     */
    auto owner_state = std::make_shared<VmOwnerState>();

    class VmOwnerTask {
    public:
        VmOwnerTask(std::shared_ptr<MiniLuaVm> vm, std::shared_ptr<VmOwnerState> state)
            : m_vm(std::move(vm))
            , m_state(std::move(state))
        {
        }

        bbt::co::ExternalAction Resume(const bbt::co::ExternalResumeInput& in)
        {
            if (in.reason == bbt::co::ExternalResumeReason::FirstRun) {
                if (in.cancel_requested) {
                    m_state->ready->Notify();
                    return bbt::co::ExternalAction::Complete();
                }
                const bool ok = m_vm->_InitLuaOnWorker();
                m_state->init_ok.store(ok, std::memory_order_release);
                m_state->ready->Notify();
                if (!ok)
                    return bbt::co::ExternalAction::Complete();
                return bbt::co::ExternalAction::Wait(bbt::co::ExternalWaitSignal(m_state->close_req));
            }
            return bbt::co::ExternalAction::Complete();
        }

        void Destroy(bbt::co::ExternalDestroyReason) noexcept
        {
            if (m_vm && m_vm->m_L != nullptr) {
                lua_close(m_vm->m_L);
                m_vm->m_L = nullptr;
            }
            m_state->ready->Notify();
            m_state->closed->Notify();
        }

    private:
        std::shared_ptr<MiniLuaVm> m_vm;
        std::shared_ptr<VmOwnerState> m_state;
    };

    bbt::co::ExternalTaskOptions opts;
    opts.placement = bbt::co::ExternalPlacement::FixedWorker;
    opts.worker_pin = m_pin;
    opts.desc = "mini_lua_owner";
    auto owner_res = bbt::co::SubmitExternalTask(std::move(opts), VmOwnerTask{shared_from_this(), owner_state});
    if (!owner_res.ok) {
        (void)bbt::co::ReleaseExternalWorkerPin(m_pin);
        m_pin = {};
        return false;
    }

    const auto wait_rc = bbt_co_await owner_state->ready->Wait();
    if (wait_rc != bbt::co::WaitStatus::Completed || !owner_state->init_ok.load(std::memory_order_acquire)) {
        /**
         * 唤醒/取消已接纳的 VmOwnerTask 自行在固定 Worker 上关闭 lua_State，
         * 再释放 pin（运行时保证在途固定任务结算前不退役该 Worker）。
         */
        owner_state->close_req->Notify();
        (void)owner_res.cancel_token.RequestCancel();
        (void)bbt::co::ReleaseExternalWorkerPin(m_pin);
        m_pin = {};
        return false;
    }

    m_owner_cancel = owner_res.cancel_token;
    m_close_signal = owner_state->close_req;
    m_closed_signal = owner_state->closed;
    return true;
}

std::shared_ptr<MiniLuaTaskStatus> MiniLuaVm::Spawn(std::string name, std::string script, std::function<void()> on_fail)
{
    if (!m_pin.Valid())
        return nullptr;

    auto status = std::make_shared<MiniLuaTaskStatus>();
    bbt::co::ExternalTaskOptions opts;
    opts.placement = bbt::co::ExternalPlacement::FixedWorker;
    opts.worker_pin = m_pin;
    opts.desc = "mini_lua_co";
    opts.on_complete = [status, on_fail = std::move(on_fail)](const bbt::co::ExternalCompletionInfo& info) {
        const bool ok = (info.destroy_reason == bbt::co::ExternalDestroyReason::Completed);
        status->ok.store(ok, std::memory_order_release);
        if (!ok) {
            if (!info.error_message.empty()) {
                std::fprintf(stderr, "[MiniLuaVm] coroutine failed: %s\n", info.error_message.c_str());
            }
            if (on_fail)
                on_fail();
        }
        status->done->Notify();
    };

    auto res = bbt::co::SubmitExternalTask(
        std::move(opts), LuaCoroutineTask{shared_from_this(), std::move(name), std::move(script)});
    if (!res.ok)
        return nullptr;
    return status;
}

bbt_co_async bool MiniLuaVm::Close()
{
    if (!m_pin.Valid())
        return true;

    if (m_close_signal)
        m_close_signal->Notify();

    bool closed_ok = true;
    if (m_closed_signal) {
        closed_ok = (bbt_co_await m_closed_signal->Wait()) == bbt::co::WaitStatus::Completed;
    }

    const auto rel_rc = bbt::co::ReleaseExternalWorkerPin(m_pin);
    m_pin = {};
    m_owner_cancel = {};
    m_close_signal.reset();
    m_closed_signal.reset();
    return closed_ok && rel_rc == bbt::co::ExternalWorkerPinStatus::Ok;
}

MiniLuaVm* MiniLuaVm::_GetVm(lua_State* L)
{
    return static_cast<MiniLuaVm*>(lua_touserdata(L, lua_upvalueindex(1)));
}

int MiniLuaVm::_LuaYield(lua_State* L)
{
    auto* vm = _GetVm(L);
    vm->m_active_pending->op = PendingOp::Yield;
    vm->m_active_pending->action = bbt::co::ExternalAction::Ready();
    return lua_yield(L, 0);
}

int MiniLuaVm::_LuaSleep(lua_State* L)
{
    auto* vm = _GetVm(L);
    const lua_Integer ms = luaL_checkinteger(L, 1);
    if (ms < 0 || ms > std::numeric_limits<int>::max())
        return luaL_error(L, "sleep duration out of range");

    vm->m_active_pending->op = PendingOp::Sleep;
    vm->m_active_pending->action =
        bbt::co::ExternalAction::Wait(bbt::co::ExternalWait::SleepFor(std::chrono::milliseconds(ms)));
    return lua_yield(L, 0);
}

int MiniLuaVm::_LuaChanRead(lua_State* L)
{
    auto* vm = _GetVm(L);
    const char* name = luaL_checkstring(L, 1);
    auto it = vm->m_chans.find(name);
    if (it == vm->m_chans.end())
        return luaL_error(L, "unknown channel: %s", name);

    vm->m_active_pending->op = PendingOp::ChanRead;
    vm->m_active_pending->action = bbt::co::ExternalAction::Wait(bbt::co::ExternalWaitChanRead(it->second));
    return lua_yield(L, 0);
}

int MiniLuaVm::_LuaChanWrite(lua_State* L)
{
    auto* vm = _GetVm(L);
    const char* name = luaL_checkstring(L, 1);
    const lua_Integer raw = luaL_checkinteger(L, 2);
    if (raw < std::numeric_limits<int>::min() || raw > std::numeric_limits<int>::max())
        return luaL_error(L, "channel value out of int range");

    auto it = vm->m_chans.find(name);
    if (it == vm->m_chans.end())
        return luaL_error(L, "unknown channel: %s", name);

    vm->m_active_pending->op = PendingOp::ChanWrite;
    vm->m_active_pending->action =
        bbt::co::ExternalAction::Wait(bbt::co::ExternalWaitChanWrite(it->second, static_cast<int>(raw)));
    return lua_yield(L, 0);
}

int MiniLuaVm::_LuaChanClose(lua_State* L)
{
    auto* vm = _GetVm(L);
    const char* name = luaL_checkstring(L, 1);
    auto it = vm->m_chans.find(name);
    if (it == vm->m_chans.end())
        return luaL_error(L, "unknown channel: %s", name);
    it->second->Close();
    return 0;
}

int MiniLuaVm::_LuaSignalWait(lua_State* L)
{
    auto* vm = _GetVm(L);
    const char* name = luaL_checkstring(L, 1);
    auto it = vm->m_signals.find(name);
    if (it == vm->m_signals.end())
        return luaL_error(L, "unknown signal: %s", name);

    vm->m_active_pending->op = PendingOp::SignalWait;
    vm->m_active_pending->action = bbt::co::ExternalAction::Wait(bbt::co::ExternalWaitSignal(it->second));
    return lua_yield(L, 0);
}

int MiniLuaVm::_LuaSignalNotify(lua_State* L)
{
    auto* vm = _GetVm(L);
    const char* name = luaL_checkstring(L, 1);
    auto it = vm->m_signals.find(name);
    if (it == vm->m_signals.end())
        return luaL_error(L, "unknown signal: %s", name);
    it->second->Notify();
    return 0;
}

int MiniLuaVm::_LuaMutexLock(lua_State* L)
{
    auto* vm = _GetVm(L);
    const char* name = luaL_checkstring(L, 1);
    auto it = vm->m_mutexes.find(name);
    if (it == vm->m_mutexes.end())
        return luaL_error(L, "unknown mutex: %s", name);

    vm->m_active_pending->op = PendingOp::MutexLock;
    vm->m_active_pending->key = name;
    vm->m_active_pending->action = bbt::co::ExternalAction::Wait(bbt::co::ExternalWaitMutexLock(it->second));
    return lua_yield(L, 0);
}

int MiniLuaVm::_LuaMutexUnlock(lua_State* L)
{
    auto* vm = _GetVm(L);
    const char* name = luaL_checkstring(L, 1);
    const bool ok = vm->m_active_task != nullptr && vm->m_active_task->UnlockMutex(name);
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

int MiniLuaVm::_LuaSelectRead(lua_State* L)
{
    auto* vm = _GetVm(L);
    const char* name1 = luaL_checkstring(L, 1);
    const char* name2 = luaL_checkstring(L, 2);
    const bool has_timeout = !lua_isnoneornil(L, 3);
    int timeout_ms = -1;
    if (has_timeout) {
        const lua_Integer raw = luaL_checkinteger(L, 3);
        if (raw < 0 || raw > std::numeric_limits<int>::max())
            return luaL_error(L, "select timeout out of range");
        timeout_ms = static_cast<int>(raw);
    }

    auto it1 = vm->m_chans.find(name1);
    auto it2 = vm->m_chans.find(name2);
    if (it1 == vm->m_chans.end() || it2 == vm->m_chans.end())
        return luaL_error(L, "unknown channel in select_read");

    /**
     * ExternalSelectBuilder 持有非平凡成员，须在 lua_yield (longjmp) 前结束其作用域。
     */
    {
        bbt::co::ExternalSelectBuilder sel;
        sel.CaseRead(it1->second).CaseRead(it2->second);
        if (has_timeout)
            sel.CaseTimeout(timeout_ms);

        vm->m_active_pending->op = PendingOp::SelectRead;
        vm->m_active_pending->action = bbt::co::ExternalAction::Wait(sel.BuildWaitRequest());
    }
    return lua_yield(L, 0);
}

bool MiniLuaVm::_InitLuaOnWorker()
{
    m_L = luaL_newstate();
    if (m_L == nullptr)
        return false;
    luaL_openlibs(m_L);

    static const luaL_Reg kCoFuncs[] = {
        {"yield", _LuaYield},
        {"sleep", _LuaSleep},
        {"chan_read", _LuaChanRead},
        {"chan_write", _LuaChanWrite},
        {"chan_close", _LuaChanClose},
        {"signal_wait", _LuaSignalWait},
        {"signal_notify", _LuaSignalNotify},
        {"mutex_lock", _LuaMutexLock},
        {"mutex_unlock", _LuaMutexUnlock},
        {"select_read", _LuaSelectRead},
        {nullptr, nullptr},
    };

    lua_newtable(m_L);
    lua_pushlightuserdata(m_L, this);
    luaL_setfuncs(m_L, kCoFuncs, 1);
    lua_setglobal(m_L, "co");
    return true;
}

} // namespace bbt::example
