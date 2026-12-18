#include <cstdio>

#include <bbt/coroutine/coroutine.hpp>
#include <bbt/coroutine/sync/CoSelect.hpp>

using namespace bbt::co;

int bbtco_main()
{
    auto left = sync::Chan<int, 1>::Create();
    auto right = sync::Chan<int, 1>::Create();
    auto written = sync::Chan<int, 1>::Create();
    bbtco [right, written]() {
        (void)written->TryWrite(right->Write(42));
    };

    // 两个通道都由主协程保活，示例不允许在选择期间关闭通道。
    int value = 0;
    const int index = sync::CoSelect().CaseRead(left, value).CaseRead(right, value).CaseTimeout(1000).Run();
    int status = -1;
    if (written->Read(status) != 0 || status != 0)
        return 1;
    if (index < 0) {
        std::fputs("no case selected\n", stderr);
        return 1;
    }
    std::printf("case %d: %d\n", index, value);
    return 0;
}

BBTCO_MAIN()
