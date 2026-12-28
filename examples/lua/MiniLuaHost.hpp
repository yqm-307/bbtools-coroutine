#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>

extern "C" {
struct lua_State;
}

#include <bbt/coroutine/ExternalContext.hpp>
#include <bbt/coroutine/ExternalSync.hpp>
#include <bbt/coroutine/coroutine.hpp>

namespace bbt::example {

using IntChan = bbt::co::sync::Chan<int, 4>;

/**
 * @brief 单个 Lua 外部协程的轻量终态句柄。
 */
struct MiniLuaTaskStatus {
    bbt::co::sync::CoSignal::SPtr done{bbt::co::sync::CoSignal::Create()};
    std::atomic<bool> ok{false};
};

/**
 * @brief 教学级极简 Lua 5.4 外部协程宿主。
 *
 * 调用顺序：Create() -> BindChan/BindSignal/BindMutex() -> Open() -> Spawn() -> Wait(done) -> Close()。
 * Open() 固定单个 Worker 并在该 Worker 上创建 lua_State；所有 Spawn() 任务须在 Close() 前完成。
 */
class MiniLuaVm : public std::enable_shared_from_this<MiniLuaVm> {
public:
    static std::shared_ptr<MiniLuaVm> Create();

    void BindChan(std::string name, IntChan::SPtr ch);
    void BindSignal(std::string name, bbt::co::sync::CoSignal::SPtr sig);
    void BindMutex(std::string name, bbt::co::sync::CoMutex::SPtr mtx);

    bbt_co_async bool Open();
    std::shared_ptr<MiniLuaTaskStatus> Spawn(std::string name, std::string script, std::function<void()> on_fail = {});
    bbt_co_async bool Close();

private:
    class LuaCoroutineTask;
    struct PendingYield;

    MiniLuaVm() = default;

    static MiniLuaVm* _GetVm(lua_State* L);
    static int _LuaYield(lua_State* L);
    static int _LuaSleep(lua_State* L);
    static int _LuaChanRead(lua_State* L);
    static int _LuaChanWrite(lua_State* L);
    static int _LuaChanClose(lua_State* L);
    static int _LuaSignalWait(lua_State* L);
    static int _LuaSignalNotify(lua_State* L);
    static int _LuaMutexLock(lua_State* L);
    static int _LuaMutexUnlock(lua_State* L);
    static int _LuaSelectRead(lua_State* L);

    bool _InitLuaOnWorker();

    bbt::co::ExternalWorkerPinToken m_pin{};
    bbt::co::ExternalCancelToken m_owner_cancel{};
    bbt::co::sync::CoSignal::SPtr m_close_signal;
    bbt::co::sync::CoSignal::SPtr m_closed_signal;
    lua_State* m_L{nullptr};
    LuaCoroutineTask* m_active_task{nullptr};
    PendingYield* m_active_pending{nullptr};
    std::unordered_map<std::string, IntChan::SPtr> m_chans;
    std::unordered_map<std::string, bbt::co::sync::CoSignal::SPtr> m_signals;
    std::unordered_map<std::string, bbt::co::sync::CoMutex::SPtr> m_mutexes;
};

} // namespace bbt::example
