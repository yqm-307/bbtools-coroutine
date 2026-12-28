#include <cstdio>

#include "MiniLuaHost.hpp"

using namespace bbt::co;
using namespace bbt::example;

int bbtco_main()
{
    auto vm = MiniLuaVm::Create();
    auto mtx = sync::CoMutex::Create();
    auto ch_a = IntChan::Create();
    auto ch_b = IntChan::Create();

    vm->BindMutex("shared_lock", mtx);
    vm->BindChan("ch_a", ch_a);
    vm->BindChan("ch_b", ch_b);
    if (!(bbt_co_await vm->Open())) {
        std::fprintf(stderr, "failed to open Lua VM\n");
        return 1;
    }

    /**
     * Lua 与 C++ 共享同一把 CoMutex：持锁期间跨 sleep/yield 保持互斥临界区。
     */
    const char* lua_mutex_script = R"lua(
        for round = 1, 2 do
            assert(co.mutex_lock("shared_lock"))
            print(string.format("[lua mutex] enter round %d", round))
            co.sleep(10)
            print(string.format("[lua mutex] leave round %d", round))
            assert(co.mutex_unlock("shared_lock"))
            co.yield()
        end
    )lua";

    /**
     * Lua 使用 CoSelect 同时监听两个 C++ 通道与超时分支。
     */
    const char* lua_select_script = R"lua(
        for step = 1, 3 do
            local kind, idx, val = co.select_read("ch_a", "ch_b", 25)
            if kind == "chan" then
                print(string.format("[lua select] step %d -> ch %d value=%d", step, idx, val))
            else
                print(string.format("[lua select] step %d -> %s", step, kind))
            end
        end
    )lua";

    auto lua_mutex = vm->Spawn("lua_mutex", lua_mutex_script);
    auto lua_select = vm->Spawn("lua_select", lua_select_script);
    if (!lua_mutex || !lua_select) {
        ch_a->Close();
        ch_b->Close();
        const bool lm_drained = !lua_mutex || (bbt_co_await lua_mutex->done->Wait()) == WaitStatus::Completed;
        const bool ls_drained = !lua_select || (bbt_co_await lua_select->done->Wait()) == WaitStatus::Completed;
        if (lm_drained && ls_drained)
            (void)(bbt_co_await vm->Close());
        return 1;
    }

    /**
     * C++ 原生协程争抢同一把 CoMutex。
     */
    auto cpp_mutex_done = sync::CoSignal::Create();
    bbtco_desc("cpp_mutex") [mtx, cpp_mutex_done]() {
        for (int round = 1; round <= 2; ++round) {
            bbt_co_await mtx->Lock();
            std::printf("[cpp mutex] enter round %d\n", round);
            bbt_co_await bbtco_sleep(10);
            std::printf("[cpp mutex] leave round %d\n", round);
            mtx->UnLock();
            bbtco_yield;
        }
        cpp_mutex_done->Notify();
    };

    /**
     * C++ 原生协程向 ch_b、ch_a 依次写值，第 3 轮刻意不写以触发 Lua select 超时。
     */
    bbtco_desc("cpp_feeder") [ch_a, ch_b]() {
        bbt_co_await bbtco_sleep(5);
        (void)(bbt_co_await ch_b->Write(200));
        bbt_co_await bbtco_sleep(5);
        (void)(bbt_co_await ch_a->Write(100));
    };

    const bool lm_done = (bbt_co_await lua_mutex->done->Wait()) == WaitStatus::Completed;
    const bool cm_done = (bbt_co_await cpp_mutex_done->Wait()) == WaitStatus::Completed;
    const bool ls_done = (bbt_co_await lua_select->done->Wait()) == WaitStatus::Completed;
    if (!lm_done || !cm_done || !ls_done)
        return 1;
    const bool closed = bbt_co_await vm->Close();
    if (!closed || !lua_mutex->ok.load() || !lua_select->ok.load())
        return 1;

    std::printf("lua sync example done\n");
    return 0;
}

BBTCO_MAIN()
