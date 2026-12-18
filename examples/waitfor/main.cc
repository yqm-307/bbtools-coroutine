#include <cstdio>

#include <bbt/coroutine/coroutine.hpp>

using namespace bbt::co;

int bbtco_main()
{
    bbtco_wait_for(-1, bbtco_emev_timeout, 10);
    std::puts("main coroutine resumed");

    auto done = sync::Chan<int, 1>::Create();
    const auto status = bbtco_ev_t(10) [done](int, short) {
        (void)done->TryWrite(1);
    };
    if (status != 0)
        return 1;

    int value = 0;
    if (bbt_co_await done->Read(value) != 0)
        return 1;
    std::puts("timer callback ran");
    return 0;
}

BBTCO_MAIN()
