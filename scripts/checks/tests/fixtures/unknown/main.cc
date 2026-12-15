#include <bbt/coroutine/syntax/Async.hpp>

bbt_co_async int Fetch(); // site:fetch-decl

bbt_co_async int Indirect(int (*target)())
{
    return bbt_co_await target(); // site:unknown-call
}

bbt_co_async int Known()
{
    return Fetch(); // site:known-call
}
