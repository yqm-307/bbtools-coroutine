#include "api.hpp"

#define QA_AWAIT bbt_co_await

int Fetch()
{
    return 1;
}

int Inconsistent() // site:mismatch-def
{
    return bbt_co_await Fetch(1);
}

bbt_co_async int Stale() // site:stale-def
{
    return 9;
}

int WrongAwait()                 // site:wrong-def
{
    return bbt_co_await Fetch(); // site:wrong-call
}

bbt_co_async int Comment()
{
    return /* bbt_co_await */ Fetch(2); // site:comment-call
}

bbt_co_async int Nested()
{
    // clang-format off: keep the two call locations on distinct lines.
    return bbt_co_await Fetch(
        Fetch(3)); // site:inner-call
    // clang-format on
}

bbt_co_async int Wrapped()
{
#if 0
    return Fetch(4);
#endif
    return QA_AWAIT Fetch(5);
}
