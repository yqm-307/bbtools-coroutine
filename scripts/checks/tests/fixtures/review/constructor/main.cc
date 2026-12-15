#include <bbt/coroutine/syntax/Async.hpp>

bbt_co_async int Fetch(); // site:fetch-decl

struct X {
    X()              // site:ctor-def
        : n(Fetch()) // site:fetch-call
    {
    }

    int n;
};
