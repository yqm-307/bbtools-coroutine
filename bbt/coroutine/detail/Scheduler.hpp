/**
 * 调度器 Scheduler：Processer 管理、任务投递与扩缩容。
 */
#pragma once
#include <atomic>
#include <bbt/coroutine/runtime/RuntimeOptions.hpp>
#include <bbt/coroutine/sync/WaitTypes.hpp>
#include <chrono>
#include <condition_variable>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#include <bbt/core/clock/Clock.hpp>
#include <bbt/core/thread/Lock.hpp>
#include <bbt/coroutine/utils/lockfree/blockingconcurrentqueue.h>
#include <bbt/coroutine/detail/Processer.hpp>
#include <bbt/coroutine/detail/Coroutine.hpp>
#include <bbt/coroutine/object/CoRuntimeOnly.hpp>

namespace bbt::co {
struct ExternalWorkerPinToken;
struct ExternalTaskOptions;
} // namespace bbt::co

namespace bbt::co::detail {

struct ProcesserScalingBounds;
struct ExternalSubmitHooks;

/**
 * @brief 调度器
 *
 * Scheduler是协程的调度中心，负责管理和调度所有协程任务。
 *
 * Scheduler的主要职责包括：
 *  - 管理Processer（协程执行单元）
 *  - 管理全局协程队列
 *  - 负载均衡和任务窃取
 *  - 提供协程注册和激活接口
 *  - 事件派发
 *  - 栈池动态调整
 *
 *
 * Scheduler本身压力较小，希望如果后续有调整放在Scheduler中
 *
 * 执行模型：多 Processer 并行，每线程一个；单个协程同一时刻只在
 * 一个 Processer 上 Resume；挂起后可入全局队列并被其他 Processer 取出。
 * TLS（g_bbt_tls_processer / g_bbt_tls_coroutine_co）只在 Processer 线程、
 * 当前协程栈上有效。
 * 稳定入口：GetInstance / Start / LoopOnce / RegistCoroutineTask / IsInitialized。
 * g_scheduler 即 GetInstance()，本阶段单例，进程寿命（不在静态退出期析构）。
 * Start 一次：成功初始化后重复 Start 抛 std::logic_error，不再重置配置/队列或新增 worker。
 * 没有业务停机入口：不提供 Stop/restart，挂起协程不做栈展开的语义不变。
 * Start(THREAD) 后不要 LoopOnce。
 * EventLoop 只通过 CoPoller::PollOnce 驱动。不直接依赖 Poller/epoll/ASIO。
 * 换 backend 改 CoPoller，不改本头。
 *
 * ---- 动态扩缩容的字段/所有权/锁序总表（实现说明，运行时契约）----
 * 字段                                所有者/写者                 读者                      发布点
 * m_active_snapshot (shared_ptr<const vector>)  扩缩容提交（m_processer_map_mutex 下）  投递/steal/广播/诊断  提交时整体 swap
 * m_processer_map                    扩缩容提交（map 锁下）      定向查找/绑定/查询       同一次提交
 * m_workers (WorkerRecord)           扩缩容 prepare/commit、reaper   reaper/诊断             提交 append；join 后 erase
 * Processer::m_lifecycle/admission   Scheduler（m_lifecycle_mutex 下） 所有投递路径           atomic release
 * Processer 本地队列                 worker 自身 / admission gate 保活      worker/steal          enqueue 后 _PublishRunnable
 *
 * 有向锁序（只能从左到右）：
 *   m_start_mutex
 *     -> m_lifecycle_mutex（resize 串行 + driver 绑定/退役互斥）
 *       -> m_processer_map_mutex（registry/snapshot/workers）
 *         -> m_global_queue_mutex（仅普通投递；drain 不持 map）
 *         -> m_run_cond_mutex（唤醒 worker）
 *         -> Processer::m_driver_slot_mutex -> binding->m_mutex
 *   反向只允许“释放后再取”，例如 worker 睡前复查在 run_cond 内只做无锁
 *   global try_dequeue，不再取 map/lifecycle；reaper 在 join 前释放全部锁。
 * 旧 snapshot/map 命中只保对象寿命；真正写本地队列前必须重新通过
 * admission/state gate（AddCoroutineTask / _TryGetCoroutineFromGlobal /
 * Steal / 睡前复查 / driver Wake 路径均遵守）。
 */
class Scheduler {
private:
    template <class F>
    using EnableTaskCallback = std::enable_if_t<
        !std::is_same_v<std::decay_t<F>, CoroutineCallback>
            && (std::is_convertible_v<F&&, CoroutineCallback> || HasCoDomainRestriction_v<std::decay_t<F>>),
        int>;

    template <class F> static CoroutineCallback _CheckedTaskCallback(F&& handle)
    {
        static_assert(!HasCoDomainRestriction_v<std::decay_t<F>>, "Coroutine tasks cannot carry Co-only types");
        return std::forward<F>(handle);
    }

    /**
     * 扩容批次启动门：全部 worker 线程创建成功并完成 registry 提交后
     * 才一次放行；失败只取消/join 未公开批次。
     */
    struct BatchStartGate {
        std::mutex m_mutex;
        std::condition_variable m_cv;
        bool m_started{false};
        bool m_cancel{false};
        size_t m_ready_num{0};
        bool m_failed{false};
    };

    /**
     * 一个物理 worker 的稳定记录：线程 join 前由 m_workers 持有；
     * Exited 由 worker 发布，Joined 只在锁外 join 返回后发布。
     */
    struct WorkerRecord {
        Processer::SPtr m_processer;
        std::thread* m_thread{nullptr};

        /**
         * reaper 已认领，避免重复 join
         */
        std::atomic_bool m_claimed{false};
        std::promise<void> m_exit_promise;
        std::future<void> m_thread_exited{m_exit_promise.get_future()};
    };

    typedef std::shared_ptr<WorkerRecord> WorkerRecordSPtr;
    typedef std::vector<Processer::SPtr> ProcesserList;

    /**
     * 未完成退役/未 join 批次上限
     */
    static constexpr size_t kMaxOutstandingRetire = 32;

    /**
     * 每次有限推进的 join 数量
     */
    static constexpr size_t kMaxReapPerTick = 8;

public:
    friend class Coroutine;
    friend class Profiler;
    friend class Processer;
    friend class DriverWakeBatch;
    friend class DriverWakeDeferral;
    friend struct ExternalSubmitHooks;
    typedef std::unique_ptr<Scheduler> UPtr;
    ~Scheduler();

    static UPtr& GetInstance();

    /**
     * @brief 启动运行时（三选一驱动模式）。
     * @throw std::invalid_argument 扩缩容配置非法（无副作用，修正后可重试）
     * @throw std::logic_error 已成功启动过或正在启动（并发 Start 同样拒绝）
     * @throw std::runtime_error worker 批次创建失败（未公开任何半批 worker）
     */
    void Start(SchedulerStartOpt opt = SCHE_START_OPT_SCHE_THREAD);

    /**
     * 手动推进一步：只调一次 _OnUpdate；仅用于 SCHE_START_OPT_SCHE_NO_LOOP，S 线程已启动时断言失败。
     */
    void LoopOnce();

    /**
     * 投递一个协程任务：不指定 stack_size 的重载用 m_cfg_stack_size。无可用 worker 抛
     * std::runtime_error，其余创建失败见 Coroutine::Create；bool& succ 变体不抛，一律转 succ=false。
     */
    void RegistCoroutineTask(const CoroutineCallback& handle, const char* desc = nullptr);
    void RegistCoroutineTask(const CoroutineCallback& handle, bool& succ) noexcept;
    void RegistCoroutineTask(size_t stack_size, const CoroutineCallback& handle, const char* desc = nullptr);
    void RegistCoroutineTask(size_t stack_size, const CoroutineCallback& handle, bool& succ) noexcept;

    /**
     * @brief 精确尺寸/保护属性提交；Co 缓存未命中按 wait 等待维护流，失败不入队。
     */
    void RegistCoroutineTask(
        StackRequest request,
        const CoroutineCallback& handle,
        const WaitOptions& wait = {},
        const char* desc = nullptr);
#ifdef BBT_COROUTINE_STACK_TESTING
    static void _TestFailNextSubmit() noexcept;

private:
    static std::atomic_bool s_test_fail_submit;

public:
#endif

    /**
     * @brief 定向首投：只把协程放入目标已登记 worker 的初始队列，
     *  不承诺首次 Resume 在目标执行（stealing 与挂起恢复路径不变）。
     * @throw std::logic_error 未初始化；std::invalid_argument 非法或已退役目标；
     *  分配失败沿用 RegistCoroutineTask 既有异常
     */
    void RegistCoroutineTaskOn(ProcesserId target, const CoroutineCallback& handle, const char* desc = nullptr);
    void RegistCoroutineTaskOn(
        ProcesserId target, size_t stack_size, const CoroutineCallback& handle, const char* desc = nullptr);

    template <class F, EnableTaskCallback<F> = 0> void RegistCoroutineTask(F&& handle, const char* desc = nullptr)
    {
        RegistCoroutineTask(_CheckedTaskCallback(std::forward<F>(handle)), desc);
    }

    template <class F, EnableTaskCallback<F> = 0>
    void RegistCoroutineTask(F&& handle, bool& succ) noexcept(std::is_nothrow_constructible_v<CoroutineCallback, F&&>)
    {
        RegistCoroutineTask(_CheckedTaskCallback(std::forward<F>(handle)), succ);
    }

    template <class F, EnableTaskCallback<F> = 0>
    void RegistCoroutineTask(size_t stack_size, F&& handle, const char* desc = nullptr)
    {
        RegistCoroutineTask(stack_size, _CheckedTaskCallback(std::forward<F>(handle)), desc);
    }

    template <class F, EnableTaskCallback<F> = 0>
    void RegistCoroutineTask(size_t stack_size, F&& handle, bool& succ) noexcept(
        std::is_nothrow_constructible_v<CoroutineCallback, F&&>)
    {
        RegistCoroutineTask(stack_size, _CheckedTaskCallback(std::forward<F>(handle)), succ);
    }

    template <class F, EnableTaskCallback<F> = 0>
    void RegistCoroutineTask(StackRequest request, F&& handle, const WaitOptions& wait = {}, const char* desc = nullptr)
    {
        RegistCoroutineTask(request, _CheckedTaskCallback(std::forward<F>(handle)), wait, desc);
    }

    template <class F, EnableTaskCallback<F> = 0>
    void RegistCoroutineTaskOn(ProcesserId target, F&& handle, const char* desc = nullptr)
    {
        RegistCoroutineTaskOn(target, _CheckedTaskCallback(std::forward<F>(handle)), desc);
    }

    template <class F, EnableTaskCallback<F> = 0>
    void RegistCoroutineTaskOn(ProcesserId target, size_t stack_size, F&& handle, const char* desc = nullptr)
    {
        RegistCoroutineTaskOn(target, stack_size, _CheckedTaskCallback(std::forward<F>(handle)), desc);
    }

    /**
     * ---- processer driver adapter（运行时契约，见 IProcesserDriver.hpp）----
     * 注册失败不改 out_token；查询失败不改 out_snapshot。GetWorkerProcesserIds 枚举 active 快照，
     * 结果可能过期，绑定/定向投递前须重新校验；未初始化或快照为空时返回空 vector。
     */
    std::vector<ProcesserId> GetWorkerProcesserIds();
    ProcesserDriverStatus RegisterProcesserDriver(
        ProcesserId target, std::shared_ptr<IProcesserDriver> driver, ProcesserDriverToken& out_token);
    ProcesserDriverStatus QueryProcesserDriver(ProcesserId target, ProcesserDriverSnapshot& out_snapshot);
    ProcesserDriverStatus UnregisterProcesserDriver(const ProcesserDriverToken& token);

    /**
     * ---- Processer 动态扩缩容控制/观察（运行时契约）----
     * 返回值只表示“目标是否已提交”；Ok/Pending 都不是物理线程已 join 的收据。
     * 合法手动请求（含 same-target）切 Manual 并复位双向样本；未初始化、
     * 越界、driver 约束、创建失败、SelfRetire、Busy 不改变 target/mode/样本。
     * 手动与自动、扩/缩共用同一串行入口。
     */
    ProcesserResizeResult SetProcesserNum(size_t num);
    ProcesserResizeResult SetProcesserAutoScale(bool enable);

    /**
     * active 是权威活动集合（已扣除 Retiring/Exited），不是物理线程总数。
     * target/mode 不查初始化（Start 前读到 0 与 Manual），其余三个未初始化返回 0。
     */
    size_t GetProcesserNum();
    size_t GetProcesserTargetNum();
    size_t GetProcesserRetiringNum();
    size_t GetProcesserExitedUnjoinedNum();
    ProcesserScalingMode GetProcesserScalingMode();

    /**
     * 挂起协程就绪后回到可运行集合：先试当前 worker 的 admission（就地入队），
     * 再试挂起时的 worker；拒收才回全局队列并广播 active worker。
     */
    void OnActiveCoroutine(CoroutinePriority priority, Coroutine::Ptr coroutine, ProcesserId wait_processer_id);

    /**
     * @brief 运行时是否已完成必要初始化（runtime/worker/poller）。
     *
     * 初始化完成后恒为 true，不因业务关闭归零——进程寿命内不会再有
     * “已停止”状态。初始化标志在进入运行循环前发布。
     */
    bool IsInitialized() const noexcept { return m_initialized.load(std::memory_order_acquire); }

    /**
     * @brief 查询统计不触发单例构造；已构造的全局调度器具有进程寿命。
     */
    static const Scheduler* TryGetInstance() noexcept;

    /**
     * @brief 读取 active worker 明细和含退役 worker 的累计计数。
     */
    SchedulerStats GetBaseStats() const noexcept;

protected:
    /**
     * 从全局队列中取一定数量的协程；逐项通过目标 worker 的 admission
     * gate（关闭则把该项送回全局并停止），避免 global pull 写入 retired P。
     */
    size_t GetCoroutineFromGlobal(CoroutinePriority priority, size_t size, Processer& owner);

    /**
     * @brief 尝试窃取任务（线程安全）
     *
     * @param thief 窃取者
     * @return 偷取任务数量
     */
    int TryWorkSteal(Processer::SPtr thief);

protected:
    Scheduler();
    void _Init(const ProcesserScalingBounds& bounds);

    /**
     * Start 状态机：NotStarted → Starting → Initialized；其它转移即重复启动
     */
    enum class StartState { NotStarted, Starting, Initialized };

    void _Run();

    /**
     * worker 无进展检测（stall）：读各 active worker 在 m_exec_mutex 下的快照，
     * 超过 m_cfg_worker_stall_warn_ms 才上报；配置为 0 时整段跳过。
     */
    void _FixTimingScan();

    /**
     * 创建 initial 个 worker；失败时本批已创建线程全部取消/join，不公开半批
     */
    bool _CreateProcessers(size_t initial_num);

    /**
     * 新线程入口：等批次放行后安装 TLS Processer 并运行
     */
    void _WorkerMain(WorkerRecordSPtr record, std::shared_ptr<BatchStartGate> gate);

    /**
     * 取消未公开批次：置 cancel、唤醒、join、释放线程对象
     */
    void _CancelBatch(std::shared_ptr<BatchStartGate>& gate, std::vector<WorkerRecordSPtr>& records);

    /**
     * 以下 *Locked 入口由调用方持有 m_lifecycle_mutex。
     * 返回的 out_notify 必须在退出全部锁后逐个 _PublishRunnable。
     */
    ProcesserResizeResult _ApplyTargetLocked(
        size_t target, std::vector<Processer::SPtr>& out_notify, std::unique_lock<std::mutex>& lifecycle_lock);
    bool _PrepareExpansionLocked(
        size_t need, std::vector<Processer::SPtr>& out_new, std::unique_lock<std::mutex>& lifecycle_lock);
    ProcesserResizeResult _CommitShrinkLocked(size_t need, size_t target, std::vector<Processer::SPtr>& out_notify);
    size_t _ActiveCountLocked();

    /**
     * 调用方另持 map 锁
     */
    size_t _CountOutstandingRetireLocked();
    void _ResetScalingSamplesLocked();

    /**
     * 每采样拍驱动自动策略；NO_LOOP 由 LoopOnce 调用
     */
    void _AutoScaleTick();

    /**
     * 一拍自动伸缩的负载读数：近似值，只作控制信号，不证明队列为空或可安全退役
     */
    struct ScalingLoad {

        /**
         * 全局队列 + active 本地队列的近似待运行数
         */
        uint64_t m_queue_total{0};

        /**
         * 忙碌 worker 占 active worker 的百分比
         */
        size_t m_busy_percent{0};
    };

    /**
     * 以下为 _AutoScaleTick 的分步，均由持 m_lifecycle_mutex 的调用方调用
     */
    bool _ClaimAutoSampleLocked();
    bool _SampleScalingLoadLocked(ScalingLoad& out_load);
    void _AccumulateScalingHitsLocked(const ScalingLoad& load);
    void
    _ApplyScalingDecisionLocked(std::vector<Processer::SPtr>& out_notify, std::unique_lock<std::mutex>& lifecycle_lock);
    void _ScaleUpOneStepLocked(std::vector<Processer::SPtr>& out_notify, std::unique_lock<std::mutex>& lifecycle_lock);
    void
    _ScaleDownOneStepLocked(std::vector<Processer::SPtr>& out_notify, std::unique_lock<std::mutex>& lifecycle_lock);

    /**
     * 有限推进 reaper：只认领 Exited，join 全程不持 runtime/driver/队列锁
     */
    void _ReapRetiredWorkers();

    /**
     * 唤醒当前 active worker（drain 后把全局任务交给剩余 worker）
     */
    void _WakeActiveWorkers();

    /**
     * worker drain 的全局入队（可靠重试由调用方负责）
     */
    bool _EnqueueGlobal(CoroutinePriority priority, Coroutine::Ptr coroutine);

    /**
     * 锁内完成挑选+入队+发布；返回已移交的稳定 worker（失败为 nullptr），
     * 由调用方在退出全部锁后 _WakeDriver
     */
    Processer::SPtr _LoadBlance2Proc(CoroutinePriority priority, Coroutine::Ptr co);

    /**
     * 延期补发 driver Wake；无特定目标时广播 active，不重新发布任务/latch。
     */
    static void _WakeProcesserDrivers(ProcesserId target);
    Processer::SPtr _FindActiveProcesser(ProcesserId id);

    /**
     * 初始化全局实例
     */
    void _InitGlobalUniqInstance();

    /**
     * worker 就绪后、进入运行循环前发布初始化完成标志
     */
    void _PublishInitialized();

    bool _SubmitExternalCoroutine(
        const ExternalTaskOptions& options, std::unique_ptr<Coroutine> coroutine, std::string& out_error);
    int _AcquireExternalWorkerPin(ProcesserId target, ExternalWorkerPinToken& out_token) noexcept;
    int _ReleaseExternalWorkerPin(const ExternalWorkerPinToken& token) noexcept;

    /**
     * 一拍运行时推进：自动采样 + reaper + poll 事件派发 + stall 扫描 + 栈池维护。
     * 有事件就继续排空，没有就返回给 _Run 控制节拍。
     */
    void _OnUpdate();

private:
    /**
     * Scheduler
     *
     * 调度器开启时间
     */
    bbt::core::clock::Timestamp<> m_begin_timestamp;
    std::thread* m_sche_thread{nullptr};

    /**
     * Processer 管理（active 权威集合 + 物理 worker 记录）
     */
    std::map<ProcesserId, Processer::SPtr> m_processer_map;
    std::shared_ptr<const ProcesserList> m_active_snapshot;
    std::vector<WorkerRecordSPtr> m_workers;
    std::atomic<uint32_t> m_load_idx{0};
    std::atomic<uint32_t> m_steal_idx{0};
    mutable std::mutex m_processer_map_mutex;

    /* 与 m_workers 的移除同锁提交，确保累计值不因退役回退。 */
    WorkerStats m_retired_worker_totals;
    std::atomic<uint64_t> m_base_retired_workers_total{0};
    std::atomic<uint64_t> m_base_submitted_total{0};
    std::atomic<uint64_t> m_base_admitted_total{0};
    std::atomic<uint64_t> m_base_rejected_total{0};
    std::atomic<uint64_t> m_base_live_coroutines{0};
    std::atomic<uint64_t> m_base_blocked_coroutines{0};

    /**
     * resize 串行 + driver 绑定/退役互斥；不跨 join/外部回调持有
     */
    std::mutex m_lifecycle_mutex;

    /**
     * 扩缩容策略状态（m_lifecycle_mutex 下写；Start 前初始化）
     */
    size_t m_min_num{1};
    size_t m_max_num{1};
    std::atomic<size_t> m_target_num{0};
    std::atomic<ProcesserScalingMode> m_scaling_mode{ProcesserScalingMode::Manual};
    size_t m_scale_interval_ms{100};
    size_t m_scale_up_samples{3};
    size_t m_scale_down_samples{3};
    size_t m_scale_step{1};
    size_t m_scale_up_busy_percent{80};
    size_t m_scale_down_busy_percent{20};
    size_t m_scale_up_queue_watermark{1};
    size_t m_scale_down_queue_watermark{0};
    size_t m_scale_up_hits{0};
    size_t m_scale_down_hits{0};
    std::chrono::steady_clock::time_point m_last_auto_sample{};

    /**
     * coroutine全局队列
     */
    CoPriorityQueue m_global_coroutine_queue;

    /**
     * 外部 Notify 的在途入队必须串行，避免与队列遍历并发。
     */
    std::mutex m_global_queue_mutex;

    /**
     * Start 一次性：状态转移与检查同锁，布尔字段不足以拒绝并发 Start。
     */
    std::mutex m_start_mutex;
    StartState m_start_state{StartState::NotStarted};
    std::atomic_bool m_initialized{false};

    uint64_t m_regist_coroutine_count{0};
};

} // namespace bbt::co::detail
