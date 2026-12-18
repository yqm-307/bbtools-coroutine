#include <cstdio>

#include <bbt/coroutine/coroutine.hpp>

using namespace bbt::co;

static int SubmitSquare(pool::CoPool& workers, const sync::Chan<int, 3>::SPtr& results, int i)
{
    return workers.Submit([i, results]() { (void)results->TryWrite(i * i); });
}

bbt_co_async bool RunJobs()
{
    auto workers = pool::CoPool::Create(2);
    auto results = sync::Chan<int, 3>::Create();
    for (int i : {1, 2, 3}) {
        if (SubmitSquare(*workers, results, i) != 0)
            return false;
    }
    int total = 0;
    for (int i = 0; i < 3; ++i) {
        int value = 0;
        if (bbt_co_await results->Read(value) != 0)
            return false;
        total += value;
    }
    workers->Release();
    std::printf("sum of squares: %d\n", total);
    return true;
}

bbt_co_async bool RunOnLargeStack()
{
    constexpr StackRequest large{128 * 1024, true};
    const pool::CoPoolOptions classes{{{large, 1, 2}}};
    auto workers = pool::CoPool::Create(classes);
    auto done = sync::Chan<std::size_t, 1>::Create();
    const auto status = workers->Submit(large, [done]() { (void)done->TryWrite(GetLocalCoroutineStackSize()); });
    if (status != pool::CoPoolSubmitStatus::Accepted)
        return false;
    std::size_t bytes = 0;
    if (bbt_co_await done->Read(bytes) != 0)
        return false;
    workers->Release();
    std::printf("routed stack: %zu bytes\n", bytes);
    return true;
}

RuntimeOptions Options()
{
    RuntimeOptions options;
    options.default_stack = StackRequest{64 * 1024, true};
    options.stacks = StackConfig{StackPolicy::Strict, {{{64 * 1024, true}, 8}, {{128 * 1024, true}, 2}}, 0, 0};
    return options;
}

int bbtco_main()
{
    return bbt_co_await RunJobs() && bbt_co_await RunOnLargeStack() ? 0 : 1;
}

BBTCO_MAIN_WITH_OPTIONS(Options())
