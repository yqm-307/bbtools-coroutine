#include "state.hpp"
#include <bbt/coroutine/syntax/Async.hpp>

bbt_co_async void Suspend();

bbt_co_async int ReadAfterSuspending()
{
    int* saved_tls = &tls;  // site:tls-borrow
    int* saved_shared = &shared;
    bbt_co_await Suspend(); // site:suspend
    int value = *saved_tls; // site:tls-use
    return value + *saved_shared;
}
