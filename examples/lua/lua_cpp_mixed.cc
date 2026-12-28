#include <cstdio>

#include "MiniLuaHost.hpp"

using namespace bbt::co;
using namespace bbt::example;

int bbtco_main()
{
    auto vm = MiniLuaVm::Create();
    auto jobs = IntChan::Create();
    auto results = IntChan::Create();
    auto lua_ready = sync::CoSignal::Create();

    vm->BindChan("jobs", jobs);
    vm->BindChan("results", results);
    vm->BindSignal("lua_ready", lua_ready);
    if (!(bbt_co_await vm->Open())) {
        std::fprintf(stderr, "failed to open Lua VM\n");
        return 1;
    }

    /**
     * Lua 外部协程：等启动信号后，从共享 Chan 读取 C++ 发来的任务，计算平方写回结果 Chan。
     */
    const char* lua_worker_script = R"lua(
        co.signal_wait("lua_ready")
        while true do
            local ok, x = co.chan_read("jobs")
            if not ok then
                break
            end
            local sq = x * x
            print(string.format("[lua worker] %d -> %d", x, sq))
            co.chan_write("results", sq)
        end
        co.chan_close("results")
    )lua";

    /**
     * Lua worker 失败时关闭 results，解除主协程的阻塞读取。
     */
    auto lua_task = vm->Spawn("lua_worker", lua_worker_script, [results]() { results->Close(); });
    if (!lua_task) {
        (void)(bbt_co_await vm->Close());
        return 1;
    }

    /**
     * 原生 C++ 协程：唤醒 Lua 协程并向共享 Chan 投递任务。
     */
    bbtco_desc("cpp_producer") [jobs, lua_ready]() {
        lua_ready->Notify();
        for (int x : {1, 2, 3, 4}) {
            std::printf("[cpp producer] send %d\n", x);
            (void)(bbt_co_await jobs->Write(x));
            bbt_co_await bbtco_sleep(5);
        }
        jobs->Close();
    };

    /**
     * 主 C++ 协程：读取 Lua 计算好的结果并汇总。
     */
    int value = 0;
    int total = 0;
    while ((bbt_co_await results->Read(value)) == 0)
        total += value;

    const bool l_done = (bbt_co_await lua_task->done->Wait()) == WaitStatus::Completed;
    if (!l_done)
        return 1;
    const bool closed = bbt_co_await vm->Close();
    if (!closed || !lua_task->ok.load())
        return 1;

    std::printf("lua + cpp mixed total: %d\n", total);
    return 0;
}

BBTCO_MAIN()
