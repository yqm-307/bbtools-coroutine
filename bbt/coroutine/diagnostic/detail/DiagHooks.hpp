/**
 * @file DiagHooks.hpp
 * @brief 运行时诊断采样的内部入口；不参与业务状态的裁决。
 */
#pragma once

#include <bbt/coroutine/diagnostic/Diagnostics.hpp>

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
#include <atomic>
#endif

namespace bbt::coroutine::diagnostics {

namespace detail {

/**
 * @brief 标识本窗口内已提交的等待或池任务；只能交还给对应的结束入口。
 */
struct WaitToken {
    std::uint64_t generation{0};
    std::uint64_t wait_gen{0};
    std::uint16_t shard{0};
    std::uint16_t slot{0};

    bool valid() const noexcept { return wait_gen != 0; }
};

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
extern std::atomic<std::uint64_t> g_diag_active_generation;

inline std::uint64_t ActiveGeneration() noexcept
{
    return g_diag_active_generation.load(std::memory_order_acquire);
}

std::uint64_t NextResourceGen() noexcept;
WaitToken RecordWaitBegin(
    std::uint64_t co_id,
    std::int32_t worker_id,
    WaitResourceKind kind,
    std::uint64_t resource_id,
    std::uint64_t resource_gen,
    HolderKind holder_kind,
    std::uint64_t holder_co_id,
    std::uint32_t reader_count,
    std::uint64_t deadline_ns,
    std::uint64_t fd_or_wait_epoch,
    bool has_timeout_or_cancel,
    bool deadline_is_relative = false) noexcept;
void RecordWaitEnd(const WaitToken& token, bool count_for_hotspot) noexcept;

/**
 * 按资源原有的同步顺序发布。只有已记录争用的资源保留 holder；首次争用后
 * 调用方须补发当时确认的 holder，不能用等待入队时的副本替代后续换主通知。
 */
void RecordLockHolder(
    WaitResourceKind kind,
    std::uint64_t resource_id,
    std::uint64_t resource_gen,
    HolderKind holder_kind,
    std::uint64_t holder_co_id,
    std::uint32_t reader_count) noexcept;
std::uint64_t RecordLockContended(
    std::uint64_t expected_gen, WaitResourceKind kind, std::uint64_t resource_id, std::uint64_t resource_gen) noexcept;
void RecordLogicalLockWaitComplete(
    std::uint64_t expected_gen,
    WaitResourceKind kind,
    std::uint64_t resource_id,
    std::uint64_t resource_gen,
    std::uint64_t elapsed_ns) noexcept;
void RecordResourceDestroyed(std::uint64_t resource_id, std::uint64_t resource_gen) noexcept;

/**
 * 为一个运行片段预留采样额度；提交不再次扣减额度。
 */
bool TryAdmitSample(std::uint64_t co_id, std::uint64_t expected_gen) noexcept;

void RecordRunSlice(
    std::uint64_t expected_gen,
    std::uint64_t co_id,
    std::int32_t worker_id,
    std::uint64_t ready_delay_ns,
    std::uint64_t run_duration_ns,
    std::uint64_t wake_to_resume_ns,
    std::uint64_t end_ns) noexcept;
WaitToken RecordPoolTaskBegin(
    std::uint64_t expected_gen,
    std::uint64_t pool_id,
    std::uint64_t task_id,
    std::uint64_t worker_co_id,
    std::uint64_t enqueue_ns) noexcept;
void RecordPoolTaskEnd(const WaitToken& token) noexcept;
#else
inline std::uint64_t ActiveGeneration() noexcept
{
    return 0;
}

inline std::uint64_t NextResourceGen() noexcept
{
    return 0;
}

inline WaitToken RecordWaitBegin(
    std::uint64_t,
    std::int32_t,
    WaitResourceKind,
    std::uint64_t,
    std::uint64_t,
    HolderKind,
    std::uint64_t,
    std::uint32_t,
    std::uint64_t,
    std::uint64_t,
    bool,
    bool = false) noexcept
{
    return {};
}

inline void RecordWaitEnd(const WaitToken&, bool) noexcept {}

inline void
RecordLockHolder(WaitResourceKind, std::uint64_t, std::uint64_t, HolderKind, std::uint64_t, std::uint32_t) noexcept
{
}

inline std::uint64_t RecordLockContended(std::uint64_t, WaitResourceKind, std::uint64_t, std::uint64_t) noexcept
{
    return 0;
}

inline void
RecordLogicalLockWaitComplete(std::uint64_t, WaitResourceKind, std::uint64_t, std::uint64_t, std::uint64_t) noexcept
{
}

inline void RecordResourceDestroyed(std::uint64_t, std::uint64_t) noexcept {}

inline bool TryAdmitSample(std::uint64_t, std::uint64_t) noexcept
{
    return false;
}

inline void RecordRunSlice(
    std::uint64_t, std::uint64_t, std::int32_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t) noexcept
{
}

inline WaitToken RecordPoolTaskBegin(std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t) noexcept
{
    return {};
}

inline void RecordPoolTaskEnd(const WaitToken&) noexcept {}
#endif

// clang-format off
}
}
// clang-format on
