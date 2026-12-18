#include <cstdio>
#include <memory>
#include <utility>

#include <bbt/coroutine/coroutine.hpp>

using namespace bbt::co;

bbt_co_async int Fetch(int value)
{
    bbt_co_await bbtco_sleep(1);
    return value;
}

bbt_co_async std::unique_ptr<int> BuildAnswer(bool ready)
{
    if (!ready)
        return {};
    const int base = bbt_co_await Fetch(40);
    const int extra = bbt_co_await Fetch(2);
    return std::make_unique<int>(base + extra);
}

int bbtco_main()
{
    auto answer = bbt_co_await BuildAnswer(true);
    if (!answer)
        return 1;

    auto published = sync::Chan<int, 1>::Create();
    auto operation =
        bbt_co_bind([published](std::unique_ptr<int> value) { (void)published->TryWrite(*value); }, std::move(answer));
    bbt_co_fire std::move(operation);

    int value = 0;
    if (bbt_co_await published->Read(value) != 0)
        return 1;
    std::printf("published: %d\n", value);
    return 0;
}

BBTCO_MAIN()
