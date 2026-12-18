#include <cstdio>

#include <bbt/coroutine/coroutine.hpp>

using namespace bbt::co;

int bbtco_main()
{
    auto done = sync::Chan<int, 1>::Create();
    bbtco_desc("worker") [done]() {
        class DoneCloseGuard {
        public:
            explicit DoneCloseGuard(const sync::Chan<int, 1>::SPtr& ch)
                : m_ch(ch)
            {
            }
            ~DoneCloseGuard() { m_ch->Close(); }
            DoneCloseGuard(const DoneCloseGuard&) = delete;
            DoneCloseGuard& operator=(const DoneCloseGuard&) = delete;

        private:
            sync::Chan<int, 1>::SPtr m_ch;
        } close_guard(done);

        bbtco_yield;
        bbt_co_await bbtco_sleep(10);
        (void)done->TryWrite(42);
    };

    int value = 0;
    if (bbt_co_await done->Read(value) != 0)
        return 1;
    std::printf("worker result: %d\n", value);
    return 0;
}

BBTCO_MAIN()
