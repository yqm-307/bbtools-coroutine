#include <bbt/coroutine/coroutine.hpp>

bbt_co_async int Fetch(int value); // site:fetch-decl

struct SyncInterface {
    virtual int Read() = 0; // site:sync-interface
};

struct InvalidOverride : SyncInterface {
    bbt_co_async int Read() override // site:override-def
    {
        return bbt_co_await Fetch(1);
    }
};

struct AsyncInterface {
    bbt_co_async virtual int Read() = 0; // site:async-interface
};

bbt_co_async int ViaInterface(AsyncInterface& iface)
{
    return iface.Read(); // site:virtual-call
}

void OrdinaryCallback()
{
    auto callback = [] { // site:callback-def
        return Fetch(2); // site:callback-call
    };
    (void)callback;
}

void SubmitWithCapture() // site:capture-def
{
    bbtco [value = Fetch(3)]() // site:capture-call
    {
        (void)value;
    };
}

auto BindOnly(int value)
{
    return bbt_co_bind(Fetch, value);
}

auto BindWithArgument() // site:bind-def
{
    // clang-format off: distinguish the delayed target from its eager argument.
    return bbt_co_bind(Fetch,
                       Fetch(4)); // site:bind-call
    // clang-format on
}

bbt_co_async int RealSleep()
{
    return bbtco_sleep(1); // site:sleep-call
}
