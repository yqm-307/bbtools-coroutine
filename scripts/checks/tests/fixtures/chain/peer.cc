#include "api.hpp"

int Right(int steps) // site:right-def
{
    if (steps > 0)
        return Left(steps - 1); // site:cycle-call
    return ChainSource(steps);  // site:source-call
}
