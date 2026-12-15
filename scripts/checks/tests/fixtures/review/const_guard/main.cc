#include <bbt/coroutine/syntax/Async.hpp>
#include <mutex>

bbt_co_async void Suspend();

bbt_co_async void Hold(std::mutex& mutex)
{
    const std::lock_guard<std::mutex> lock(mutex); // site:guard
    bbt_co_await Suspend();                        // site:suspend
}
