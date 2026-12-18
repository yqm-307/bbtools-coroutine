#include <bbt/coroutine/coroutine.hpp>
#include <bbt/coroutine/sync/CoLockGuard.hpp>

#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

bbt_co_async void Suspend(int); // site:suspend-decl
void Suspend(double);
void ReadInt(int);
void ReadText(std::string_view);
thread_local int tls = 0;

bbt_co_async void HoldOnSleep(std::mutex& mutex)
{
    std::lock_guard<std::mutex> lock(mutex); // site:sleep-lock
    (void)bbtco_sleep(1);                    // site:held-sleep
}

bbt_co_async void HoldOnYield(std::mutex& mutex)
{
    std::unique_lock<std::mutex> lock(mutex); // site:yield-lock
    bbtco_yield;                              // site:held-yield
}

bbt_co_async void HoldOnUnmarkedCall(std::mutex& mutex)
{
    std::lock_guard<std::mutex> lock(mutex); // site:unmarked-lock
    Suspend(0.5);                            // site:held-sync-overload
    Suspend(1);                              // site:held-unmarked
}

bbt_co_async void NotHolding(std::mutex& mutex)
{
    std::unique_lock<std::mutex> unlocked(mutex);
    unlocked.unlock();
    (void)bbtco_sleep(1);
    {
        std::lock_guard<std::mutex> scoped(mutex);
    }
    bbtco_yield;
    std::unique_lock<std::mutex> deferred(mutex, std::defer_lock);
    bbt_co_await Suspend(2);
}

bbt_co_async void HoldingCoroutineLock()
{
    auto mutex = bbt::co::sync::CoMutex::Create();
    bbt::co::sync::CoLockGuard<bbt::co::sync::CoMutex> lock(mutex);
    (void)bbtco_sleep(1);
}

bbt_co_async void UseOldAddress()
{
    int* saved = &tls; // site:tls-address
    Suspend(3);        // site:tls-unmarked
    ReadInt(*saved);   // site:tls-address-use
}

bbt_co_async void UseOldReference()
{
    int& saved = tls;        // site:tls-reference
    bbt_co_await Suspend(4); // site:tls-awaited
    ReadInt(saved);          // site:tls-reference-use
}

bbt_co_async void NoOldTlsUse()
{
    int* saved = &tls;
    ReadInt(*saved);
    const int copy = tls;
    bbt_co_await Suspend(5);
    saved = &tls;
    ReadInt(*saved);
    ReadInt(copy);
}

void SubmitReferenceCapture()
{
    int local = 1;       // site:capture-owner
    bbtco [&local]() { // site:capture-submit
        ReadInt(local);
    };
}

void SubmitImplicitReferenceCapture()
{
    int local = 2; // site:implicit-owner
    bbtco_ref      // site:implicit-submit
    {
        ReadInt(local);
    };
}

void SubmitViewCapture()
{
    std::string owner = "local";   // site:view-owner
    std::string_view view = owner; // site:view-borrow
    bbtco [view]() {             // site:view-submit
        ReadText(view);
    };
}

void FireDirectRef()
{
    int local = 3;                                     // site:ref-owner
    bbt_co_fire bbt_co_bind(ReadInt, std::ref(local)); // site:ref-submit
}

void FireSavedCref()
{
    const int local = 4;                              // site:cref-owner
    auto op = bbt_co_bind(ReadInt, std::cref(local)); // site:cref-bind
    bbt_co_fire std::move(op);                        // site:cref-submit
}

bbt_co_async void NonEscapingAndOwned()
{
    int local = 5;
    bbtco [local]() {
        ReadInt(local);
    };
    bbtco_ref
    {
        ReadInt(6);
    }; // No actual reference capture.
    bbt_co_fire bbt_co_bind(ReadInt, local); // Binding copies the int.
    auto op = bbt_co_bind(ReadInt, std::ref(local));
    bbt_co_await std::move(op).Run();        // Synchronous consumption, not submission.
}

bbt_co_async void RunThenFire()
{
    auto op = bbt_co_bind(ReadInt, 7); // site:run-first-decl
    bbt_co_await std::move(op).Run();  // site:run-first
    bbt_co_fire std::move(op);         // site:fire-second
}

bbt_co_async void FireThenRun()
{
    auto op = bbt_co_bind(ReadInt, 8); // site:fire-first-decl
    bbt_co_fire std::move(op);         // site:fire-first
    bbt_co_await std::move(op).Run();  // site:run-second
}

bbt_co_async void FreshOperationAndOrdinaryCalls()
{
    auto op = bbt_co_bind(ReadInt, 9);
    (void)std::move(op); // Cast only: the operation is still live.
    bbt_co_await std::move(op).Run();
    op = bbt_co_bind(ReadInt, 10);
    bbt_co_fire std::move(op);
    bbt_co_await Suspend(6);
    bbt_co_await Suspend(6); // Ordinary ordered calls are not operations.
}

bbt_co_async void CreateSyncAndPoolPrimitives()
{
    auto chan_buf = bbt::co::sync::Chan<int, 1>::Create();
    auto chan_zb = bbt::co::sync::Chan<int, 0>::Create();
    auto mtx = bbt::co::sync::CoMutex::Create();
    auto rwmtx = bbt::co::sync::CoRWMutex::Create();
    auto cond = bbt::co::sync::CoCond::Create();
    auto sig = bbt::co::sync::CoSignal::Create();
    auto waiter = bbt::co::sync::CoWaiter::Create();
    auto pool_compat = bbt::co::pool::CoPool::Create(1);
    const bbt::co::pool::CoPoolOptions options{{{{4096, true}, 1, 2}}};
    auto pool_routed = bbt::co::pool::CoPool::Create(options);
    (void)chan_buf;
    (void)chan_zb;
    (void)mtx;
    (void)rwmtx;
    (void)cond;
    (void)sig;
    (void)waiter;
    (void)pool_compat;
    (void)pool_routed;
    (void)bbtco_sleep(1);
}

// Local bodies establish that these calls do not suspend.
void Suspend(double) {}

void ReadInt(int) {}

void ReadText(std::string_view) {}
