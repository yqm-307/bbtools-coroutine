#pragma once
#include <bbt/coroutine/syntax/Async.hpp>

bbt_co_async int ChainSource(int steps); // site:source-decl
int Hop(int steps);                      // site:hop-decl
int Left(int steps);                     // site:left-decl
int Right(int steps);                    // site:right-decl
