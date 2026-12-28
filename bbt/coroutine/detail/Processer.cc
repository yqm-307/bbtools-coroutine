/**
 * Processer 的实现：admission 入队/排空、worker 调度循环、driver 单槽的绑定
 * 与同代解绑。锁序与所有权规则见 Processer.hpp 的成员注释。
 */
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <utility>
#include <bbt/core/clock/Clock.hpp>
#include <bbt/coroutine/detail/Processer.hpp>
#include <bbt/coroutine/detail/ExternalContextDetail.hpp>
#include <bbt/coroutine/detail/DriverWakeDeferral.hpp>
#include <bbt/coroutine/detail/CoPollEvent.hpp>
#include <bbt/coroutine/detail/Profiler.hpp>
#include <bbt/coroutine/detail/Scheduler.hpp>
#include <bbt/coroutine/detail/GlobalConfig.hpp>

namespace bbt::co::detail {

namespace {

/**
 * @brief 单代 driver callback lease（栈上 RAII，不可移动）。
 *
 * 构造：持 binding 强引用，在 binding 锁内按状态决定是否授予并
 * ++inflight；析构：锁内 --inflight，归零时唤醒解绑等待者。
 *  - 普通 callback（Tick/Wait/Wake）：仅 Bound 授予。
 *  - 终止 Wake（terminal=true）：Bound/Failed/Detaching 且未 detached
 *    时授予——解绑期间的最后一次 Wake 不能被 Detaching 拒绝。
 *
 * TLS 链式 lease 栈：每次成功授予把本对象压入线程局部队首，用于
 * Unregister 检测「当前线程持有该代任一 lease」（含外线程 Wake 与
 * 嵌套调用），不引入额外分配。
 */
class DriverCallbackLease {
public:
    /**
     * 普通 callback 构造：锁内按状态授予并 ++inflight
     */
    DriverCallbackLease(const std::shared_ptr<ProcesserDriverBinding>& binding, bool terminal)
        : m_binding(binding)
    {
        auto& b = *m_binding;
        std::lock_guard<std::mutex> lock(b.m_mutex);
        const bool granted =
            !b.m_detached
            && (b.m_state == ProcesserDriverState::Bound || (terminal && b.m_state == ProcesserDriverState::Detaching)
                || (terminal && b.m_state == ProcesserDriverState::Failed));
        if (!granted)
            return;

        ++b.m_inflight;
        m_prev = _TlsHead();
        _TlsHead() = this;
        m_acquired = true;
    }

    /**
     * AdoptTag：inflight 已由解绑 leader 在 Detaching 锁内预留，adopt 只
     * 压入 TLS 栈（供 ThreadHolds 检测本线程持该代 lease），不再 ++；
     * 析构照常 pop 与 --/notify。终止 Wake 必须走此入口，否则嵌套同代
     * Unregister 会绕过 lease 检测等待自身。
     */
    struct AdoptReservedTag {};

    DriverCallbackLease(const std::shared_ptr<ProcesserDriverBinding>& binding, AdoptReservedTag)
        : m_binding(binding)
    {
        m_prev = _TlsHead();
        _TlsHead() = this;
        m_acquired = true;
    }

    DriverCallbackLease(const DriverCallbackLease&) = delete;
    DriverCallbackLease& operator=(const DriverCallbackLease&) = delete;

    ~DriverCallbackLease()
    {
        if (!m_acquired)
            return;

        /**
         * LIFO：lease 只在同一线程的栈作用域内嵌套，本对象必在队首
         */
        Assert(_TlsHead() == this);
        _TlsHead() = m_prev;

        auto& b = *m_binding;
        {
            std::lock_guard<std::mutex> lock(b.m_mutex);
            --b.m_inflight;
        }
        b.m_cv.notify_all();
    }

    bool Acquired() const { return m_acquired; }

    /**
     * 当前线程是否持有该 binding（同代）的任一 lease
     */
    static bool ThreadHolds(const ProcesserDriverBinding* binding) noexcept
    {
        for (auto* p = _TlsHead(); p != nullptr; p = p->m_prev)
            if (p->m_binding.get() == binding)
                return true;
        return false;
    }

private:
    static DriverCallbackLease*& _TlsHead() noexcept
    {
        static thread_local DriverCallbackLease* tl_head = nullptr;
        return tl_head;
    }

    std::shared_ptr<ProcesserDriverBinding> m_binding;
    DriverCallbackLease* m_prev{nullptr};
    bool m_acquired{false};
};

/**
 * 轻量 busy 信号的作用域守卫：只覆盖用户协程 Resume 本身，不依赖
 * m_cfg_worker_stall_warn_ms。异常退出也必须复位，否则自动缩容会
 * 把该 worker 永久认为忙。
 */
class BusyScope {
public:
    explicit BusyScope(std::atomic_bool& busy)
        : m_busy(busy)
    {
        m_busy.store(true, std::memory_order_release);
    }

    ~BusyScope() { m_busy.store(false, std::memory_order_release); }

    BusyScope(const BusyScope&) = delete;
    BusyScope& operator=(const BusyScope&) = delete;

private:
    std::atomic_bool& m_busy;
};

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
std::uint64_t DiagNowNs() noexcept
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
#endif

} // namespace

Processer::SPtr Processer::Create()
{
    return std::make_shared<Processer>();
}

#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
Processer::SPtr& Processer::_GetLocalProcesserStorage()
{

    /**
     * 创建型入口与只读查询必须共享唯一的 TLS 实例。
     */
    static thread_local Processer::SPtr tl_processer = nullptr;
    return tl_processer;
}

Processer::SPtr Processer::TryGetLocalProcesser()
{
    return _GetLocalProcesserStorage();
}

Processer::SPtr Processer::GetLocalProcesser()
{
    auto& tl_processer = _GetLocalProcesserStorage();
    if (tl_processer == nullptr) {
        tl_processer = Create();
#ifdef BBT_COROUTINE_PROFILE
        g_bbt_profiler->OnEvent_StartProcesser(tl_processer);
#endif
    }

    return tl_processer;
}

void Processer::_InstallLocalProcesser(SPtr proc)
{

    /**
     * commit 阶段已完成 Scheduler/Profiler 登记；这里只把新线程的 TLS
     * 指向同一个 P，避免惰性创建第二个未登记的 Processer。
     */
    _GetLocalProcesserStorage() = std::move(proc);
}

ProcesserId Processer::_GenProcesserId()
{

    /**
     * 进程内单调递增；退役后的 id 不再分配（契约：已退役 P 身份不复用）。
     */
    static std::atomic_uint64_t _generate_id{BBT_COROUTINE_INVALID_PROCESSER_ID};
    return (++_generate_id);
}

Processer::Processer()
    : m_id(_GenProcesserId())
{
    m_run_status = ProcesserStatus::PROC_SUSPEND;
}

Processer::~Processer() {}

ProcesserStatus Processer::GetStatus()
{
    return m_run_status;
}

size_t Processer::GetLoadValue()
{
    return GetExecutableNum();
}

size_t Processer::GetExecutableNum()
{
    return m_coroutine_queue.Size();
}

ProcesserId Processer::GetId()
{
    return m_id;
}

bool Processer::AddCoroutineTask(CoroutinePriority priority, Coroutine::Ptr coroutine)
{

    /**
     * 外部普通投递：入队后需要 _PublishRunnable 唤醒 worker。
     */
    /**
     * notify = true
     */
    return _EnqueueAdmitted(priority, coroutine, true);
}

bool Processer::_EnqueueAdmitted(CoroutinePriority priority, Coroutine::Ptr coroutine, bool notify)
{
    AssertWithInfo(coroutine != nullptr, "coroutine is nullptr!");
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS

    /**
     * 仍由投递方持有；即使本地拒绝后改投全局，也保留同一次就绪起点。
     */
    coroutine->_StampDiagEnqueue();
#endif
    if (!m_admission_open.load(std::memory_order_acquire))
        return false;

    /**
     * admission 与入队的线性化：先登记 in-flight，再复查 admission。
     * retire 先关闭 admission 后，本路径要么在关闭前完成入队（随后由
     * worker drain 收回），要么在复查时拒绝，绝不落入已排空的 retired
     * 本地队列。
     */
    m_enqueue_inflight.fetch_add(1, std::memory_order_seq_cst);
    if (!m_admission_open.load(std::memory_order_seq_cst)) {
        _ReleaseEnqueueSlot();
        return false;
    }

    const bool enqueued = m_coroutine_queue.Enqueue(
        coroutine->m_cfs,
        coroutine,
        priority,
        g_bbt_coroutine_config->RuntimeSnapshot().processer_priority_runtime_budget_us[priority]);
    if (enqueued)
        m_base_admitted_count.fetch_add(1, std::memory_order_relaxed);
    _ReleaseEnqueueSlot();
    if (!enqueued)

        /**
         * 调用方仍持有协程所有权，可重试/显式拒绝
         */
        return false;

    /**
     * 锁内只发布 latch/cond：driver Wake 由调用方在退出调用链锁后
     * 经 _NotifyRunnable/_WakeDriver 触发（deferral 生效时只记 pending）。
     * notify=false 用于 worker 自身在持 run_cond 的睡前复查/steal 路径，
     * 避免对同一把 m_run_cond_mutex 自锁。
     */
    if (notify)
        _PublishRunnable();
    return true;
}

void Processer::_ReleaseEnqueueSlot()
{
    if (m_enqueue_inflight.fetch_sub(1, std::memory_order_acq_rel) == 1
        && !m_admission_open.load(std::memory_order_acquire)) {

        /**
         * 与 _WaitEnqueueQuiescent 的谓词共用 mutex，避免丢唤醒
         */
        std::lock_guard<std::mutex> lock(m_enqueue_wait_mutex);
        m_enqueue_wait_cv.notify_all();
    }
}

void Processer::_WaitEnqueueQuiescent()
{

    /**
     * 只能在 admission 关闭后调用：计数由生产者入队时 ++/--，开着时等到的是新入队而非排空。
     */
    std::unique_lock<std::mutex> lock(m_enqueue_wait_mutex);
    m_enqueue_wait_cv.wait(lock, [this] { return m_enqueue_inflight.load(std::memory_order_seq_cst) == 0; });
}

void Processer::_PublishRunnable()
{

    /**
     * 与 wait 的谓词检查/解锁入睡共用锁。不能只改 atomic 后 notify：
     * 通知可能落在谓词检查与真正入睡之间；也不能按旧状态跳过运行中的 P。
     */
    {
        std::lock_guard<std::mutex> lock(m_run_cond_mutex);
        m_run_cond_notify.store(false, std::memory_order_release);
    }
    m_run_cond.notify_one();
}

void Processer::_NotifyRunnable()
{
    _PublishRunnable();
    _WakeDriver();
}

void Processer::_WaitForWork()
{

    /**
     * 已确认退役：不再取全局/等待，交给 _Run 尾部排空本地队列。
     */
    if (m_retire_requested.load(std::memory_order_acquire))
        return;

    const auto timeout_us = bbt::core::clock::us(g_bbt_coroutine_config->RuntimeSnapshot().processer_proc_interval_us);

    /**
     * lease 在 run_cond 锁外获取，不建立 binding→run_cond 嵌套锁序；
     * 没有 binding 或 lease 被 Failed/Detaching 拒绝时走原有分支，
     * 不加新的本地 approx 门控（避免 size_approx 假阳性忙等）。
     */
    auto binding = _GetDriverBinding();
    if (binding != nullptr) {
        /**
         * terminal = false
         */
        DriverCallbackLease lease(binding, false);
        if (lease.Acquired()) {
            bool should_wait = false;
            {
                std::unique_lock<std::mutex> lock(m_run_cond_mutex);

                /**
                 * 发布在加锁前：在此取得实际全局任务；发布在复查后：通知者
                 * 必须等复查线程退出锁后才能置位 latch。driver Wait 只在
                 * 本地/global 复查均无 runnable 且无待处理 latch 时进入。
                 */
                if (_TryGetCoroutineFromGlobal() == 0 && GetExecutableNum() <= 0
                    && m_run_cond_notify.load(std::memory_order_acquire))
                    should_wait = true;
                else
                    m_run_cond_notify.store(true, std::memory_order_release);
            }
            if (should_wait) {

                /**
                 * 锁外执行 driver Wait；之间到达的 Wake 由 driver 持久记忆，
                 * latch 通知照常置位、下一轮复查不会丢。
                 */
                ProcesserDriverResult ret = ProcesserDriverResult::Ok;
                try {
                    ret = binding->m_driver->Wait(timeout_us);
                } catch (...) {
                    _DriverFail(binding, ProcesserDriverFailure::Wait, std::current_exception());
                    return;
                }
                if (ret == ProcesserDriverResult::Failed)
                    _DriverFail(binding, ProcesserDriverFailure::Wait, nullptr);
            }
            return;
        }
    }

    /**
     * 无 driver（或 Failed/Detaching 拒绝普通 lease）：保留原有路径，
     * 睡前 global/实际本地队列复查 + 锁内 latch 等待。
     */
    std::unique_lock<std::mutex> lock(m_run_cond_mutex);
    if (_TryGetCoroutineFromGlobal() == 0 && GetExecutableNum() == 0)
        m_run_cond.wait_for(lock, timeout_us, [this] {
            return !m_is_running.load(std::memory_order_acquire) || !m_run_cond_notify.load(std::memory_order_acquire)
                   || m_retire_requested.load(std::memory_order_acquire);
        });
    m_run_cond_notify.store(true, std::memory_order_release);
}

void Processer::_Init()
{

    /**
     * 复位到 Preparing：admission 关、retire 未请求、in-flight 清零。Start 和
     * prepare 阶段各调用一次，此后到 commit 之间不允许有生产者。
     */
    m_run_status.store(ProcesserStatus::PROC_DEFAULT, std::memory_order_release);
    m_is_running.store(true, std::memory_order_release);
    m_run_cond_notify.store(true, std::memory_order_release);
    m_running_coroutine = nullptr;
    m_lifecycle.store(ProcesserLifecycleState::Preparing, std::memory_order_release);
    m_admission_open.store(false, std::memory_order_release);
    m_retire_requested.store(false, std::memory_order_release);
    m_busy.store(false, std::memory_order_release);
    m_enqueue_inflight.store(0, std::memory_order_release);
}

void Processer::_Activate()
{

    /**
     * commit 阶段在 map/lifecycle 锁内调用：先开 admission，再发布 Active。
     * 观察者通过同一把 Scheduler 锁看到两个状态，不会出现“Active 但拒收”。
     */
    m_admission_open.store(true, std::memory_order_release);
    m_lifecycle.store(ProcesserLifecycleState::Active, std::memory_order_release);
}

void Processer::_BeginRetire()
{

    /**
     * 调用方持有 Scheduler 的 lifecycle 互斥，且已确认 slot 为空。
     * 顺序：先关 admission（新投递立即拒绝），再发布 Retiring，最后
     * 置 retire 请求；worker 在自身调度栈的安全点确认。
     *
     * 与 enqueue 的登记/复查及 drain 的计数读取组成 SC 全序；仅用
     * acquire/release 允许双方同时看到旧值，造成 drain 结束后仍入队。
     */
    m_admission_open.store(false, std::memory_order_seq_cst);
    m_lifecycle.store(ProcesserLifecycleState::Retiring, std::memory_order_release);
    m_retire_requested.store(true, std::memory_order_release);
}

bool Processer::_IsActive() const noexcept
{
    return m_lifecycle.load(std::memory_order_acquire) == ProcesserLifecycleState::Active;
}

void Processer::_MarkJoined()
{
    m_lifecycle.store(ProcesserLifecycleState::Joined, std::memory_order_release);
}

void Processer::Start(bool background_thread)
{
    _Init();
    if (background_thread) {
        auto t = new std::thread([this]() { _Run(); });
        t->detach();
        return;
    }

    _Run();
}

void Processer::_Run()
{
    /**
     * 主循环：取工作（global pull + 本地队列）→ 每 kGlobalCheckInterval 轮查一次 global
     * → steal → _WaitForWork。唯一退出路径是 retire，且须在完整 disposition 之后。
     */
    while (m_is_running.load(std::memory_order_acquire)) {
        /**
         * 退役检查位于上一轮 disposition 完成后、下一次取任务前，保证已提交的 Resume 完成且不重新展开 parked 栈。
         */
        if (m_retire_requested.load(std::memory_order_acquire))
            break;

        m_run_status = ProcesserStatus::PROC_RUNNING;

        _DriverOnTick(ProcesserDriverPhase::BeforeSchedule);

        if (GetExecutableNum() <= 0)
            _TryGetCoroutineFromGlobal();

        bool any_dequeued = false;
        bool retire_now = false;

        /**
         * 限制单轮执行次数，避免全局队列检查和退役延迟过久。
         */
        for (unsigned turn = 0; turn < 64; ++turn) {
            if (m_retire_requested.load(std::memory_order_acquire)) {
                retire_now = true;
                break;
            }
            auto* selected = m_coroutine_queue.Pick();
            if (selected == nullptr)
                break;
            Coroutine::Ptr current = selected->Task();
            const bool is_external = current->IsExternal();
            m_running_coroutine = is_external ? nullptr : current;
            any_dequeued = true;

            AssertWithInfo(
                current->GetStatus() != CO_RUNNING && current->GetStatus() != CO_FINAL, "bad coroutine status!");

            m_running_coroutine_begin.exchange(bbt::core::clock::gettime_mono<bbt::core::clock::us>());

            /**
             * 配置在 Start 前冻结、运行期只读：Resume 两侧共用同一次求值，保证 set/clear
             * 成对，也少一次跨 TU 的快照读取。
             */
            const bool stall_warn = g_bbt_coroutine_config->RuntimeSnapshot().worker_stall_warn_ms > 0;
            if (stall_warn) {
                std::lock_guard<std::mutex> lock(m_exec_mutex);
                m_exec_co_id = current->GetId();
                m_exec_begin_us = m_running_coroutine_begin.load(std::memory_order_relaxed);
                m_exec_backlog = GetExecutableNum();
                const auto& d = current->GetDescription();
                size_t n = d.size() < sizeof(m_exec_desc) - 1 ? d.size() : sizeof(m_exec_desc) - 1;
                memcpy(m_exec_desc, d.data(), n);
                m_exec_desc[n] = '\0';
                m_executing = true;
            }
#ifdef BBT_COROUTINE_PROFILE
            m_co_swap_times++;
#endif

            const auto last = current->m_last_processer_id;
            if (last != BBT_COROUTINE_INVALID_PROCESSER_ID && last != m_id)
                m_base_migrated_in_count.fetch_add(1, std::memory_order_relaxed);
            current->m_last_processer_id = m_id;
            m_base_scheduled_count.fetch_add(1, std::memory_order_relaxed);

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
            const auto expected_gen = diagnostics::detail::ActiveGeneration();
            const auto enqueue_gen = std::exchange(current->m_diag_enqueue_gen, 0);
            const auto enqueue_ns = std::exchange(current->m_diag_enqueue_ns, 0);
            const auto wake_ns = std::exchange(current->m_diag_wake_ns, 0);
            const auto co_id = current->GetId();
            const auto resume_ns =
                bbt_unlikely(expected_gen != 0) && diagnostics::detail::TryAdmitSample(co_id, expected_gen)
                    ? DiagNowNs()
                    : 0;
#endif
            {
                BusyScope busy_scope(m_busy);
                if (bbt_unlikely(is_external))
                    current->_RunExternalSlice(m_id);
                else
                    current->Resume();
            }
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
            if (bbt_unlikely(resume_ns != 0) && diagnostics::detail::ActiveGeneration() == expected_gen) {
                const auto ended_ns = DiagNowNs();
                const auto ready_delay_ns = enqueue_gen == expected_gen && enqueue_ns != 0 ? resume_ns - enqueue_ns : 0;
                const auto wake_to_resume_ns = enqueue_gen == expected_gen && wake_ns != 0 ? resume_ns - wake_ns : 0;
                diagnostics::detail::RecordRunSlice(
                    expected_gen,
                    co_id,
                    static_cast<std::int32_t>(m_id),
                    ready_delay_ns,
                    ended_ns - resume_ns,
                    wake_to_resume_ns,
                    ended_ns);
            }
#endif
            if (stall_warn) {
                std::lock_guard<std::mutex> lock(m_exec_mutex);
                m_executing = false;
            }

            current->SetLastRunTimeUs(
                bbt::core::clock::gettime_mono<bbt::core::clock::us>() - m_running_coroutine_begin.load());

            m_coroutine_queue.Account(
                current->m_cfs,
                current->GetLastRunTimeUs(),
                current->m_yield_disposition == CoroutineYieldDisposition::EVENT_WAIT);

            /**
             * 先移交再发布：CommitYield（EVENT_WAIT 的 CommitPark）与
             * READY 入队都可能让该协程被其它 worker
             * 立即恢复销毁；此后 Wake 回调可重入 GetLocalCoroutineId，
             * m_running_coroutine 必须先清空，绝不向回调暴露已移交对象。
             */
            Coroutine::Ptr yielded = current;
            m_running_coroutine = nullptr;
            const auto disposition = yielded->CommitYield(m_id);
            if (disposition == CoroutineYieldDisposition::READY) {
                if (bbt_unlikely(yielded->IsFixedWorker())) {
                    if (!_EnqueueAdmitted(CO_PRIORITY_NORMAL, yielded, false))
                        std::terminate();
                } else if (!_EnqueueAdmitted(CO_PRIORITY_NORMAL, yielded, false)) {
                    while (!g_scheduler->_EnqueueGlobal(CO_PRIORITY_NORMAL, yielded))
                        std::this_thread::yield();
                    g_scheduler->_WakeActiveWorkers();
                }

                yielded = nullptr;
            } else if (disposition == CoroutineYieldDisposition::FINAL) {
                m_base_completed_count.fetch_add(1, std::memory_order_relaxed);
                delete yielded;
            } else {
                m_base_suspended_count.fetch_add(1, std::memory_order_relaxed);
            }
        }

        if (retire_now)
            break;

        if (!any_dequeued && GetExecutableNum() > 0) {
            m_base_stall_loops.fetch_add(1, std::memory_order_relaxed);
#ifdef BBT_COROUTINE_PROFILE
            m_stall_loop_count++;
#endif
        }

        if (m_retire_requested.load(std::memory_order_acquire))
            break;

        if (++m_global_check_counter >= kGlobalCheckInterval) {
            m_global_check_counter = 0;
            _TryGetCoroutineFromGlobal();
        }

        /**
         * After hook 放在 global 检查和快进 continue 之前，保持每轮 before/after 成对。
         */
        _DriverOnTick(ProcesserDriverPhase::AfterSchedule);

        if (any_dequeued && GetExecutableNum() > 0)
            continue;

        if (m_retire_requested.load(std::memory_order_acquire))
            break;

        m_run_status = ProcesserStatus::PROC_SUSPEND;
        auto steal_num = g_scheduler->TryWorkSteal(shared_from_this());
#ifdef BBT_COROUTINE_PROFILE
        m_steal_succ_times += steal_num;
#endif

        if (steal_num <= 0) {
#ifdef BBT_COROUTINE_PROFILE
            auto begin = bbt::core::clock::now<bbt::core::clock::microseconds>();
#endif
            _WaitForWork();
#ifdef BBT_COROUTINE_PROFILE
            m_suspend_cost_times.fetch_add(
                std::chrono::duration_cast<bbt::core::clock::us>(
                    bbt::core::clock::now<bbt::core::clock::microseconds>() - begin)
                    .count(),
                std::memory_order_relaxed);
#endif
        }
    }

    if (m_retire_requested.load(std::memory_order_acquire)) {
        /**
         * 退役先排空本地 runnable，再唤醒存活 worker，最后发布 Exited；线程返回、TLS 清理和 Joined 仍由 reaper 完成。
         */
        _DrainLocalToGlobal();
        g_scheduler->_WakeActiveWorkers();
        m_lifecycle.store(ProcesserLifecycleState::Exited, std::memory_order_release);
    }

    m_run_status = ProcesserStatus::PROC_EXIT;
}

size_t Processer::_TryGetCoroutineFromGlobal()
{

    /**
     * retired worker 不再从全局取任务；进入 drain 前的最后一道门。
     */
    if (!m_admission_open.load(std::memory_order_acquire))
        return 0;

    /**
     * 希望获取的总数
     */
    auto expected_size = g_bbt_coroutine_config->RuntimeSnapshot().processer_get_co_from_g_count;

    /**
     * 已经处理的数量
     */
    size_t already_count = 0;

    /**
     * 跨轮保留游标：即使配置每次仅取一个，也不能让 CRITICAL 持续挡住其它级别。
     */
    unsigned empty_levels = 0;
    while (already_count < expected_size && empty_levels < CO_PRIORITY_COUNT) {
        const auto priority = static_cast<CoroutinePriority>(m_global_pull_priority);
        m_global_pull_priority = (m_global_pull_priority + CO_PRIORITY_COUNT - 1) % CO_PRIORITY_COUNT;
        const auto pulled = g_scheduler->GetCoroutineFromGlobal(priority, 1, *this);
        already_count += pulled;
        empty_levels = pulled == 0 ? empty_levels + 1 : 0;
    }

    return already_count;
}

Coroutine::Ptr Processer::GetCurrentCoroutine()
{
    return m_running_coroutine;
}

WorkerStats Processer::SnapshotBaseStats() const noexcept
{
    WorkerStats stats;
    stats.processer_id = m_id;
    stats.busy = m_busy.load(std::memory_order_relaxed);
    stats.ready_queue_size = m_coroutine_queue.Size();
    stats.scheduled_count = m_base_scheduled_count.load(std::memory_order_relaxed);
    stats.completed_count = m_base_completed_count.load(std::memory_order_relaxed);
    stats.suspended_count = m_base_suspended_count.load(std::memory_order_relaxed);
    stats.steal_in_count = m_base_steal_in_count.load(std::memory_order_relaxed);
    stats.steal_out_count = m_base_steal_out_count.load(std::memory_order_relaxed);
    stats.migrated_in_count = m_base_migrated_in_count.load(std::memory_order_relaxed);
    stats.global_pull_count = m_base_global_pull_count.load(std::memory_order_relaxed);
    stats.stall_loops = m_base_stall_loops.load(std::memory_order_relaxed);
    stats.admitted_count = m_base_admitted_count.load(std::memory_order_relaxed);
    return stats;
}

uint64_t Processer::GetContextSwapTimes()
{
#ifdef BBT_COROUTINE_PROFILE
    return m_co_swap_times.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

uint64_t Processer::GetSuspendCostTime()
{
#ifdef BBT_COROUTINE_PROFILE
    return m_suspend_cost_times.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

uint64_t Processer::GetStealSuccTimes()
{
#ifdef BBT_COROUTINE_PROFILE
    return m_steal_succ_times.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

uint64_t Processer::GetStealCount()
{
#ifdef BBT_COROUTINE_PROFILE
    return m_steal_count.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

uint64_t Processer::GetStallLoopCount()
{
#ifdef BBT_COROUTINE_PROFILE
    return m_stall_loop_count.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

size_t Processer::Steal(Processer::SPtr thief)
{

    /**
     * victim 已退役则其本地队列正被 drain；thief 正在退役则不得再收新任务。
     * 两者都通过 admission/lifecycle gate 判断，不依赖近似队长。
     */
    if (thief == nullptr)
        return 0;
    if (!m_admission_open.load(std::memory_order_acquire) || !_IsActive())
        return 0;
    if (!thief->_IsActive())
        return 0;

    Coroutine::Ptr item = nullptr;
    size_t steal_num = 0;
    size_t expect_size = 0;

    /**
     * 如果没有任务就返回
     */
    size_t size = GetExecutableNum();
    if (size <= 0)
        return steal_num;

    /**
     * 可变范围需要空闲 worker 及时分摊已有积压：连续短 Resume 会不断重置
     * 起点，沿用停顿阈值会让新增容量始终空闲。固定规模保留原策略；bounds
     * 在 Start 发布初始化前固定，运行期只读。双方 admission 门禁仍不变。
     */
    if (g_scheduler->m_min_num == g_scheduler->m_max_num) {
        const uint64_t prev_run = m_running_coroutine_begin.load();
        const auto already_run_time_us = bbt::core::clock::gettime_mono<bbt::core::clock::us>() - prev_run;
        if (already_run_time_us
            < static_cast<uint64_t>(g_bbt_coroutine_config->RuntimeSnapshot().processer_worksteal_timeout_ms) * 1000)
            return steal_num;
    }

    /**
     * 计算下需要偷多少个
     */
    const size_t min_steal_num = g_bbt_coroutine_config->RuntimeSnapshot().processer_steal_once_min_task_num;
    expect_size = min_steal_num > size / 2 ? min_steal_num : size / 2;

    /**
     * 复用源 worker 的在途门禁：退役可并发关闭 admission，但须等这批 steal
     * 的记账结束再排空退出，否则 reaper 可能先截取最终计数。
     */
    ++m_enqueue_inflight;
    if (!m_admission_open.load(std::memory_order_seq_cst)) {
        _ReleaseEnqueueSlot();
        return 0;
    }

    while (steal_num < expect_size) {
        auto* entity = m_coroutine_queue.TakeMigratable();
        if (entity == nullptr)
            break;
        item = entity->Task();
        const auto priority = static_cast<CoroutinePriority>(entity->Priority());

        /**
         * Take 已释放 victim 锁；目标接纳失败仍由当前线程保有 item。
         */
        /**
         * notify = false
         */
        if (!thief->_EnqueueAdmitted(priority, item, false)) {
            while (!g_scheduler->_EnqueueGlobal(priority, item))
                std::this_thread::yield();
            item = nullptr;
            break;
        }
        item = nullptr;
        ++steal_num;
    }

    if (steal_num != 0) {
        m_base_steal_out_count.fetch_add(steal_num, std::memory_order_relaxed);
        thief->m_base_steal_in_count.fetch_add(steal_num, std::memory_order_relaxed);
    }
    _ReleaseEnqueueSlot();

#ifdef BBT_COROUTINE_PROFILE
    g_bbt_profiler->OnEvent_StealSucc(steal_num);
    m_steal_count += steal_num;
#endif

    return steal_num;
}

void Processer::_DrainLocalToGlobal()
{

    /**
     * 关闭 admission 后先等所有在途 enqueue 收敛，再实际 dequeue；此后
     * 不可能再有人写入本地队列。近似队长不作排空证明。
     */
    _WaitEnqueueQuiescent();

    while (auto* entity = m_coroutine_queue.Take()) {
        auto* item = entity->Task();
        const auto priority = static_cast<CoroutinePriority>(entity->Priority());
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
        item->_StampDiagEnqueue();
#endif
        while (!g_scheduler->_EnqueueGlobal(priority, item))
            std::this_thread::yield();

        /**
         * item 及 entity 均已发布，不再访问。
         */
    }
}

bool Processer::_HasDriverOwnership()
{

    /**
     * Bound/Failed/Detaching 任一存在即占 slot；只有同代解绑真正清槽后
     * 才回到可退役候选集合。
     */
    std::lock_guard<std::mutex> lock(m_driver_slot_mutex);
    return m_driver_binding != nullptr;
}

std::shared_ptr<ProcesserDriverBinding> Processer::_GetDriverBinding()
{
    std::lock_guard<std::mutex> lock(m_driver_slot_mutex);
    return m_driver_binding;
}

void Processer::_DriverOnTick(ProcesserDriverPhase phase)
{
    auto binding = _GetDriverBinding();
    if (binding == nullptr)
        return;

    /**
     * terminal = false
     */
    DriverCallbackLease lease(binding, false);
    if (!lease.Acquired())
        return;

    ProcesserDriverResult ret = ProcesserDriverResult::Ok;
    try {
        ret = binding->m_driver->OnTick(phase);
    } catch (...) {
        _DriverFail(binding, ProcesserDriverFailure::Tick, std::current_exception());
        return;
    }

    /**
     * 明确返回 Failed 同样记录来源；exception 允许为空
     */
    if (ret == ProcesserDriverResult::Failed)
        _DriverFail(binding, ProcesserDriverFailure::Tick, nullptr);
}

void Processer::_DriverFail(
    const std::shared_ptr<ProcesserDriverBinding>& binding, ProcesserDriverFailure source, std::exception_ptr err)
{
    std::lock_guard<std::mutex> lock(binding->m_mutex);

    /**
     * Detaching 期间到达的故障照常记录，但不把状态回退为 Failed——
     * 解绑已在推进，归属不变。
     */
    if (binding->m_state == ProcesserDriverState::Detaching) {
        if (binding->m_failure == ProcesserDriverFailure::None) {
            binding->m_failure = source;
            binding->m_exception = err;
        }
        return;
    }
    if (binding->m_state != ProcesserDriverState::Bound)
        return;

    binding->m_state = ProcesserDriverState::Failed;
    binding->m_failure = source;
    binding->m_exception = err;
}

void Processer::_WakeDriver()
{

    /**
     * 通知锁内或批量唤醒期间只记录请求，最外层退出后再通知 driver；任务与 latch 已先行发布。
     */
    if (DriverWakeBatch::Defer())
        return;

    auto binding = _GetDriverBinding();
    if (binding == nullptr)
        return;

    /**
     * terminal = false
     */
    DriverCallbackLease lease(binding, false);
    if (!lease.Acquired())
        return;

    binding->m_driver->Wake();
}

ProcesserDriverStatus
Processer::_BindDriver(const std::shared_ptr<IProcesserDriver>& driver, ProcesserDriverToken& out_token)
{

    /**
     * 调用方（Scheduler::RegisterProcesserDriver）持有 lifecycle 互斥，与
     * 退役提交共用同一线性化点：绑定先到则该 P 被 pin，退役跳过；退役先到
     * 则该 P 已非 Active/已移出 active，返回 InvalidTarget 且 out_token 不变。
     */
    if (m_lifecycle.load(std::memory_order_acquire) != ProcesserLifecycleState::Active)
        return ProcesserDriverStatus::InvalidTarget;

    {
        std::lock_guard<std::mutex> lock(m_driver_slot_mutex);

        /**
         * 单槽：Bound/Failed/Detaching 都占归属，detached 后才让位
         */
        if (m_driver_binding != nullptr)
            return ProcesserDriverStatus::Occupied;

        if (m_driver_next_generation == UINT64_MAX)

            /**
             * 代次溢出拒绝，不重用
             */
            return ProcesserDriverStatus::InvalidDriver;
        const uint64_t gen = ++m_driver_next_generation;

        auto binding = std::make_shared<ProcesserDriverBinding>();
        binding->m_processer_id = m_id;
        binding->m_generation = gen;
        binding->m_driver = driver;
        m_driver_binding = binding;

        out_token.m_processer_id = m_id;
        out_token.m_generation = gen;
    }

    /**
     * 动态绑定打断旧 CV/Wait 的发布与 driver Wake 由调用方在退出
     * lifecycle/slot 锁后执行（_PublishRunnable/_WakeDriver）。
     */
    return ProcesserDriverStatus::Ok;
}

ProcesserDriverStatus Processer::_QueryDriver(ProcesserDriverSnapshot& out_snapshot)
{

    /**
     * 先在 binding 锁内拷局部快照，全部锁外再写给调用方——out 上次的
     * exception_ptr 赋值析构可能释放捕获了 driver/资源的对象，不得在
     * binding 锁内触发外部析构。
     */
    ProcesserDriverSnapshot tmp;
    auto binding = _GetDriverBinding();
    if (binding == nullptr) {

        /**
         * 成功查询空槽：Unbound 快照含本 P 身份、gen=0
         */
        tmp.m_state = ProcesserDriverState::Unbound;
        tmp.m_token.m_processer_id = m_id;
    } else {
        std::lock_guard<std::mutex> lock(binding->m_mutex);
        tmp.m_state = binding->m_state;
        tmp.m_token.m_processer_id = binding->m_processer_id;
        tmp.m_token.m_generation = binding->m_generation;
        tmp.m_failure = binding->m_failure;
        tmp.m_exception = binding->m_exception;
    }

    /**
     * 锁外写调用方对象（旧值在此析构）
     */
    out_snapshot = std::move(tmp);
    return ProcesserDriverStatus::Ok;
}

ProcesserDriverStatus Processer::_UnregisterDriver(uint64_t generation)
{
    std::shared_ptr<ProcesserDriverBinding> binding;
    {
        std::lock_guard<std::mutex> lock(m_driver_slot_mutex);
        binding = m_driver_binding;
    }

    /**
     * 精确同代校验：旧 token、伪造 token、并发重绑后的前代 token 一律
     * StaleToken，不能作为任何一代的解绑收据。
     */
    if (binding == nullptr || binding->m_generation != generation)
        return ProcesserDriverStatus::StaleToken;

    /**
     * 任何副作用前的自解绑检查：
     *  - 当前线程仍在 runtime 通知临界区（deferral depth>0）时终止 Wake
     *    会穿透 guard 在 runtime 锁内执行，拒绝；
     *  - 当前线程持有该代任一 lease（含外线程 Wake、嵌套 callback）时
     *    同步等待会等自己，拒绝。
     */
    if (DriverWakeDeferral::IsActive() || DriverCallbackLease::ThreadHolds(binding.get()))
        return ProcesserDriverStatus::SelfDetach;

    /**
     * leader/joiner：首个到达的控制线程在锁内完成 Detaching 并预留
     * 终止 lease；后到同代线程只等 detached（槽确已解除），不操作新槽。
     */
    bool leader = false;
    {
        std::lock_guard<std::mutex> lock(binding->m_mutex);
        if (!binding->m_terminal_wake_reserved) {
            binding->m_state = ProcesserDriverState::Detaching;
            binding->m_terminal_wake_reserved = true;
            ++binding->m_inflight;
            leader = true;
        }
    }

    if (!leader) {

        /**
         * joiner：等待 leader 完成整代解除。m_detached 只在槽已按
         * binding 身份清走后置位，返回 Ok 即该代归属已结束。
         */
        std::unique_lock<std::mutex> lock(binding->m_mutex);
        binding->m_cv.wait(lock, [&] { return binding->m_detached; });
        return ProcesserDriverStatus::Ok;
    }

    /**
     * 终止 Wake 在全部锁外执行：adopt 预留 lease 压入 TLS 栈，使 Wake
     * 回调内的嵌套同代 Unregister 被 SelfDetach 拒绝而非等待自身；
     * 它让已获取 lease 但尚未真正 Wait 的 driver 也能退出。
     */
    {
        DriverCallbackLease terminal_lease(binding, DriverCallbackLease::AdoptReservedTag{});
        binding->m_driver->Wake();

        /**
     * 析构：TLS pop + --inflight + notify
     */
    }

    /**
     * 等该代全部 lease（普通 Tick/Wait/Wake 与并发外调）自然归零
     */
    {
        std::unique_lock<std::mutex> lock(binding->m_mutex);
        binding->m_cv.wait(lock, [&] { return binding->m_inflight == 0; });
    }

    /**
     * 以 binding 身份清槽：只解除同代归属，不触重绑后的新槽。
     * 最后一个 driver 强引用不得在任何锁内析构。
     */
    {
        std::shared_ptr<ProcesserDriverBinding> released;
        {
            std::lock_guard<std::mutex> lock(m_driver_slot_mutex);
            if (m_driver_binding == binding) {
                released = std::move(m_driver_binding);
                m_driver_binding = nullptr;
            }
        }

        /**
         * 锁外释放（可能是最后一个 driver 强引用）
         */
        released.reset();
    }

    {
        std::lock_guard<std::mutex> lock(binding->m_mutex);
        binding->m_detached = true;
    }
    binding->m_cv.notify_all();

    /**
     * 动态解绑打断旧 CV/Wait：worker 回到无 driver 等待路径
     */
    _PublishRunnable();
    return ProcesserDriverStatus::Ok;
}

} // namespace bbt::co::detail
