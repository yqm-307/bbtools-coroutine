/**
 * @file Diagnostics.hpp
 * @brief 进程内按需诊断的控制、值快照与离线分析接口。
 */
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace bbt::coroutine::diagnostics {

/**
 * @brief 控制与查询结果；Busy 表示诊断容量或并发额度暂不可用。
 */
enum class SwitchStatus : std::uint8_t { Ok, NotCompiled, InvalidArgument, Busy };

/**
 * @brief 全局窗口选项；时长必须为正，最多 30 秒；采样率为 0 时不接纳新样本。
 */
struct EnableOptions {
    std::chrono::milliseconds duration{std::chrono::seconds{30}};
    std::uint32_t max_samples_per_sec_per_shard{4096};
};

/**
 * @brief 诊断开关状态；窗口失效后仍可读取最近一次窗口的元数据，不再能查询旧样本。
 */
struct ControlStatus {
    bool compiled{false};
    bool enabled{false};
    bool expired{false};
    std::uint64_t generation{0};
    std::uint64_t window_start_ns{0};
    std::uint64_t window_deadline_ns{0};
    std::uint64_t memory_budget_bytes{0};
    std::uint64_t memory_used_bytes{0};

    /* 进程累计丢弃数，启停不清零。 */
    std::uint64_t dropped_total{0};
};

/**
 * @brief 等待的直接原因；通道、通知及轮询等待不隐含锁所有权。
 */
enum class WaitResourceKind : std::uint8_t {
    Unknown,
    CoMutex,
    CoRWMutexRead,
    CoRWMutexWrite,
    CoCond,
    CoSignal,
    ChanSend,
    ChanRecv,
    CoSelect,
    CoWaiter,
    PollTimer,
    PollFd
};

/**
 * @brief None 表示已知无持有者；Unknown 表示没有可信的持有者证据。
 */
enum class HolderKind : std::uint8_t { None, UniqueCoroutine, SharedReaders, Unknown };

/**
 * @brief 查询预算；每个输出列表最多 100 项，采集与分析限时最多 100 毫秒。
 */
struct QueryOptions {
    std::size_t max_items{100};
    std::chrono::milliseconds timeout{std::chrono::milliseconds{100}};
};

/**
 * @brief 一次已采样的活动等待；标识只用于关联，时间为单调时钟纳秒，0 表示无期限。
 */
struct ActiveWaitRecord {
    std::uint64_t generation{0};
    std::uint64_t wait_gen{0};
    std::uint64_t coroutine_id{0};
    std::int32_t worker_id{-1};
    WaitResourceKind resource_kind{WaitResourceKind::Unknown};
    std::uint64_t resource_id{0};
    std::uint64_t resource_gen{0};
    HolderKind holder_kind{HolderKind::None};
    std::uint64_t holder_coroutine_id{0};
    std::uint32_t holder_reader_count{0};
    std::uint64_t start_ns{0};
    std::uint64_t deadline_ns{0};
    std::uint64_t fd_or_wait_epoch{0};
    bool has_timeout_or_cancel{false};
};

/**
 * @brief 活动等待值快照；Ok 且 generation == 0 表示当前无活动窗口。
 */
struct WaitSnapshot {
    SwitchStatus status{SwitchStatus::NotCompiled};
    std::uint64_t generation{0};
    std::uint64_t snapshot_ns{0};
    bool partial{false};
    bool timed_out{false};
    std::uint64_t dropped_total{0};
    std::vector<ActiveWaitRecord> active_waits;
};

/**
 * @brief 等待方与经资源代次复核确认的唯一持有方之间的观察关系。
 */
struct SuspectedWaitCycleEdge {
    std::uint64_t waiter_coroutine_id{0};
    WaitResourceKind resource_kind{WaitResourceKind::Unknown};
    std::uint64_t resource_id{0};
    std::uint64_t resource_gen{0};
    std::uint64_t holder_coroutine_id{0};
    bool has_timeout_or_cancel{false};
};

/**
 * @brief 跨时刻复核得到的疑似环，不证明永久死锁；可中断性及覆盖缺口单列。
 */
struct SuspectedWaitCycle {
    std::vector<SuspectedWaitCycleEdge> edges;
    bool cross_time_snapshot{true};
    bool any_has_timeout_or_cancel{false};
    bool incomplete_coverage{false};
};

/**
 * @brief 一代锁资源的竞争统计；读写锁按同一资源汇总，资源类型取首次记录的争用类型。
 */
struct LockHotspotRecord {
    WaitResourceKind resource_kind{WaitResourceKind::Unknown};
    std::uint64_t resource_id{0};
    std::uint64_t resource_gen{0};
    HolderKind current_holder_kind{HolderKind::None};
    std::uint64_t current_holder_coroutine_id{0};
    std::uint32_t current_reader_count{0};
    std::uint64_t contended_count{0};
    std::uint64_t completed_wait_count{0};
    std::uint64_t total_wait_ns{0};
    std::uint64_t max_wait_ns{0};
    std::uint32_t active_waiters{0};
};

/**
 * @brief 分列疑似环、已结束等待热点与活动等待；活动等待时长不计入热点总耗时。
 */
struct WaitAnalysisReport {
    SwitchStatus status{SwitchStatus::NotCompiled};
    std::uint64_t generation{0};
    std::uint64_t window_duration_ns{0};

    /* 本窗口在已读取分片中接纳的等待样本数，含已结束的样本。 */
    std::uint64_t sample_count{0};
    std::uint64_t dropped_total{0};
    bool partial{false};
    bool timed_out{false};
    std::vector<SuspectedWaitCycle> suspected_cycles;
    std::vector<LockHotspotRecord> top_by_contended_count;
    std::vector<LockHotspotRecord> top_by_total_wait_ns;
    std::vector<ActiveWaitRecord> active_waits;
};

/**
 * @brief 一个已完成的运行片段，延迟和耗时均为纳秒。
 */
struct RunSliceSample {
    std::uint64_t coroutine_id{0};
    std::int32_t worker_id{-1};
    std::uint64_t ready_delay_ns{0};
    std::uint64_t run_duration_ns{0};
    std::uint64_t wake_to_resume_ns{0};
    std::uint64_t end_ns{0};
};

/**
 * @brief 执行中的池任务与工作协程的值关联；不延长任务、池或协程的寿命。
 */
struct PoolTaskBinding {
    std::uint64_t pool_id{0};
    std::uint64_t task_id{0};
    std::uint64_t worker_coroutine_id{0};
    std::uint64_t queue_wait_ns{0};
    std::uint64_t started_ns{0};
};

/**
 * @brief 窗口内近期运行片段（由新到旧）和采样到的活动池任务。
 */
struct ScheduleWindowSnapshot {
    SwitchStatus status{SwitchStatus::NotCompiled};
    std::uint64_t generation{0};
    std::uint64_t window_duration_ns{0};
    std::uint64_t dropped_total{0};
    bool partial{false};
    bool timed_out{false};
    std::vector<RunSliceSample> recent_slices;
    std::vector<PoolTaskBinding> active_pool_tasks;
};

/**
 * @brief 开始新的采样窗口；已有活动窗口时返回 Busy，可先 Disable 再开启。
 *
 * @param options 窗口时长和分片采样限额
 * @return 启用结果；资源不足时返回 Busy，未编译诊断时返回 NotCompiled
 */
SwitchStatus Enable(const EnableOptions& options = {}) noexcept;

/**
 * @brief 立即使当前窗口失效；重复停用无副作用。
 *
 * @return 停用结果；与其他控制操作冲突时返回 Busy，未编译诊断时返回 NotCompiled
 */
SwitchStatus Disable() noexcept;

/**
 * @brief 查询开关、最近一次窗口和保留空间，不开启采集。
 *
 * @return 控制状态；未编译诊断时 compiled 为 false
 */
ControlStatus Status() noexcept;

/**
 * @brief 复制活动等待并复核锁持有者；不访问运行时对象。
 *
 * @param opts 输出与时间预算
 * @return 值快照；覆盖不足或超时通过相应字段报告，未编译诊断时 status 为 NotCompiled
 */
WaitSnapshot QueryWaitSnapshot(const QueryOptions& opts = {}) noexcept;

/**
 * @brief 在采集锁之外分析疑似等待环，分别按竞争次数与已结束等待总耗时排行。
 *
 * @param opts 输出与时间预算
 * @return 有界报告；不存在疑似环不等于已排除死锁，未编译诊断时 status 为 NotCompiled
 */
WaitAnalysisReport AnalyzeWaitCyclesAndHotspots(const QueryOptions& opts = {}) noexcept;

/**
 * @brief 复制近期运行片段与活动池任务，不参与调度。
 *
 * @param opts 输出与时间预算
 * @return 值快照；采集缺口通过 partial 和累计丢弃数报告，未编译诊断时 status 为 NotCompiled
 */
ScheduleWindowSnapshot QueryScheduleWindow(const QueryOptions& opts = {}) noexcept;

#ifndef BBT_COROUTINE_ENABLE_DIAGNOSTICS

inline SwitchStatus Enable(const EnableOptions&) noexcept
{
    return SwitchStatus::NotCompiled;
}

inline SwitchStatus Disable() noexcept
{
    return SwitchStatus::NotCompiled;
}

inline ControlStatus Status() noexcept
{
    return {};
}

inline WaitSnapshot QueryWaitSnapshot(const QueryOptions&) noexcept
{
    return {};
}

inline WaitAnalysisReport AnalyzeWaitCyclesAndHotspots(const QueryOptions&) noexcept
{
    return {};
}

inline ScheduleWindowSnapshot QueryScheduleWindow(const QueryOptions&) noexcept
{
    return {};
}

#endif

// clang-format off
}
// clang-format on
