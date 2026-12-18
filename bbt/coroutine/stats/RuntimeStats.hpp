/**
 * @file RuntimeStats.hpp
 * @brief 随运行时常驻采集的基础统计，不依赖 PROFILE。
 */
#pragma once

#include <cstdint>
#include <vector>

namespace bbt::coroutine {

/**
 * @brief 单个 worker 的计数；steal、global pull 和 admit 按任务而非批次计。
 */
struct WorkerStats {
    uint64_t processer_id{0};
    bool busy{false};
    uint64_t ready_queue_size{0};
    uint64_t scheduled_count{0};
    uint64_t completed_count{0};
    uint64_t suspended_count{0};
    uint64_t steal_in_count{0};
    uint64_t steal_out_count{0};
    uint64_t migrated_in_count{0};
    uint64_t global_pull_count{0};
    uint64_t stall_loops{0};
    uint64_t admitted_count{0};
};

/**
 * @brief 调度器快照；累计值含已退役 worker，明细仅列当前 active worker。
 */
struct SchedulerStats {
    uint64_t origin_time_ns{0};
    uint64_t sample_time_ns{0};
    uint64_t submitted_total{0};
    uint64_t admitted_total{0};
    uint64_t rejected_total{0};
    uint64_t live_coroutines{0};
    uint64_t blocked_coroutines{0};
    uint64_t running_coroutines{0};
    uint64_t ready_coroutines{0};
    uint64_t global_ready_queue_size{0};
    uint64_t active_workers{0};
    uint64_t retired_workers_total{0};
    uint64_t scheduled_total{0};
    uint64_t completed_total{0};
    uint64_t suspended_total{0};
    uint64_t steal_in_total{0};
    uint64_t steal_out_total{0};
    uint64_t migrated_in_total{0};
    uint64_t global_pull_total{0};
    uint64_t stall_loops{0};
    uint64_t worker_admitted_total{0};
    bool details_complete{true};
    std::vector<WorkerStats> workers;
};

/**
 * @brief 单个栈桶快照，按页对齐后的可用字节数及保护属性区分。
 */
struct StackBucketStats {
    uint64_t usable_bytes{0};
    bool protect{false};
    uint64_t live{0};
    uint64_t borrowed{0};
    uint64_t idle{0};
    uint64_t pending{0};
    uint64_t committed_usable_bytes{0};
    uint64_t pending_usable_bytes{0};
    uint64_t hit_total{0};
    uint64_t miss_total{0};
    uint64_t alloc_failed_total{0};
    uint64_t rejected_budget_total{0};
    uint64_t recycle_total{0};
    uint64_t return_total{0};
    uint64_t peak_borrowed{0};
    uint64_t peak_committed_usable_bytes{0};
};

/**
 * @brief 全池累计值与在册桶明细；空桶可移除，全池历史不受影响。
 *
 * hit/miss 只计实际缓存查询；alloc_failed 计新栈分配失败，不计等待超时或取消。
 * return 计所有合法归还；recycle 计已提交的栈从池中释放。字节数不含保护页。
 */
struct StackPoolStats {
    uint64_t origin_time_ns{0};
    uint64_t sample_time_ns{0};
    uint64_t live{0};
    uint64_t borrowed{0};
    uint64_t idle{0};
    uint64_t pending{0};
    uint64_t committed_usable_bytes{0};
    uint64_t pending_usable_bytes{0};
    uint64_t hit_total{0};
    uint64_t miss_total{0};
    uint64_t alloc_failed_total{0};
    uint64_t rejected_budget_total{0};
    uint64_t recycle_total{0};
    uint64_t return_total{0};
    uint64_t peak_borrowed{0};
    uint64_t peak_committed_usable_bytes{0};
    bool details_complete{true};
    std::vector<StackBucketStats> buckets;
};

/**
 * @brief 事件注册以及触发、撤销的累计值。
 */
struct PollEventStats {
    uint64_t registered_total{0};
    uint64_t register_failed_total{0};
    uint64_t triggered_total{0};
    uint64_t unregistered_total{0};
    uint64_t active_events{0};
    uint64_t fd_registered_total{0};
    uint64_t timer_registered_total{0};
    uint64_t custom_registered_total{0};
    uint64_t fd_ready_total{0};
    uint64_t fd_closed_total{0};
    uint64_t timed_out_total{0};
    uint64_t cancelled_total{0};
};

/**
 * @brief Waiter 等待结果与通知累计值。
 */
struct WaiterStats {
    uint64_t wait_total{0};
    uint64_t completed_total{0};
    uint64_t timed_out_total{0};
    uint64_t cancelled_total{0};
    uint64_t failed_total{0};
    uint64_t notify_total{0};
    uint64_t active_waiters{0};
    uint64_t combined_wait_total{0};
    uint64_t fd_ready_total{0};
    uint64_t fd_closed_total{0};
    uint64_t already_waiting_total{0};
    uint64_t invalid_context_total{0};
};

/**
 * @brief 等待子系统的进程级基础计数。
 */
struct WaitSubsystemStats {
    uint64_t origin_time_ns{0};
    uint64_t sample_time_ns{0};
    PollEventStats poll_event;
    WaiterStats waiter;
};

/**
 * @brief 互斥锁接纳与竞争计数。
 */
struct MutexStats {
    uint64_t acquired_total{0};
    uint64_t contended_total{0};
    uint64_t timed_out_total{0};
    uint64_t active_waiters{0};
    uint64_t fast_acquired_total{0};
    uint64_t unlocked_total{0};
    uint64_t cancelled_total{0};
    uint64_t failed_total{0};
    uint64_t wake_total{0};
};

/**
 * @brief 读写锁分别记录读与写接纳、竞争以及超时。
 */
struct RWMutexStats {
    MutexStats read;
    MutexStats write;
};

/**
 * @brief 条件等待与通知累计值。
 */
struct CondStats {
    uint64_t wait_total{0};
    uint64_t timed_out_total{0};
    uint64_t cancelled_total{0};
    uint64_t notify_one_total{0};
    uint64_t notify_all_total{0};
    uint64_t active_waiters{0};
    uint64_t completed_total{0};
    uint64_t failed_total{0};
    uint64_t wakes_delivered_total{0};
};

/**
 * @brief 一次性信号的等待结果与通知累计值。
 */
struct SignalStats {
    uint64_t wait_total{0};
    uint64_t completed_total{0};
    uint64_t timed_out_total{0};
    uint64_t cancelled_total{0};
    uint64_t notify_total{0};
    uint64_t active_waiters{0};
    uint64_t fast_completed_total{0};
    uint64_t failed_total{0};
    uint64_t wakes_delivered_total{0};
};

/**
 * @brief 同步原语的进程级基础计数。
 */
struct SyncStats {
    uint64_t origin_time_ns{0};
    uint64_t sample_time_ns{0};
    MutexStats mutex;
    RWMutexStats rw_mutex;
    CondStats cond;
    SignalStats signal;
};

/**
 * @brief 所有通道规格共用的收发与关闭计数。
 */
struct ChanStats {
    uint64_t send_total{0};
    uint64_t recv_total{0};
    uint64_t blocked_send_total{0};
    uint64_t blocked_recv_total{0};
    uint64_t timed_out_total{0};
    uint64_t cancelled_total{0};
    uint64_t closed_total{0};
};

/**
 * @brief 单个通道的容量、等待者与收发结果快照。
 */
struct ChanInstanceStats {
    uint64_t capacity{0}, buffered{0}, send_waiters{0}, recv_waiters{0};
    bool closed{false};
    uint64_t send_immediate_total{0}, send_blocked_total{0}, send_timed_out_total{0}, send_closed_total{0},
        send_failed_total{0};
    uint64_t recv_immediate_total{0}, recv_blocked_total{0}, recv_timed_out_total{0}, recv_closed_total{0},
        recv_failed_total{0};
};

/**
 * @brief 通道与多路选择的进程级基础计数。
 */
struct ChanSelectStats {
    uint64_t origin_time_ns{0};
    uint64_t sample_time_ns{0};
    ChanStats chan;
    uint64_t select_total{0};
    uint64_t select_completed_total{0};
    uint64_t select_timed_out_total{0};
    uint64_t select_cancelled_total{0};
    uint64_t select_default_total{0};
    uint64_t select_failed_total{0};
};

/**
 * @brief 只读调度器计数，不启动运行时；字段可来自略有先后的观察点。
 * @return 若明细分配失败，仍返回总数，details_complete=false 且 workers 为空。
 */
SchedulerStats GetSchedulerStats() noexcept;

/**
 * @brief 在同一把池锁下复制栈池统计；未创建全局池时返回零计数。
 * @return 若明细分配失败，仍返回总数，details_complete=false 且 buckets 为空。
 */
StackPoolStats GetStackPoolStats() noexcept;

/**
 * @brief 汇总等待计数（汇总时短暂加内部锁读取活跃线程分片），字段间不做事务式同步。
 */
WaitSubsystemStats GetWaitStats() noexcept;

/**
 * @brief 汇总同步原语计数（汇总时短暂加内部锁读取活跃线程分片），字段间不做事务式同步。
 */
SyncStats GetSyncStats() noexcept;

/**
 * @brief 汇总通道与选择计数（汇总时短暂加内部锁读取活跃线程分片），字段间不做事务式同步。
 */
ChanSelectStats GetChanSelectStats() noexcept;

} // namespace bbt::coroutine
