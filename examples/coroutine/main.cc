#include <cstdio>

#include <bbt/coroutine/coroutine.hpp>

using namespace bbt::co;

int bbtco_main()
{
    auto done = sync::Chan<int, 1>::Create();
    bbtco_desc("worker") [done]() {
        bbtco_defer
        {
            (void)done->TryWrite(42);
        };
        bbtco_yield;
        bbt_co_await bbtco_sleep(10);
    };

    int value = 0;
    if (bbt_co_await done->Read(value) != 0)
        return 1;
    std::printf("worker result: %d\n", value);
    return 0;
}

BBTCO_MAIN()
