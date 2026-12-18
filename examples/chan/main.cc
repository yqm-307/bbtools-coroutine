#include <cstdio>

#include <bbt/coroutine/coroutine.hpp>

using namespace bbt::co;

template <int Capacity> bool ReceiveJobs()
{
    auto jobs = sync::Chan<int, Capacity>::Create();
    bbtco [jobs]() {
        using ChanSPtr = typename sync::Chan<int, Capacity>::SPtr;
        class ChanCloseGuard {
        public:
            explicit ChanCloseGuard(const ChanSPtr& ch)
                : m_ch(ch)
            {
            }
            ~ChanCloseGuard() { m_ch->Close(); }
            ChanCloseGuard(const ChanCloseGuard&) = delete;
            ChanCloseGuard& operator=(const ChanCloseGuard&) = delete;

        private:
            ChanSPtr m_ch;
        } close_guard(jobs);

        for (int value : {10, 20, 30}) {
            if (jobs->Write(value) != 0)
                return;
        }
    };

    int value = 0;
    int status = 0;
    int total = 0;
    while ((status = jobs->Read(value)) == 0)
        total += value;
    if (status != -1)
        return false;

    std::printf("capacity %d: total %d\n", Capacity, total);
    return true;
}

int bbtco_main()
{
    return ReceiveJobs<2>() && ReceiveJobs<0>() ? 0 : 1;
}

BBTCO_MAIN()
