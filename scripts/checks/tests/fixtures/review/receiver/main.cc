#include <bbt/coroutine/syntax/Async.hpp>

struct Reader {
    bbt_co_async int Read();
};

bbt_co_async Reader Get(); // site:get-decl

bbt_co_async int ReadFromReceiver()
{
    return bbt_co_await Get().Read(); // site:receiver-call
}
