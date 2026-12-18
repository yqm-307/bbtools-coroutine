#include <bbt/coroutine/coroutine.hpp>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <bbt/coroutine/detail/GlobalConfig.hpp>
#include <bbt/coroutine/detail/Scheduler.hpp>
#include <bbt/coroutine/runtime/RuntimeMain.hpp>
#include <bbt/coroutine/syntax/RuntimeMacros.hpp>

using namespace bbt::co;

namespace {

std::atomic<int> g_setup_calls{0};
std::atomic<int> g_host_calls{0};
std::atomic<int> g_factory_calls{0};

#if BBT_ARGS_VARIANT == 1 || BBT_ARGS_VARIANT == 2 || BBT_ARGS_VARIANT == 3 || BBT_ARGS_VARIANT == 4
void setup_runtime()
{
    ++g_setup_calls;
    g_bbt_coroutine_config->m_cfg_static_thread_num = 1;
    g_bbt_coroutine_config->m_cfg_stack_size = 128 * 1024;
}
#endif

#if BBT_ARGS_VARIANT == 3 || BBT_ARGS_VARIANT == 4
RuntimeOptions MakeOptions()
{
    ++g_factory_calls;
    RuntimeOptions options;
    options.initial_workers = 1;
    return options;
}
#endif

#if BBT_ARGS_VARIANT == 2 || BBT_ARGS_VARIANT == 4
int bbtco_main_host_hook(HostHookContext& context)
{
    ++g_host_calls;
    auto mtx = std::make_shared<std::mutex>();
    auto cv = std::make_shared<std::condition_variable>();
    auto done = std::make_shared<bool>(false);
    context.OnMainTaskDone([mtx, cv, done] {
        std::puts("ARGS_HOST_DONE");
        {
            std::lock_guard<std::mutex> lk(*mtx);
            *done = true;
        }
        cv->notify_all();
    });
    std::unique_lock<std::mutex> lk(*mtx);
    cv->wait(lk, [done] { return *done; });
    return 0;
}
#endif

#if BBT_ARGS_VARIANT == 4
std::atomic<int> g_hook_calls{0};
std::atomic<int> g_main_calls{0};

int NativeHook()
{
    ++g_hook_calls;
    return 0;
}
#endif

int bbtco_main(int argc, char* argv[])
{
#if BBT_ARGS_VARIANT == 4
    ++g_main_calls;
#endif
    if (!IsInCoroutineContext() || !g_scheduler->IsInitialized()) {
        std::puts("ARGS_FAIL context");
        return 9;
    }
    if (argc == 2 && argv != nullptr && argv[1] != nullptr && std::strcmp(argv[1], "--throw") == 0) {
        throw std::runtime_error("args main boom");
    }
    std::printf("ARGS argc=%d", argc);
    for (int i = 1; i < argc; ++i) {
        std::printf(" arg%d=%s", i, argv[i] ? argv[i] : "<null>");
    }
    std::printf(" setup=%d host=%d factory=%d\n", g_setup_calls.load(), g_host_calls.load(), g_factory_calls.load());
    if (argc == 3 && std::strcmp(argv[1], "--mode") == 0 && std::strcmp(argv[2], "ok") == 0) {
        return 42;
    }
    return 5;
}

} // namespace

#if BBT_ARGS_VARIANT == 0
BBTCO_MAIN_WITH_ARGS()
#elif BBT_ARGS_VARIANT == 1
BBTCO_MAIN_WITH_SETUP_AND_ARGS()
#elif BBT_ARGS_VARIANT == 2
BBTCO_MAIN_WITH_SETUP_ARGS_AND_HOST_HOOK()
#elif BBT_ARGS_VARIANT == 3
BBTCO_MAIN_WITH_SETUP_ARGS_AND_OPTIONS(MakeOptions())
#else
int main(int argc, char* argv[])
{
    const char* mode = (argc >= 2 && argv[1] != nullptr) ? argv[1] : "";
    if (std::strcmp(mode, "neg") == 0 || std::strcmp(mode, "null") == 0) {
        const auto invalid = std::strcmp(mode, "neg") == 0
                                 ? RuntimeMain::RunWithSetupArgsAndOptions(
                                       -1, argv, &setup_runtime, &bbtco_main, &NativeHook, MakeOptions)
                                 : RuntimeMain::RunWithSetupArgsAndOptions(
                                       1, nullptr, &setup_runtime, &bbtco_main, &NativeHook, MakeOptions);
        const auto retry = RuntimeMain::RunWithArgs(0, nullptr, &bbtco_main);
        std::printf(
            "INVALID terminal=%d code=%d setup=%d factory=%d hook=%d main=%d init=%d retry_terminal=%d retry_code=%d\n",
            static_cast<int>(invalid.terminal),
            invalid.exit_code,
            g_setup_calls.load(),
            g_factory_calls.load(),
            g_hook_calls.load(),
            g_main_calls.load(),
            g_scheduler->IsInitialized() ? 1 : 0,
            static_cast<int>(retry.terminal),
            retry.exit_code);
        return invalid.exit_code;
    }
    if (std::strcmp(mode, "zero") == 0) {
        const auto zero = RuntimeMain::RunWithArgs(0, nullptr, &bbtco_main);
        std::printf("ZERO terminal=%d code=%d\n", static_cast<int>(zero.terminal), zero.exit_code);
        return zero.exit_code;
    }
    if (std::strcmp(mode, "throw_host") == 0) {
        char prog[] = "args";
        char flag[] = "--throw";
        char* fake_argv[] = {prog, flag, nullptr};
        const auto threw =
            RuntimeMain::RunWithSetupArgsAndHostHook(2, fake_argv, &setup_runtime, &bbtco_main, &bbtco_main_host_hook);
        std::printf(
            "THREW terminal=%d code=%d main=%d\n",
            static_cast<int>(threw.terminal),
            threw.exit_code,
            g_main_calls.load());
        return threw.exit_code;
    }
    return 99;
}
#endif
