#include <bbt/coroutine/coroutine.hpp>
#include <bbt/coroutine/detail/GlobalConfig.hpp>
#include <bbt/coroutine/detail/Scheduler.hpp>
#include <bbt/coroutine/sync/CoSignal.hpp>

#include <sys/resource.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Options {
    int workers{1};
    int waiters{64};
    int warmup{2};
    int rounds{10};
};

struct RoundResult {
    uint64_t wake_ns{0};
    int completed{0};
};

int ParsePositive(const char* value, const char* name)
{
    const int parsed = std::atoi(value);
    if (parsed <= 0) {
        std::fprintf(stderr, "%s must be positive\n", name);
        std::exit(EXIT_FAILURE);
    }
    return parsed;
}

Options ParseOptions(int argc, char** argv)
{
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (i + 1 >= argc) {
            std::fprintf(stderr, "missing value for %s\n", arg.c_str());
            std::exit(EXIT_FAILURE);
        }
        if (arg == "--workers") {
            options.workers = ParsePositive(argv[++i], "workers");
        } else if (arg == "--waiters") {
            options.waiters = ParsePositive(argv[++i], "waiters");
        } else if (arg == "--warmup") {
            options.warmup = ParsePositive(argv[++i], "warmup");
        } else if (arg == "--rounds") {
            options.rounds = ParsePositive(argv[++i], "rounds");
        } else {
            std::fprintf(stderr, "unknown argument %s\n", arg.c_str());
            std::exit(EXIT_FAILURE);
        }
    }
    if (options.workers > 2) {
        std::fprintf(stderr, "workers must be 1 or 2\n");
        std::exit(EXIT_FAILURE);
    }
    return options;
}

void WaitFor(const std::atomic<int>& value, int expected)
{
    while (value.load(std::memory_order_acquire) < expected)
        std::this_thread::yield();
}

RoundResult RunRound(int waiters)
{
    using bbt::coroutine::sync::CoSignal;
    using bbt::coroutine::WaitStatus;

    auto signal = std::make_shared<CoSignal>();
    std::atomic<int> entered{0};
    std::atomic<int> completed{0};
    std::atomic<int> errors{0};

    for (int i = 0; i < waiters; ++i) {
        bbtco [signal, &entered, &completed, &errors]() {
            entered.fetch_add(1, std::memory_order_release);
            const auto status = signal->Wait();
            if (status == WaitStatus::Completed)
                completed.fetch_add(1, std::memory_order_release);
            else
                errors.fetch_add(1, std::memory_order_release);
        };
    }

    WaitFor(entered, waiters);
    const auto begin = std::chrono::steady_clock::now();
    signal->Notify();
    WaitFor(completed, waiters);
    const auto end = std::chrono::steady_clock::now();

    if (errors.load(std::memory_order_acquire) != 0) {
        std::fprintf(stderr, "wait status error count=%d\n", errors.load());
        std::exit(EXIT_FAILURE);
    }

    return {
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count()),
        completed.load(std::memory_order_acquire),
    };
}

struct UsageSnapshot {
    long user_us{0};
    long system_us{0};
};

UsageSnapshot GetUsage()
{
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0) {
        std::perror("getrusage");
        std::exit(EXIT_FAILURE);
    }
    return {
        usage.ru_utime.tv_sec * 1000000L + usage.ru_utime.tv_usec,
        usage.ru_stime.tv_sec * 1000000L + usage.ru_stime.tv_usec,
    };
}

} // namespace

int main(int argc, char** argv)
{
    const Options options = ParseOptions(argc, argv);
    g_bbt_coroutine_config->m_cfg_static_thread_num = options.workers;
    bbt::coroutine::detail::Scheduler::GetInstance()->Start();

    for (int i = 0; i < options.warmup; ++i)
        RunRound(options.waiters);

    const UsageSnapshot usage_begin = GetUsage();
    std::vector<RoundResult> rounds;
    rounds.reserve(options.rounds);
    for (int i = 0; i < options.rounds; ++i)
        rounds.push_back(RunRound(options.waiters));
    const UsageSnapshot usage_end = GetUsage();

    uint64_t total_wake_ns = 0;
    int completed = 0;
    for (const auto& round : rounds) {
        total_wake_ns += round.wake_ns;
        completed += round.completed;
    }

    const double total_seconds = static_cast<double>(total_wake_ns) / 1e9;
    const double cpu_us = static_cast<double>((usage_end.user_us - usage_begin.user_us)
                                              + (usage_end.system_us - usage_begin.system_us));
    const double operations_per_second = total_seconds == 0.0 ? 0.0 : completed / total_seconds;
    const double cpu_us_per_operation = completed == 0 ? 0.0 : cpu_us / completed;

    std::printf(
        "{\"schema\":\"pure-wait-v1\",\"workers\":%d,\"waiters\":%d,\"warmup\":%d,"
        "\"rounds\":%d,\"completed\":%d,\"errors\":0,\"wake_ns\":[",
        options.workers,
        options.waiters,
        options.warmup,
        options.rounds,
        completed);
    for (size_t i = 0; i < rounds.size(); ++i) {
        if (i != 0)
            std::printf(",");
        std::printf("%llu", static_cast<unsigned long long>(rounds[i].wake_ns));
    }
    std::printf(
        "],\"ops_per_second\":%.3f,\"cpu_us_per_operation\":%.3f,"
        "\"user_cpu_us\":%ld,\"system_cpu_us\":%ld}\n",
        operations_per_second,
        cpu_us_per_operation,
        usage_end.user_us - usage_begin.user_us,
        usage_end.system_us - usage_begin.system_us);
    return completed == options.waiters * options.rounds ? EXIT_SUCCESS : EXIT_FAILURE;
}
