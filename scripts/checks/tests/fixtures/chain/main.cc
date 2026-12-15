#include "api.hpp"
#include <bbt/coroutine/syntax/SyntaxMacro.hpp>

int Hop(int steps)      // site:hop-def
{
    return Left(steps); // site:hop-call
}

int Left(int steps)      // site:left-def
{
    return Right(steps); // site:left-call
}

void Submit(int steps)
{
    bbtco [steps]() {
        (void)Hop(steps); // site:entry-call
    };
}

int SyncCycle(int steps)
{
    return steps > 0 ? SyncCycle(steps - 1) : 0;
}
