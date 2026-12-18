/**
 * @file SyncWaitDiagnostics.hpp
 * @brief 同步原语在等待提交后持有的诊断记录。
 */
#pragma once

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
#include <chrono>
#include <bbt/coroutine/detail/Processer.hpp>
#include <bbt/coroutine/diagnostic/detail/DiagHooks.hpp>

namespace bbt::coroutine::diagnostics {

namespace detail {

inline std::uint64_t CurrentCoroutineId() noexcept
{
    const auto worker = coroutine::detail::Processer::TryGetLocalProcesser();
    const auto* co = worker ? worker->GetCurrentCoroutine() : nullptr;
    return co ? co->GetId() : 0;
}

enum class SyncWaitEnd { Scope, Wake };

/**
 * @brief Wake 凭证由等待栈持有，须在 CommitPark 前登记；Scope 凭证由调用方串行访问。
 */
class ScopedSyncWait {
public:
    explicit ScopedSyncWait(SyncWaitEnd finish = SyncWaitEnd::Scope) noexcept
        : m_finish(finish)
    {
    }

    ScopedSyncWait(const ScopedSyncWait&) = delete;
    ScopedSyncWait& operator=(const ScopedSyncWait&) = delete;

    ~ScopedSyncWait() noexcept { End(); }

    void Begin(
        WaitResourceKind kind,
        const void* resource,
        std::uint64_t resource_gen,
        HolderKind holder_kind,
        std::uint64_t holder_co,
        std::uint32_t reader_count,
        std::chrono::steady_clock::time_point deadline,
        bool has_timeout_or_cancel) noexcept
    {
        const auto deadline_ns =
            deadline == std::chrono::steady_clock::time_point::max()
                ? 0
                : static_cast<std::uint64_t>(
                      std::chrono::duration_cast<std::chrono::nanoseconds>(deadline.time_since_epoch()).count());
        BeginImpl(
            kind,
            resource,
            resource_gen,
            holder_kind,
            holder_co,
            reader_count,
            deadline_ns,
            has_timeout_or_cancel,
            false);
    }

    void BeginWithTimeoutMs(
        WaitResourceKind kind,
        const void* resource,
        std::uint64_t resource_gen,
        HolderKind holder_kind,
        std::uint64_t holder_co,
        std::uint32_t reader_count,
        int timeout_ms,
        bool has_timeout_or_cancel) noexcept
    {
        const auto timeout_ns = timeout_ms > 0 ? static_cast<std::uint64_t>(timeout_ms) * 1'000'000ULL : 0;
        BeginImpl(
            kind,
            resource,
            resource_gen,
            holder_kind,
            holder_co,
            reader_count,
            timeout_ns,
            has_timeout_or_cancel,
            true);
    }

    void End() noexcept
    {
        if (!m_token.valid())
            return;
        auto* expected = this;
        if (!m_coroutine
            || m_coroutine->m_diag_active_sync_wait.compare_exchange_strong(
                expected, nullptr, std::memory_order_acq_rel))
            RecordWaitEnd(m_token, false);
        m_token = {};
        m_coroutine = nullptr;
    }

private:
    friend class coroutine::detail::Coroutine;

    void BeginImpl(
        WaitResourceKind kind,
        const void* resource,
        std::uint64_t resource_gen,
        HolderKind holder_kind,
        std::uint64_t holder_co,
        std::uint32_t reader_count,
        std::uint64_t deadline_ns,
        bool has_timeout_or_cancel,
        bool deadline_is_relative) noexcept
    {
        const auto worker = coroutine::detail::Processer::TryGetLocalProcesser();
        auto* co = worker ? worker->GetCurrentCoroutine() : nullptr;
        if (!co || (m_finish == SyncWaitEnd::Wake && co->m_diag_active_sync_wait.load(std::memory_order_relaxed)))
            return;
        m_token = RecordWaitBegin(
            co->GetId(),
            static_cast<std::int32_t>(worker->GetId()),
            kind,
            reinterpret_cast<std::uintptr_t>(resource),
            resource_gen,
            holder_kind,
            holder_co,
            reader_count,
            deadline_ns,
            0,
            has_timeout_or_cancel,
            deadline_is_relative);
        if (m_token.valid() && m_finish == SyncWaitEnd::Wake) {
            m_coroutine = co;
            co->m_diag_active_sync_wait.store(this, std::memory_order_release);
        }
    }

    const SyncWaitEnd m_finish;
    WaitToken m_token;
    coroutine::detail::Coroutine* m_coroutine{nullptr};
};

/**
 * @brief 一个获取调用的争用样本；独立于每次入队，仅结算已接纳的起点。
 */
class ScopedLockWait {
public:
    ScopedLockWait() = default;
    ScopedLockWait(const ScopedLockWait&) = delete;
    ScopedLockWait& operator=(const ScopedLockWait&) = delete;

    void Start(
        std::uint64_t generation,
        WaitResourceKind kind,
        std::uint64_t resource_id,
        std::uint64_t resource_gen,
        std::uint64_t start_ns) noexcept
    {
        m_generation = generation;
        m_kind = kind;
        m_resource_id = resource_id;
        m_resource_gen = resource_gen;
        m_start_ns = start_ns;
    }

    ~ScopedLockWait()
    {
        if (m_start_ns == 0 || ActiveGeneration() != m_generation)
            return;
        const auto now_ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count());
        RecordLogicalLockWaitComplete(m_generation, m_kind, m_resource_id, m_resource_gen, now_ns - m_start_ns);
    }

private:
    std::uint64_t m_generation{0};
    WaitResourceKind m_kind{WaitResourceKind::Unknown};
    std::uint64_t m_resource_id{0};
    std::uint64_t m_resource_gen{0};
    std::uint64_t m_start_ns{0};
};

// clang-format off
}
}
// clang-format on

#endif
