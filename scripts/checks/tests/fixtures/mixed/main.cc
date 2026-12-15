#include <bbt/coroutine/syntax/Async.hpp>
#include <vector>

bbt_co_async int Fetch(); // site:fetch-decl

int OldReference()
{
    std::vector<int> values{1};
    int& old = values[0]; // site:borrow
    values.push_back(2);  // site:change
    return old;           // site:use
}

bbt_co_async int Read()
{
    return Fetch(); // site:read-call
}
