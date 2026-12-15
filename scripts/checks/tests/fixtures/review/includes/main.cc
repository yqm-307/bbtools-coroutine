#include "z.hpp"

bbt_co_async int Read()
{
    return bbt_co_await Fetch(); // site:fetch-call
}
