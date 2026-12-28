#include <cstdio>

#include "MiniLuaHost.hpp"

using namespace bbt::co;
using namespace bbt::example;

int bbtco_main()
{
    auto vm = MiniLuaVm::Create();
    auto jobs = IntChan::Create();

    vm->BindChan("jobs", jobs);
    if (!(bbt_co_await vm->Open())) {
        std::fprintf(stderr, "failed to open Lua VM\n");
        return 1;
    }

    const char* producer_script = R"lua(
        for i = 1, 3 do
            local v = i * 10
            print(string.format("[lua producer] send %d", v))
            co.chan_write("jobs", v)
            co.sleep(10)
            co.yield()
        end
        co.chan_close("jobs")
        print("[lua producer] done")
    )lua";

    const char* consumer_script = R"lua(
        local total = 0
        while true do
            local ok, v = co.chan_read("jobs")
            if not ok then
                break
            end
            total = total + v
            print(string.format("[lua consumer] recv %d (total=%d)", v, total))
        end
        print(string.format("pure lua total: %d", total))
    )lua";

    /**
     * 生产者异常退出时关闭 jobs，避免消费者永久等待。
     */
    auto producer = vm->Spawn("lua_producer", producer_script, [jobs]() { jobs->Close(); });
    auto consumer = vm->Spawn("lua_consumer", consumer_script);
    if (!producer || !consumer) {
        jobs->Close();
        const bool p_drained = !producer || (bbt_co_await producer->done->Wait()) == WaitStatus::Completed;
        const bool c_drained = !consumer || (bbt_co_await consumer->done->Wait()) == WaitStatus::Completed;
        if (p_drained && c_drained)
            (void)(bbt_co_await vm->Close());
        return 1;
    }

    const bool p_done = (bbt_co_await producer->done->Wait()) == WaitStatus::Completed;
    const bool c_done = (bbt_co_await consumer->done->Wait()) == WaitStatus::Completed;
    if (!p_done || !c_done)
        return 1;
    const bool closed = bbt_co_await vm->Close();
    return (closed && producer->ok.load() && consumer->ok.load()) ? 0 : 1;
}

BBTCO_MAIN()
