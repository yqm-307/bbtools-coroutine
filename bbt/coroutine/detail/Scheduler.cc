/**
 * Scheduler 的实现：一次性启动、任务投递与全局队列、扩缩容串行入口、退役
 * worker 的有限回收。锁序与字段所有权见 Scheduler.hpp 的总表。
 */
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <unordered_set>
#include <vector>
#include <bbt/core/log/DebugPrint.hpp>
#include <bbt/core/clock/Clock.hpp>
#include <bbt/core/Attribute.hpp>
#include <bbt/coroutine/detail/Scheduler.hpp>
#include <bbt/coroutine/detail/ExternalContextDetail.hpp>
#include <bbt/coroutine/detail/Processer.hpp>
#include <bbt/coroutine/detail/CoPoller.hpp>
#include <bbt/coroutine/detail/DriverWakeDeferral.hpp>
#include <bbt/coroutine/detail/GlobalConfig.hpp>
#include <bbt/coroutine/detail/Profiler.hpp>
#include <bbt/coroutine/detail/LocalThread.hpp>
#include <bbt/coroutine/detail/StackPool.hpp>
#include <bbt/coroutine/detail/debug/DebugMgr.hpp>
#include <bbt/coroutine/stats/detail/BaseStatsCounters.hpp>

namespace bbt::co::detail {
namespace {
std::atomic<const Scheduler*> g_stats_scheduler{nullptr};

void AddWorkerCounters(WorkerStats& total, const WorkerStats& worker) noexcept
{
    total.scheduled_count += worker.scheduled_count;
    total.completed_count += worker.completed_count;
    total.suspended_count += worker.suspended_count;
    total.steal_in_count += worker.steal_in_count;
    total.steal_out_count += worker.steal_out_count;
    total.migrated_in_count += worker.migrated_in_count;
    total.global_pull_count += worker.global_pull_count;
    total.stall_loops += worker.stall_loops;
    total.admitted_count += worker.admitted_count;
}
} // namespace

Scheduler::UPtr& Scheduler::GetInstance()
{

    /**
     * 进程寿命（process-lifetime）策略：运行时实例与其依赖的 poller/config/
     * worker 一起活到进程结束，不在静态退出期析构。Stop 已删除，静态析构会
     * 直接销毁仍被 worker 线程使用的对象，因此这里故意让持有者泄漏——不是
     * detach 线程，也不依赖“退出时没人用”的假设（atexit 顺序不可依赖）。
     */
    static UPtr* _holder = [] {
        auto* holder = new UPtr(new Scheduler());
        g_stats_scheduler.store(holder->get(), std::memory_order_release);
        return holder;
    }();
    return *_holder;
}

const Scheduler* Scheduler::TryGetInstance() noexcept
{
    return g_stats_scheduler.load(std::memory_order_acquire);
}

/**
 * 构造不做任何初始化：初始数量与 min/max 由 Start 校验后经 _Init 传入，构造期没有不可逆副作用。
 */
Scheduler::Scheduler() = default;

/**
 * 进程寿命：本析构实际不会被调用（实例持有者泄漏）；保留默认实现，
 * 不得在这里恢复任何停机收口。
 */
Scheduler::~Scheduler() = default;

void Scheduler::_Init(const ProcesserScalingBounds& bounds)
{
    m_sche_thread = nullptr;
    m_regist_coroutine_count = 0;

    /**
     * Start 只成功一次；这些容器在 NotStarted/Starting 阶段是空的，clear
     * 只为防御“创建失败后重置状态再重试”的路径。
     */
    m_active_snapshot = std::make_shared<const ProcesserList>();
    m_processer_map.clear();
    m_workers.clear();

    m_min_num = bounds.m_min_num;
    m_max_num = bounds.m_max_num;
    m_target_num.store(bounds.m_initial_num, std::memory_order_release);
    m_scaling_mode.store(
        g_bbt_coroutine_config->RuntimeSnapshot().processer_auto_scale ? ProcesserScalingMode::Auto
                                                                       : ProcesserScalingMode::Manual,
        std::memory_order_release);

    m_scale_interval_ms = g_bbt_coroutine_config->RuntimeSnapshot().processer_scale_interval_ms;
    m_scale_up_samples = g_bbt_coroutine_config->RuntimeSnapshot().processer_scale_up_samples;
    m_scale_down_samples = g_bbt_coroutine_config->RuntimeSnapshot().processer_scale_down_samples;
    m_scale_step = g_bbt_coroutine_config->RuntimeSnapshot().processer_scale_step;
    m_scale_up_busy_percent = g_bbt_coroutine_config->RuntimeSnapshot().processer_scale_up_busy_percent;
    m_scale_down_busy_percent = g_bbt_coroutine_config->RuntimeSnapshot().processer_scale_down_busy_percent;
    m_scale_up_queue_watermark = g_bbt_coroutine_config->RuntimeSnapshot().processer_scale_up_queue_watermark;
    m_scale_down_queue_watermark = g_bbt_coroutine_config->RuntimeSnapshot().processer_scale_down_queue_watermark;

    m_scale_up_hits = 0;
    m_scale_down_hits = 0;
    m_last_auto_sample = std::chrono::steady_clock::now();
}

void Scheduler::_PublishInitialized()
{

    /**
     * “初始化完成”= worker 已创建并登记、poller/config 已就绪。
     * 标志必须在进入运行循环前发布：LOOP 模式（Start 不返回）下这是
     * 外部唯一能观察到初始化完成的时刻。m_start_state 停在 Starting
     * 即表示“已启动过”，重复 Start 由它拒绝。
     */
    m_initialized.store(true, std::memory_order_release);
}

namespace {

/**
 * 首投共同成功规则：准入判定与所有权移交同处调用方给定的队列锁内；返回接纳该
 * 协程的 worker 强引用，返回空表示未接纳、协程仍归调用方的 unique_ptr。放权后
 * 调用方不得再读协程，_WakeDriver 一律在锁外。
 */
template <typename Admit>
Processer::SPtr AdmitFirstSubmit(std::mutex& mutex, std::unique_ptr<Coroutine>& coroutine, Admit&& admit)
{
    std::lock_guard<std::mutex> lock(mutex);
    Processer::SPtr admitted = admit(coroutine.get());
    if (admitted != nullptr)
        coroutine.release();
    return admitted;
}

} // namespace

void Scheduler::RegistCoroutineTask(const CoroutineCallback& handle, const char* desc)
{

    /**
     * 默认入口转调显式重载：只在入口解析默认大小与保护配置，显式重载不改写配置
     */
    RegistCoroutineTask(g_bbt_coroutine_config->RuntimeSnapshot().stack_size, handle, desc);
}

void Scheduler::RegistCoroutineTask(size_t stack_size, const CoroutineCallback& handle, const char* desc)
{
    RegistCoroutineTask(
        StackRequest{stack_size, g_bbt_coroutine_config->RuntimeSnapshot().stack_protect}, handle, {}, desc);
}

void Scheduler::RegistCoroutineTask(
    StackRequest request, const CoroutineCallback& handle, const WaitOptions& wait, const char* desc)
{
    m_base_submitted_total.fetch_add(1, std::memory_order_relaxed);
    Processer::SPtr proc;
    try {
        /**
         * Acquire 可挂起，不能持 global/map/admission 锁。Context 完成前不发布任务；
         * live 先于入队记账，拒绝时由原 owner 的析构冲销，避免先完成再记入存量。
         */
        auto lease = g_bbt_stackpoll->Acquire(request, wait);
        std::unique_ptr<Coroutine> coroutine(Coroutine::Create(std::move(lease), handle, desc));
        coroutine->m_stats_scheduler = this;
        m_base_live_coroutines.fetch_add(1, std::memory_order_relaxed);

        proc = AdmitFirstSubmit(m_global_queue_mutex, coroutine, [&](Coroutine::Ptr co) {
#ifdef BBT_COROUTINE_STACK_TESTING
            if (s_test_fail_submit.exchange(false))
                return Processer::SPtr{};
#endif
            return _LoadBlance2Proc(CO_PRIORITY_NORMAL, co);
        });
        if (proc == nullptr)
            throw std::runtime_error("scheduler rejected coroutine task");
    } catch (...) {
        m_base_rejected_total.fetch_add(1, std::memory_order_relaxed);
        throw;
    }
    m_base_admitted_total.fetch_add(1, std::memory_order_relaxed);
    proc->_WakeDriver();
#ifdef BBT_COROUTINE_PROFILE
    g_bbt_profiler->OnEvent_RegistCoroutine();
#endif
}

#ifdef BBT_COROUTINE_STACK_TESTING
std::atomic_bool Scheduler::s_test_fail_submit{false};

void Scheduler::_TestFailNextSubmit() noexcept
{
    s_test_fail_submit.store(true);
}
#endif

void Scheduler::RegistCoroutineTaskOn(ProcesserId target, const CoroutineCallback& handle, const char* desc)
{
    RegistCoroutineTaskOn(target, g_bbt_coroutine_config->RuntimeSnapshot().stack_size, handle, desc);
}

void Scheduler::RegistCoroutineTaskOn(
    ProcesserId target, size_t stack_size, const CoroutineCallback& handle, const char* desc)
{
    m_base_submitted_total.fetch_add(1, std::memory_order_relaxed);
    Processer::SPtr admitted;
    try {
        if (!IsInitialized())
            throw std::logic_error{"Scheduler::RegistCoroutineTaskOn: runtime not initialized"};

        /**
         * 目标必须来自已登记 worker 表；GetLocalProcesser 惰性创建的未登记
         * P（如主线程）不在表内，直接拒绝，不做静默回退。
         */
        Processer::SPtr proc = _FindActiveProcesser(target);
        if (proc == nullptr)
            throw std::invalid_argument{"Scheduler::RegistCoroutineTaskOn: invalid target processer"};

        std::unique_ptr<Coroutine> coroutine(
            Coroutine::Create(stack_size, handle, g_bbt_coroutine_config->RuntimeSnapshot().stack_protect, desc));
        coroutine->m_stats_scheduler = this;
        m_base_live_coroutines.fetch_add(1, std::memory_order_relaxed);

        /**
         * 成功时转移 proc 的引用，由 admitted 持有到锁外 Wake；失败时原 owner 回滚 live。
         */
        admitted = AdmitFirstSubmit(m_global_queue_mutex, coroutine, [&](Coroutine::Ptr co) {
            return proc->AddCoroutineTask(CO_PRIORITY_NORMAL, co) ? std::move(proc) : nullptr;
        });
        if (admitted == nullptr)
            throw std::invalid_argument{"Scheduler::RegistCoroutineTaskOn: target processer is retiring"};
    } catch (...) {
        m_base_rejected_total.fetch_add(1, std::memory_order_relaxed);
        throw;
    }
    m_base_admitted_total.fetch_add(1, std::memory_order_relaxed);
    admitted->_WakeDriver();
#ifdef BBT_COROUTINE_PROFILE
    g_bbt_profiler->OnEvent_RegistCoroutine();
#endif
}

bool Scheduler::_SubmitExternalCoroutine(
    const ExternalTaskOptions& options, std::unique_ptr<Coroutine> coroutine, std::string& out_error)
{
    m_base_submitted_total.fetch_add(1, std::memory_order_relaxed);
    Processer::SPtr admitted;
    bool tracked_pin = false;
    try {
        if (!IsInitialized()) {
            out_error = "scheduler not initialized";
            m_base_rejected_total.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        coroutine->m_stats_scheduler = this;
        m_base_live_coroutines.fetch_add(1, std::memory_order_relaxed);

        if (options.placement == ExternalPlacement::FixedWorker) {
            const auto& token = options.worker_pin;
            std::lock_guard<std::mutex> lifecycle_lock(m_lifecycle_mutex);
            Processer::SPtr proc;
            {
                std::lock_guard<std::mutex> map_lock(m_processer_map_mutex);
                auto it = m_processer_map.find(token.worker_id);
                if (it != m_processer_map.end())
                    proc = it->second;
            }
            if (proc == nullptr) {
                out_error = "fixed target worker is not active";
                m_base_rejected_total.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            if (!ExternalPinValidateAndTrackTaskLocked(token)) {
                out_error = "invalid or released worker pin token";
                m_base_rejected_total.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            tracked_pin = true;
            coroutine->m_storage.external.runtime->admitted = true;
            admitted = AdmitFirstSubmit(m_global_queue_mutex, coroutine, [&](Coroutine::Ptr co) {
                return proc->AddCoroutineTask(CO_PRIORITY_NORMAL, co) ? std::move(proc) : nullptr;
            });
            if (admitted == nullptr) {
                coroutine->m_storage.external.runtime->admitted = false;
                ExternalPinUntrackTask(token.worker_id, token.generation);
                tracked_pin = false;
                out_error = "fixed target worker rejected admission";
                m_base_rejected_total.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        } else {
            coroutine->m_storage.external.runtime->admitted = true;
            admitted = AdmitFirstSubmit(m_global_queue_mutex, coroutine, [&](Coroutine::Ptr co) {
                return _LoadBlance2Proc(CO_PRIORITY_NORMAL, co);
            });
            if (admitted == nullptr) {
                coroutine->m_storage.external.runtime->admitted = false;
                out_error = "scheduler rejected external coroutine task";
                m_base_rejected_total.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }
    } catch (const std::exception& ex) {
        if (coroutine != nullptr && coroutine->m_storage.external.runtime != nullptr)
            coroutine->m_storage.external.runtime->admitted = false;
        if (tracked_pin)
            ExternalPinUntrackTask(options.worker_pin.worker_id, options.worker_pin.generation);
        out_error = ex.what();
        m_base_rejected_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    } catch (...) {
        if (coroutine != nullptr && coroutine->m_storage.external.runtime != nullptr)
            coroutine->m_storage.external.runtime->admitted = false;
        if (tracked_pin)
            ExternalPinUntrackTask(options.worker_pin.worker_id, options.worker_pin.generation);
        out_error = "unknown error admitting external coroutine";
        m_base_rejected_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    m_base_admitted_total.fetch_add(1, std::memory_order_relaxed);
    admitted->_WakeDriver();
#ifdef BBT_COROUTINE_PROFILE
    g_bbt_profiler->OnEvent_RegistCoroutine();
#endif
    return true;
}

std::vector<ProcesserId> Scheduler::GetWorkerProcesserIds()
{
    if (!IsInitialized())
        return {};

    std::shared_ptr<const ProcesserList> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_processer_map_mutex);
        snapshot = m_active_snapshot;
    }
    if (snapshot == nullptr)
        return {};

    std::vector<ProcesserId> ids;
    ids.reserve(snapshot->size());
    for (const auto& proc : *snapshot)
        if (proc != nullptr)
            ids.push_back(proc->GetId());
    return ids;
}

ProcesserDriverStatus Scheduler::RegisterProcesserDriver(
    ProcesserId target, std::shared_ptr<IProcesserDriver> driver, ProcesserDriverToken& out_token)
{
    if (!IsInitialized())
        return ProcesserDriverStatus::NotInitialized;
    if (driver == nullptr)
        return ProcesserDriverStatus::InvalidDriver;

    Processer::SPtr proc = nullptr;
    ProcesserDriverStatus status = ProcesserDriverStatus::InvalidTarget;
    {

        /**
         * lifecycle 互斥：绑定与退役提交共用同一线性化点。绑定先到则该 P
         * 被 pin（slot 非空），退役挑选跳过；退役先到则该 P 已移出 active，
         * 下面的查找失败并返回 InvalidTarget，out_token 不变。
         */
        std::lock_guard<std::mutex> lifecycle_lock(m_lifecycle_mutex);
        {
            std::lock_guard<std::mutex> lock(m_processer_map_mutex);
            auto it = m_processer_map.find(target);
            if (it != m_processer_map.end())
                proc = it->second;
        }
        if (proc != nullptr)
            status = proc->_BindDriver(driver, out_token);
    }

    /**
     * driver Wake 必须在退出 lifecycle/map/slot 全部锁之后执行
     */
    if (status == ProcesserDriverStatus::Ok) {
        proc->_PublishRunnable();
        proc->_WakeDriver();
    }
    return status;
}

ProcesserDriverStatus Scheduler::QueryProcesserDriver(ProcesserId target, ProcesserDriverSnapshot& out_snapshot)
{
    if (!IsInitialized())
        return ProcesserDriverStatus::NotInitialized;

    Processer::SPtr proc = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_processer_map_mutex);
        auto it = m_processer_map.find(target);
        if (it != m_processer_map.end())
            proc = it->second;
    }
    if (proc == nullptr)
        return ProcesserDriverStatus::InvalidTarget;

    return proc->_QueryDriver(out_snapshot);
}

ProcesserDriverStatus Scheduler::UnregisterProcesserDriver(const ProcesserDriverToken& token)
{
    if (!IsInitialized())
        return ProcesserDriverStatus::NotInitialized;

    /**
     * 在任何副作用前拒绝：目标 worker 线程自身、任何受管业务协程上下
     * 文——同步解绑要等 callback lease 归零，在这些上下文等待等于等
     * 自己。持该代 lease 的线程在 Processer 内部按同代身份再查一次。
     */
    if ((g_bbt_tls_helper->EnableUseCo() && g_bbt_tls_coroutine_co != nullptr) || IsInExternalExecutionDomain())
        return ProcesserDriverStatus::SelfDetach;
    auto local_proc = Processer::TryGetLocalProcesser();
    if (local_proc != nullptr && local_proc->GetId() == token.m_processer_id)
        return ProcesserDriverStatus::SelfDetach;

    Processer::SPtr proc = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_processer_map_mutex);
        auto it = m_processer_map.find(token.m_processer_id);
        if (it != m_processer_map.end())
            proc = it->second;
    }

    /**
     * 未知/过期目标一律 StaleToken：解绑只认精确同代身份，不是收据
     */
    if (proc == nullptr)
        return ProcesserDriverStatus::StaleToken;

    return proc->_UnregisterDriver(token.m_generation);
}

/**
 * -------------------------------------------------------------------------
 * 动态扩缩容控制/观察入口
 * ----------------------------------------------------------------------
 */
ProcesserResizeResult Scheduler::SetProcesserNum(size_t num)
{
    if (!IsInitialized())
        return ProcesserResizeResult::NotInitialized;
    if (num < m_min_num || num > m_max_num)
        return ProcesserResizeResult::InvalidTarget;

    std::vector<Processer::SPtr> notify;
    ProcesserResizeResult result;
    {
        std::unique_lock<std::mutex> lock(m_lifecycle_mutex);
        result = _ApplyTargetLocked(num, notify, lock);
        if (result == ProcesserResizeResult::Ok || result == ProcesserResizeResult::Pending) {

            /**
             * 合法手动请求（包括 same-target）一律切 Manual 并复位样本；
             * 拒绝路径保持 target/mode/样本不变。
             */
            m_scaling_mode.store(ProcesserScalingMode::Manual, std::memory_order_release);
            _ResetScalingSamplesLocked();
        }
    }

    for (auto& proc : notify)
        if (proc != nullptr)
            proc->_PublishRunnable();

    /**
     * 手动入口也有限推进 reaper；NO_LOOP 下不依赖隐藏调度线程。
     */
    _ReapRetiredWorkers();
    return result;
}

ProcesserResizeResult Scheduler::SetProcesserAutoScale(bool enable)
{
    if (!IsInitialized())
        return ProcesserResizeResult::NotInitialized;

    std::lock_guard<std::mutex> lock(m_lifecycle_mutex);
    m_scaling_mode.store(enable ? ProcesserScalingMode::Auto : ProcesserScalingMode::Manual, std::memory_order_release);
    _ResetScalingSamplesLocked();
    return ProcesserResizeResult::Ok;
}

size_t Scheduler::GetProcesserNum()
{
    if (!IsInitialized())
        return 0;
    return _ActiveCountLocked();
}

size_t Scheduler::GetProcesserTargetNum()
{
    return m_target_num.load(std::memory_order_acquire);
}

size_t Scheduler::GetProcesserRetiringNum()
{
    if (!IsInitialized())
        return 0;

    std::lock_guard<std::mutex> lock(m_processer_map_mutex);
    size_t count = 0;
    for (const auto& record : m_workers) {
        if (record->m_processer != nullptr
            && record->m_processer->m_lifecycle.load(std::memory_order_acquire) == ProcesserLifecycleState::Retiring)
            ++count;
    }
    return count;
}

size_t Scheduler::GetProcesserExitedUnjoinedNum()
{
    if (!IsInitialized())
        return 0;

    std::lock_guard<std::mutex> lock(m_processer_map_mutex);
    size_t count = 0;
    for (const auto& record : m_workers) {
        if (record->m_processer != nullptr
            && record->m_processer->m_lifecycle.load(std::memory_order_acquire) == ProcesserLifecycleState::Exited)
            ++count;
    }
    return count;
}

ProcesserScalingMode Scheduler::GetProcesserScalingMode()
{
    return m_scaling_mode.load(std::memory_order_acquire);
}

SchedulerStats Scheduler::GetBaseStats() const noexcept
{
    SchedulerStats stats;
    StampBaseStats(stats);
    stats.submitted_total = m_base_submitted_total.load(std::memory_order_relaxed);
    stats.admitted_total = m_base_admitted_total.load(std::memory_order_relaxed);
    stats.rejected_total = m_base_rejected_total.load(std::memory_order_relaxed);
    stats.live_coroutines = m_base_live_coroutines.load(std::memory_order_relaxed);
    stats.blocked_coroutines = m_base_blocked_coroutines.load(std::memory_order_relaxed);
    if (!IsInitialized())
        return stats;

    std::lock_guard<std::mutex> lock(m_processer_map_mutex);
    stats.active_workers = m_processer_map.size();
    stats.retired_workers_total = m_base_retired_workers_total.load(std::memory_order_relaxed);
    uint64_t global_ready = 0;
    for (const auto& lane : m_global_coroutine_queue)
        global_ready += lane.size_approx();
    stats.global_ready_queue_size = global_ready;
    stats.ready_coroutines = global_ready;
    try {
        stats.workers.reserve(m_processer_map.size());
    } catch (...) {
        stats.details_complete = false;
    }
    WorkerStats total = m_retired_worker_totals;
    for (const auto& record : m_workers) {
        const auto& proc = *record->m_processer;
        const auto worker = proc.SnapshotBaseStats();
        AddWorkerCounters(total, worker);
        stats.running_coroutines += worker.busy;
        stats.ready_coroutines += worker.ready_queue_size;
        if (proc._IsActive() && stats.details_complete)
            stats.workers.push_back(worker);
    }
    stats.scheduled_total = total.scheduled_count;
    stats.completed_total = total.completed_count;
    stats.suspended_total = total.suspended_count;
    stats.steal_in_total = total.steal_in_count;
    stats.steal_out_total = total.steal_out_count;
    stats.migrated_in_total = total.migrated_in_count;
    stats.global_pull_total = total.global_pull_count;
    stats.stall_loops = total.stall_loops;
    stats.worker_admitted_total = total.admitted_count;
    return stats;
}

Processer::SPtr Scheduler::_FindActiveProcesser(ProcesserId id)
{
    std::lock_guard<std::mutex> lock(m_processer_map_mutex);
    const auto it = m_processer_map.find(id);
    return it != m_processer_map.end() ? it->second : nullptr;
}

void Scheduler::_WakeProcesserDrivers(ProcesserId target)
{
    auto& self = *GetInstance();
    if (target != BBT_COROUTINE_INVALID_PROCESSER_ID) {
        if (auto processer = self._FindActiveProcesser(target))
            processer->_WakeDriver();
        return;
    }

    /**
     * active 快照持有稳定强引用；这里只补发 driver Wake，不重新发布任务/latch。
     * 退役 P 已移出 active，不会被本路径唤醒或写入。
     */
    std::shared_ptr<const ProcesserList> snapshot;
    {
        std::lock_guard<std::mutex> lock(self.m_processer_map_mutex);
        snapshot = self.m_active_snapshot;
    }
    if (snapshot == nullptr)
        return;

    for (const auto& proc : *snapshot)
        if (proc != nullptr)
            proc->_WakeDriver();
}

void Scheduler::RegistCoroutineTask(const CoroutineCallback& handle, bool& succ) noexcept
{
    try {
        RegistCoroutineTask(handle);
        succ = true;
    } catch (...) {
        succ = false;
        return;
    }
}

void Scheduler::RegistCoroutineTask(size_t stack_size, const CoroutineCallback& handle, bool& succ) noexcept
{
    try {
        RegistCoroutineTask(stack_size, handle);
        succ = true;
    } catch (...) {
        succ = false;
        return;
    }
}

void Scheduler::OnActiveCoroutine(CoroutinePriority priority, Coroutine::Ptr coroutine, ProcesserId wait_processer_id)
{
#ifdef BBT_COROUTINE_STRINGENT_DEBUG
    g_bbt_dbgmgr->Check_IsResumedCo(coroutine->GetId());
#endif
    AssertWithInfo(priority >= CO_PRIORITY_LOW && priority < CO_PRIORITY_COUNT, "invalid priority!");
    AssertWithInfo(coroutine != nullptr, "coroutine is nullptr!");

    /**
     * 固定归属任务只能回到其所属 Worker 的本地队列；严禁退回全局队列或落在其它线程。
     */
    auto local_processer = Processer::TryGetLocalProcesser();
    if (bbt_unlikely(coroutine->IsFixedWorker())) {
        const ProcesserId owner_id = coroutine->FixedWorkerId();
        if (local_processer != nullptr && local_processer->GetId() == owner_id) {
            if (!local_processer->_EnqueueAdmitted(priority, coroutine, false))
                std::terminate();
            return;
        }
        auto owner = _FindActiveProcesser(owner_id);
        if (owner == nullptr || !owner->_EnqueueAdmitted(priority, coroutine, true))
            std::terminate();
        if (!DriverWakeBatch::Defer(owner_id))
            owner->_WakeDriver();
        return;
    }

    /**
     * 当前 worker 的 admission 成功时就地入队，避免唤醒任务绕行 global；
     * notify=false 保持当前 worker 的通知语义，关闭 admission 仍回退 global。
     */
    if (local_processer != nullptr && local_processer->_EnqueueAdmitted(priority, coroutine, false))
        return;

    if (wait_processer_id != BBT_COROUTINE_INVALID_PROCESSER_ID
        && (local_processer == nullptr || local_processer->GetId() != wait_processer_id)) {
        auto target = _FindActiveProcesser(wait_processer_id);
        /**
         * 强引用只保护对象寿命。用原 admission 协议复查退役：成功入队则由
         * 目标执行或退役排空转交；失败时协程仍归本次完成路径，由 global 兜底。
         */
        if (target != nullptr && target->_EnqueueAdmitted(priority, coroutine, true)) {
            if (!DriverWakeBatch::Defer(wait_processer_id))
                target->_WakeDriver();
            return;
        }
    }

    /**
     * 唤醒已接纳的任务不能因一次队列扩容失败而失去所有权。
     */
    while (!_EnqueueGlobal(priority, coroutine))
        std::this_thread::yield();

    /**
     * 只广播当前 active 快照；退役 P 已移出 active，不再接收通知。
     * 不按 PROC_SUSPEND 过滤：运行→睡眠之间的通知必须由谓词记住。
     * driver Wake 若在 deferral 作用域内只记 pending，最外层 runtime 锁
     * 释放后补发。
     */
    std::shared_ptr<const ProcesserList> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_processer_map_mutex);
        snapshot = m_active_snapshot;
    }
    if (snapshot == nullptr)
        return;
    for (const auto& processer : *snapshot)
        if (processer != nullptr)
            processer->_NotifyRunnable();
}

void Scheduler::_FixTimingScan()
{

    /**
     * worker 无进展检测：调度线程独立于 worker，每拍扫描各 worker
     * 的锁存快照。阈值=0 时整段跳过（零开销）。
     */
    const size_t warn_ms = g_bbt_coroutine_config->RuntimeSnapshot().worker_stall_warn_ms;
    if (warn_ms == 0)
        return;

    std::shared_ptr<const ProcesserList> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_processer_map_mutex);
        snapshot = m_active_snapshot;
    }
    if (snapshot == nullptr)
        return;

    const uint64_t now_us = bbt::core::clock::gettime_mono<bbt::core::clock::us>();
    const uint64_t threshold_us = (uint64_t)warn_ms * 1000;

    std::vector<WorkerStallInfo> pending;
    for (const auto& proc : *snapshot) {
        if (proc == nullptr)
            continue;

        /**
         * 一致性快照：与写者共用 m_exec_mutex，临界区内整组复制，
         * 必然读到同一次 Resume 提交的完整载荷（互斥 happens-before）。
         */
        uint64_t begin_us;
        CoroutineId co_id;
        uint64_t backlog;
        char desc[sizeof(proc->m_exec_desc)];
        {
            std::lock_guard<std::mutex> lock(proc->m_exec_mutex);
            if (!proc->m_executing)

                /**
                 * worker 空闲/协程已让出，不算停顿
                 */
                continue;
            begin_us = proc->m_exec_begin_us;
            co_id = proc->m_exec_co_id;
            backlog = proc->m_exec_backlog;
            memcpy(desc, proc->m_exec_desc, sizeof(desc));
        }
        if (begin_us == 0)

            /**
             * 尚未发布过快照
             */
            continue;

        if (now_us < begin_us || now_us - begin_us < threshold_us)
            continue;

        if (proc->m_last_stall_report_begin == begin_us)

            /**
             * 同一停顿只报一次（协程仍在死循环中）
             */
            continue;
        proc->m_last_stall_report_begin = begin_us;

        WorkerStallInfo info;
        info.m_worker_id = proc->GetId();
        info.m_co_id = co_id;
        info.m_desc.assign(desc);
        info.m_running_us = now_us - begin_us;
        info.m_backlog = backlog;
        pending.push_back(std::move(info));
    }

    for (auto& info : pending) {
        if (g_bbt_coroutine_config->RuntimeSnapshot().worker_stall_callback) {
            try {
                g_bbt_coroutine_config->RuntimeSnapshot().worker_stall_callback(info);

                /**
             * 回调契约：不得抛出；抛出吞掉保调度线程
             */
            } catch (...) {
            }
        } else {

            /**
             * 无回调 = stderr 告警一行
             */
            fprintf(
                stderr,
                "[bbtco] worker stall: worker=%llu co=%llu desc='%s' running=%llums backlog=%llu\n",
                (unsigned long long)info.m_worker_id,
                (unsigned long long)info.m_co_id,
                info.m_desc.c_str(),
                (unsigned long long)(info.m_running_us / 1000),
                (unsigned long long)info.m_backlog);
        }
    }
}

void Scheduler::_OnUpdate()
{
    g_bbt_stackpoll->DrainAllocations();
#ifdef BBT_COROUTINE_PROFILE
    static auto prev_profile_timepoint = bbt::core::clock::now<>();
#endif
    bool actived = false;
    do {

        /**
         * 自动采样与 reaper 和 poller 解耦：poll 持续有事件时也要推进。
         * 两者都不在 runtime/driver/队列锁内 join 或调用外部回调。
         */
        _AutoScaleTick();
        _ReapRetiredWorkers();

#ifdef BBT_COROUTINE_PROFILE
        if (g_bbt_coroutine_config->RuntimeSnapshot().profile_printf_ms > 0
            && bbt::core::clock::is_expired<bbt::core::clock::ms>(
                (prev_profile_timepoint
                 + bbt::core::clock::ms(g_bbt_coroutine_config->RuntimeSnapshot().profile_printf_ms)))) {
            std::string info = "";
            g_bbt_profiler->ProfileInfo(info);
            bbt::core::log::DebugPrint(info.c_str());
            prev_profile_timepoint = bbt::core::clock::now<>();
        }
#endif

        /**
         * 只通过 EventLoop 门面驱动 FD/Timer/Wakeup，不直接调 epoll。
         * 只调 EventLoop 门面，不直连 epoll/ASIO。换 backend 不改这里。
         */
        actived = g_bbt_poller->PollOnce();
        _FixTimingScan();
        g_bbt_stackpoll->OnUpdate();
    } while (actived);
}

void Scheduler::_Run()
{

    /**
     * 调度循环：每轮 _OnUpdate 排空事件，再按真实时间维护扫描节拍；本线程不执行用户协程，
     * 也没有退出条件（进程寿命，无停机入口）。
     */
    m_begin_timestamp = bbt::core::clock::now<>();

    /**
     * 维护节拍用 steady_clock 绝对时刻，不看事件次数
     */
    auto next_scan_deadline = std::chrono::steady_clock::now();

#ifdef BBT_COROUTINE_PROFILE
    g_bbt_profiler->OnEvent_StartScheudler();
#endif

    /**
     * 进程寿命：调度循环不设退出条件——没有业务停机入口，退出即进程结束
     */
    for (;;) {
        _OnUpdate();

        const size_t interval_ms = g_bbt_coroutine_config->RuntimeSnapshot().scan_interval_ms;

        /**
         * interval==0 = 不停拍：立即进入下一轮，不等扫描节拍。
         */
        if (interval_ms == 0)
            continue;

        /**
         * 维护节拍只按真实时间推进：被事件提前唤醒时保留同一 deadline，不按
         * 唤醒次数把它推远——否则密集事件会让 AutoScale/Reaper/stall/StackPool
         * 的节拍无限延后。
         */
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_scan_deadline)
            next_scan_deadline = now + std::chrono::milliseconds(interval_ms);

        /**
         * 停拍期间不空等：有已注册事件时阻塞到「事件派发」或「扫描拍到期」先到先醒，没有事件时
         * 退化为 sleep_until(deadline)；派发过事件也回到 _OnUpdate 排空。
         */
        g_bbt_poller->PollOnceUntil(next_scan_deadline);
    }
}

void Scheduler::Start(SchedulerStartOpt opt)
{

    /**
     * 配置校验必须在任何不可逆副作用（Start 状态转移、线程、worker 登记）
     * 之前完成；失败时输出不变、无副作用，修正配置后可重试。
     */
    ProcesserScalingBounds bounds{};
    if (!g_bbt_coroutine_config->ResolveProcesserScalingBounds(bounds))
        throw std::invalid_argument{"Scheduler::Start: invalid processer scaling configuration"};

    /**
     * 兼容旧的直接 Start 调用：成功通过配置校验后完成配置冻结。
     */
    g_bbt_coroutine_config->FreezeRuntimeSetup();

    {

        /**
         * Start 一次性：状态检查与转移同锁，拒绝重复与并发 Start。
         * 不能用布尔字段代替同步——两个线程同时读到 false 会双双进入初始化。
         */
        std::lock_guard<std::mutex> lock(m_start_mutex);
        if (m_start_state != StartState::NotStarted)
            throw std::logic_error{"Scheduler::Start: runtime already started"};
        m_start_state = StartState::Starting;
    }

    try {
        _InitGlobalUniqInstance();
        _Init(bounds);
    } catch (...) {
        std::lock_guard<std::mutex> lock(m_start_mutex);
        m_start_state = StartState::NotStarted;
        throw;
    }

    switch (opt) {

    case SCHE_START_OPT_SCHE_THREAD: {
        Assert(m_sche_thread == nullptr);
        bbt::core::thread::CountDownLatch wg{1};
        std::shared_ptr<std::atomic_bool> created;
        const size_t initial_num = bounds.m_initial_num;
        try {
            created = std::make_shared<std::atomic_bool>(false);
            m_sche_thread = new std::thread([this, &wg, created, initial_num]() {
                const bool ok = _CreateProcessers(initial_num);
                created->store(ok, std::memory_order_release);

                /**
                 * 初始化标志先于运行循环发布；latch 放行表示 Start 即将返回
                 */
                if (ok)
                    _PublishInitialized();
                wg.Down();
                if (ok)
                    _Run();
            });
        } catch (...) {
            std::lock_guard<std::mutex> lock(m_start_mutex);
            m_start_state = StartState::NotStarted;
            throw;
        }
        wg.Wait();

        if (!created->load(std::memory_order_acquire)) {
            if (m_sche_thread->joinable())
                m_sche_thread->join();
            delete m_sche_thread;
            m_sche_thread = nullptr;
            {
                std::lock_guard<std::mutex> lock(m_start_mutex);
                m_start_state = StartState::NotStarted;
            }
            throw std::runtime_error{"Scheduler::Start: failed to create processers"};
        }
        break;
    }

    case SCHE_START_OPT_SCHE_NO_LOOP:
        if (!_CreateProcessers(bounds.m_initial_num)) {
            {
                std::lock_guard<std::mutex> lock(m_start_mutex);
                m_start_state = StartState::NotStarted;
            }
            throw std::runtime_error{"Scheduler::Start: failed to create processers"};
        }
        _PublishInitialized();
        break;

    case SCHE_START_OPT_SCHE_LOOP:
        if (!_CreateProcessers(bounds.m_initial_num)) {
            {
                std::lock_guard<std::mutex> lock(m_start_mutex);
                m_start_state = StartState::NotStarted;
            }
            throw std::runtime_error{"Scheduler::Start: failed to create processers"};
        }
        _PublishInitialized();
        _Run();
        break;

    default:
        break;
    };
}

void Scheduler::LoopOnce()
{

    /**
     * 已有 S 线程时不允许手动驱动：断言失败。
     */
    AssertWithInfo(m_sche_thread == nullptr, "the sche-thread has been started!");

    _OnUpdate();
}

size_t Scheduler::GetCoroutineFromGlobal(CoroutinePriority priority, size_t size, Processer& owner)
{
    size_t count = 0;
    Coroutine::Ptr item = nullptr;
    while (count < size && m_global_coroutine_queue[priority].try_dequeue(item)) {
        owner.m_base_global_pull_count.fetch_add(1, std::memory_order_relaxed);

        /**
         * notify = false
         */
        if (!owner._EnqueueAdmitted(priority, item, false)) {

            /**
             * 睡前复查可能持 run_cond，不能嵌套 global mutex；底层队列自身支持 MPMC。
             * 未发布前保有任务，归还成功才结束，不把 retired P 当临时收件箱。
             */
            while (!m_global_coroutine_queue[priority].enqueue(item))
                std::this_thread::yield();
            break;
        }
        item = nullptr;
        ++count;
    }
    return count;
}

bool Scheduler::_CreateProcessers(size_t initial_num)
{

    /**
     * 初始批次走与扩容相同的 prepare/commit；失败返回 false，m_target_num 不变。
     */
    std::unique_lock<std::mutex> lock(m_lifecycle_mutex);
    std::vector<Processer::SPtr> created;
    if (!_PrepareExpansionLocked(initial_num, created, lock))
        return false;

    m_target_num.store(initial_num, std::memory_order_release);
    return true;
}

void Scheduler::_WorkerMain(WorkerRecordSPtr record, std::shared_ptr<BatchStartGate> gate)
{
    bool ready = true;
    try {

        /**
         * 在发布批次前安装 TLS 和线程退出收据；注册本身也可能分配失败。
         * future 只在包括用户 TLS 析构在内的线程退出阶段才就绪，不能用
         * Processer::Exited 提前证明 join 不会阻塞事件驱动线程。
         */
        record->m_exit_promise.set_value_at_thread_exit();
        g_bbt_tls_helper->SetEnableUseCo(true);
        Processer::_InstallLocalProcesser(record->m_processer);
    } catch (...) {
        ready = false;
    }
    {
        std::unique_lock<std::mutex> lock(gate->m_mutex);
        ++gate->m_ready_num;
        gate->m_failed = gate->m_failed || !ready;
        gate->m_cv.notify_all();
        if (!ready)
            return;
        gate->m_cv.wait(lock, [&] { return gate->m_started || gate->m_cancel; });
        if (gate->m_cancel)
            return;
    }

    /**
     * 新线程的 TLS 必须指向 prepare 阶段创建、commit 阶段已登记的同一个 P；
     * 不能在这里惰性创建第二个 P，否则 registry/Profiler 会出现孤儿。
     */
    record->m_processer->_Run();
}

void Scheduler::_CancelBatch(std::shared_ptr<BatchStartGate>& gate, std::vector<WorkerRecordSPtr>& records)
{
    {
        std::lock_guard<std::mutex> lock(gate->m_mutex);
        gate->m_cancel = true;
    }
    gate->m_cv.notify_all();

    for (auto& record : records) {
        if (record == nullptr || record->m_thread == nullptr)
            continue;
        if (record->m_thread->joinable()) {
            try {
                record->m_thread->join();

                /**
             * 未公开批次：join 失败也不改变旧 active/target
             */
            } catch (...) {
            }
        }
        delete record->m_thread;
        record->m_thread = nullptr;
        record->m_processer.reset();
    }
    records.clear();
}

bool Scheduler::_PrepareExpansionLocked(
    size_t need, std::vector<Processer::SPtr>& out_new, std::unique_lock<std::mutex>& lifecycle_lock)
{
    if (need == 0)
        return true;

    std::shared_ptr<BatchStartGate> gate;
    std::vector<WorkerRecordSPtr> records;

    /**
     * 准备阶段：只创建 P/线程并让线程停在 gate 前。任何失败只撤销本批，
     * 不触碰旧 active/target/mode；线程尚未登记，不会接收用户任务。
     */
    try {
        gate = std::make_shared<BatchStartGate>();
        records.reserve(need);
        out_new.reserve(need);
        for (size_t i = 0; i < need; ++i) {
            auto proc = Processer::Create();
            proc->_Init();
            proc->m_lifecycle.store(ProcesserLifecycleState::Preparing, std::memory_order_release);
            proc->m_admission_open.store(false, std::memory_order_release);

            auto record = std::make_shared<WorkerRecord>();
            record->m_processer = proc;
            record->m_thread = new std::thread([this, record, gate]() { _WorkerMain(record, gate); });

            records.push_back(record);
            out_new.push_back(proc);
        }
        {
            std::unique_lock<std::mutex> lock(gate->m_mutex);
            gate->m_cv.wait(lock, [&] { return gate->m_ready_num == need; });
            if (gate->m_failed)
                throw std::runtime_error("processer thread initialization failed");
        }

        /**
         * 提交前所有线程已完成可失败的初始化；以下分配仍属准备阶段。
         * swap/append/激活开始后不再分配，不公开半批 worker。
         */
        std::lock_guard<std::mutex> lock(m_processer_map_mutex);
        auto new_map = m_processer_map;
        ProcesserList new_vec = *m_active_snapshot;
        new_vec.reserve(new_vec.size() + need);
        for (auto& record : records) {
            new_map.emplace(record->m_processer->GetId(), record->m_processer);
            new_vec.push_back(record->m_processer);
        }
        auto new_snapshot = std::make_shared<const ProcesserList>(std::move(new_vec));
        m_workers.reserve(m_workers.size() + need);

#ifdef BBT_COROUTINE_PROFILE

        /**
         * 诊断 registry 也属于准备阶段：任一分配失败撤销未公开批次。
         * 同时持有两份 registry 锁后整体 swap，读者看不到漏登的半批。
         */
        auto& profiler = *g_bbt_profiler;
        std::unique_lock<std::mutex> profile_lock(profiler.m_processer_map_mutex);
        auto new_profile_map = profiler.m_processer_map;
        for (const auto& record : records)
            new_profile_map.emplace(record->m_processer->GetId(), record->m_processer);
#endif
        m_processer_map.swap(new_map);
        m_active_snapshot = new_snapshot;
#ifdef BBT_COROUTINE_PROFILE
        profiler.m_processer_map.swap(new_profile_map);
#endif
        for (auto& record : records)
            m_workers.push_back(record);
        for (auto& record : records)
            record->m_processer->_Activate();
    } catch (...) {

        /**
         * 失败批次不在 active 中。取消/join 时释放 lifecycle，避免锁内
         * 运行线程退出/TLS 清理；失败请求本身不修改当前目标或模式。
         */
        if (gate != nullptr) {
            lifecycle_lock.unlock();
            _CancelBatch(gate, records);
            lifecycle_lock.lock();
        }
        out_new.clear();
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(gate->m_mutex);
        gate->m_started = true;
    }
    gate->m_cv.notify_all();
    return true;
}

ProcesserResizeResult
Scheduler::_CommitShrinkLocked(size_t need, size_t target, std::vector<Processer::SPtr>& out_notify)
{

    /**
     * 缩容提交：先挑候选（Active 且无 driver 归属），构造好新 map/snapshot 再一次性
     * 提交。DriverBound/SelfRetire/Busy 三个拒绝码都在改动 map/snapshot/target 之前返回。
     */
    Processer::SPtr self = Processer::TryGetLocalProcesser();
    const ProcesserId self_id = self != nullptr ? self->GetId() : BBT_COROUTINE_INVALID_PROCESSER_ID;

    std::lock_guard<std::mutex> lock(m_processer_map_mutex);
    const ProcesserList& active = *m_active_snapshot;

    /**
     * 候选必须 active 且没有 Bound/Failed/Detaching 的 driver 归属，也没有外部归属绑定；
     * 先按 driver 归属判定 DriverBound（不把驱动拒绝误报为外部绑定），再排除外部绑定，
     * 仅因外部绑定不足时返回既有 Busy 并记录 ExternalPin 受限原因。
     */
    std::vector<Processer::SPtr> no_driver_candidates;
    std::vector<Processer::SPtr> candidates;
    std::vector<Processer::SPtr> selected;
    try {
        no_driver_candidates.reserve(active.size());
        candidates.reserve(active.size());
        for (const auto& proc : active) {
            if (proc == nullptr)
                continue;
            if (proc->m_lifecycle.load(std::memory_order_acquire) != ProcesserLifecycleState::Active)
                continue;
            if (proc->_HasDriverOwnership())
                continue;
            no_driver_candidates.push_back(proc);
            if (ExternalPinHasWorkerPinnedLocked(proc->GetId()))
                continue;
            candidates.push_back(proc);
        }

        if (no_driver_candidates.size() < need) {
            ExternalPinSetLastShrinkRestriction(ExternalShrinkRestriction::DriverBound);
            return ProcesserResizeResult::DriverBound;
        }

        if (candidates.size() < need) {
            ExternalPinSetLastShrinkRestriction(ExternalShrinkRestriction::ExternalPin);
            return ProcesserResizeResult::Busy;
        }

        /**
         * worker 上下文调用时，若必须退役自身，返回 SelfRetire 且无副作用；
         * 其余候选足够时仍允许本次缩容。
         */
        selected.reserve(need);
        for (const auto& proc : candidates) {
            if (selected.size() >= need)
                break;
            if (proc->GetId() == self_id)
                continue;
            selected.push_back(proc);
        }
        if (selected.size() < need) {
            ExternalPinSetLastShrinkRestriction(ExternalShrinkRestriction::SelfRetire);
            return ProcesserResizeResult::SelfRetire;
        }

        if (_CountOutstandingRetireLocked() + need > kMaxOutstandingRetire) {
            ExternalPinSetLastShrinkRestriction(ExternalShrinkRestriction::RetireLimit);
            return ProcesserResizeResult::Busy;
        }
        ExternalPinSetLastShrinkRestriction(ExternalShrinkRestriction::None);

        /**
         * 先构造新 map/snapshot（仍可抛），再一次性提交；失败无副作用。
         */
        std::unordered_set<ProcesserId> selected_ids;
        selected_ids.reserve(need);
        for (const auto& proc : selected)
            selected_ids.insert(proc->GetId());

        auto new_map = m_processer_map;
        ProcesserList new_vec;
        new_vec.reserve(active.size() - need);
        for (const auto& proc : active) {
            if (selected_ids.count(proc->GetId()) == 0)
                new_vec.push_back(proc);
        }
        auto new_snapshot = std::make_shared<const ProcesserList>(std::move(new_vec));

        for (auto& proc : selected) {
            new_map.erase(proc->GetId());
            proc->_BeginRetire();
        }
        m_processer_map.swap(new_map);
        m_active_snapshot = new_snapshot;
        m_target_num.store(target, std::memory_order_release);
    } catch (...) {
        return ProcesserResizeResult::Busy;
    }

    out_notify = std::move(selected);
    return ProcesserResizeResult::Pending;
}

ProcesserResizeResult Scheduler::_ApplyTargetLocked(
    size_t target, std::vector<Processer::SPtr>& out_notify, std::unique_lock<std::mutex>& lifecycle_lock)
{

    /**
     * 手动与自动共用的目标提交点，调用方持 m_lifecycle_mutex。扩：prepare+commit，失败返回
     * CreateFailed 且无副作用；缩：Pending 表示目标已提交、物理回收交给 reaper。
     */
    const size_t active = _ActiveCountLocked();

    if (target > active) {
        const size_t need = target - active;
        if (!_PrepareExpansionLocked(need, out_notify, lifecycle_lock))
            return ProcesserResizeResult::CreateFailed;
        m_target_num.store(target, std::memory_order_release);
        return ProcesserResizeResult::Ok;
    }

    if (target < active)
        return _CommitShrinkLocked(active - target, target, out_notify);

    m_target_num.store(target, std::memory_order_release);
    return ProcesserResizeResult::Ok;
}

size_t Scheduler::_ActiveCountLocked()
{
    std::lock_guard<std::mutex> lock(m_processer_map_mutex);
    return m_active_snapshot != nullptr ? m_active_snapshot->size() : 0;
}

size_t Scheduler::_CountOutstandingRetireLocked()
{
    size_t count = 0;
    for (const auto& record : m_workers) {
        if (record->m_processer == nullptr)
            continue;
        const auto state = record->m_processer->m_lifecycle.load(std::memory_order_acquire);
        if (state == ProcesserLifecycleState::Retiring || state == ProcesserLifecycleState::Exited)
            ++count;
    }
    return count;
}

void Scheduler::_ResetScalingSamplesLocked()
{
    m_scale_up_hits = 0;
    m_scale_down_hits = 0;
    m_last_auto_sample = std::chrono::steady_clock::now();
}

namespace {

/**
 * 连续命中计数：命中 +1 并封顶在 samples；没命中立即清零。
 */
void AdvanceHits(size_t& hits, bool hit, size_t samples)
{
    if (!hit) {
        hits = 0;
        return;
    }
    if (hits < samples)
        ++hits;
}

} // namespace

void Scheduler::_AutoScaleTick()
{

    /**
     * 自动伸缩的一拍：把最近的负载折成"该扩 / 该缩"信号，信号连续命中足够多拍后才调整
     * 目标 worker 数（m_target_num）。由 _OnUpdate 每轮调用（调度线程，或 NO_LOOP 下的 LoopOnce）。
     *
     *   1. 门禁  未初始化、不是 Auto 模式、未到采样间隔：直接返回，不动任何状态
     *   2. 采样  读全局 + 各 active worker 的待运行协程数，以及 worker 忙碌占比
     *   3. 累计  扩 / 缩条件各自记录"连续命中了几拍"
     *   4. 决策  连续命中达到 m_scale_*_samples 才调目标；每拍至多调一批，扩容优先
     *   5. 唤醒  调整产生的 worker 通知，在退出全部锁之后才发布
     *
     * 控制权：目标数只在 m_lifecycle_mutex 下改。手动入口（SetProcesserNum / SetProcesserAutoScale）
     * 持同一把锁，所以本拍和手动请求互斥：手动请求先到，本拍持锁复查时发现已是 Manual 就放弃。
     *
     * 为什么要"连续命中"而不是单拍判定：避免负载抖动带来来回伸缩。例：队列水位一拍内冲高又回落，
     * 单拍触发会先扩出线程、下一拍又缩回去；要求连续 m_scale_up_samples 拍都偏高才扩，这种尖峰不会生效。
     */

    /**
     * 1. 门禁（无锁快速路径）：不满足就不取锁
     */
    if (!IsInitialized() || m_scaling_mode.load(std::memory_order_acquire) != ProcesserScalingMode::Auto)
        return;

    std::vector<Processer::SPtr> notify;
    {
        std::unique_lock<std::mutex> lock(m_lifecycle_mutex);
        if (!_ClaimAutoSampleLocked())
            return;

        /**
         * 2. 采样
         */
        ScalingLoad load;
        if (!_SampleScalingLoadLocked(load))
            return;

        /**
         * 3. 累计 + 4. 决策
         */
        _AccumulateScalingHitsLocked(load);
        _ApplyScalingDecisionLocked(notify, lock);
    }

    /**
     * 5. 唤醒：notify 里是本拍新建 / 被通知的 worker，所有权从 _ApplyTargetLocked 交给本函数，
     * 持有 SPtr 期间 worker 对象不会被回收。必须在退出 lifecycle / map 锁之后发布（_ApplyTargetLocked
     * 的契约）：被唤醒的 worker 没有本地任务时会走 TryWorkSteal，要取 m_processer_map_mutex，
     * 在锁内唤醒只会让它一醒就撞上我们手里的锁。
     */
    for (auto& proc : notify)
        if (proc != nullptr)
            proc->_PublishRunnable();
}

bool Scheduler::_ClaimAutoSampleLocked()
{

    /**
     * 抢占本拍的采样名额：仍是 Auto 且距上次采样已满 m_scale_interval_ms 才返回 true，
     * 并把现在记为新的采样起点。返回 false 只表示"这拍不用采样"，不是错误。
     *
     * 持锁复查 Auto 是必须的：门禁那次读是无锁的，之后手动入口可能已经切到 Manual；
     * 不复查的话，本拍会在手动请求之后又改一次目标数，把用户刚设的数量覆盖掉。
     * 名额一旦占用就算本拍已采样，即使后面发现没有 worker 可采，也要等下一个间隔。
     */
    if (m_scaling_mode.load(std::memory_order_acquire) != ProcesserScalingMode::Auto)
        return false;

    const auto now = std::chrono::steady_clock::now();
    if (now - m_last_auto_sample < std::chrono::milliseconds(m_scale_interval_ms))
        return false;

    m_last_auto_sample = now;
    return true;
}

bool Scheduler::_SampleScalingLoadLocked(ScalingLoad& out_load)
{

    /**
     * 读一次负载：待运行协程数 = 全局队列 + 各 active worker 的本地队列，忙碌占比 = 忙碌 / active。
     * 读数都是近似值（size_approx、无同步的 busy 标志），只用来决定"要不要调目标"，
     * 不能当作"队列已空""协程已移交"或"worker 可以安全退役"的证据。
     * 例：queue_total 为 0 只会让缩容命中数 +1；能否真正退役仍由 _ApplyTargetLocked 判定，
     * 它可能因 driver 绑定、退役未收口等原因返回 DriverBound / Busy，目标数不变。
     */

    /**
     * 拷贝一份不可变 active 快照后立刻释放 map 锁，之后只读这份拷贝：
     * 扩缩容提交会整体替换 m_active_snapshot，不会改动我们手里这份旧列表。
     */
    std::shared_ptr<const ProcesserList> snapshot;
    {
        std::lock_guard<std::mutex> map_lock(m_processer_map_mutex);
        snapshot = m_active_snapshot;
    }
    if (snapshot == nullptr || snapshot->empty())
        return false;

    uint64_t queue_total = 0;
    for (auto& queue : m_global_coroutine_queue)
        queue_total += static_cast<uint64_t>(queue.size_approx());

    size_t busy = 0;
    for (const auto& proc : *snapshot) {
        if (proc == nullptr)
            continue;
        queue_total += static_cast<uint64_t>(proc->GetExecutableNum());
        if (proc->m_busy.load(std::memory_order_acquire))
            ++busy;
    }

    out_load.m_queue_total = queue_total;
    out_load.m_busy_percent = static_cast<size_t>((static_cast<uint64_t>(busy) * 100) / snapshot->size());
    return true;
}

void Scheduler::_AccumulateScalingHitsLocked(const ScalingLoad& load)
{

    /**
     * 把本拍负载折成两个"连续命中拍数"（m_scale_up_hits / m_scale_down_hits）：
     *   扩容命中：队列水位到达上限水位，或忙碌占比到达上限占比（任一即可）
     *   缩容命中：队列水位不高于下限水位，且忙碌占比不高于下限占比（必须同时）
     * 即有任一压力迹象就可以扩，必须队列和 worker 都空闲才缩。
     */
    const bool up_hit =
        load.m_queue_total >= m_scale_up_queue_watermark || load.m_busy_percent >= m_scale_up_busy_percent;
    const bool down_hit =
        load.m_queue_total <= m_scale_down_queue_watermark && load.m_busy_percent <= m_scale_down_busy_percent;

    AdvanceHits(m_scale_up_hits, up_hit, m_scale_up_samples);
    AdvanceHits(m_scale_down_hits, down_hit, m_scale_down_samples);
}

void Scheduler::_ApplyScalingDecisionLocked(
    std::vector<Processer::SPtr>& out_notify, std::unique_lock<std::mutex>& lifecycle_lock)
{

    /**
     * 连续命中拍数够了才动目标数。扩缩阈值相等的配置下两个方向可能同拍都够，此时只扩不缩；
     * 每拍至多调一批。
     */
    if (m_scale_up_hits >= m_scale_up_samples)
        _ScaleUpOneStepLocked(out_notify, lifecycle_lock);
    else if (m_scale_down_hits >= m_scale_down_samples)
        _ScaleDownOneStepLocked(out_notify, lifecycle_lock);
}

void Scheduler::_ScaleUpOneStepLocked(
    std::vector<Processer::SPtr>& out_notify, std::unique_lock<std::mutex>& lifecycle_lock)
{

    /**
     * 扩容一批：目标数 + m_scale_step，封顶 m_max_num。
     * 目标数能否生效由 _ApplyTargetLocked 决定（新批次创建失败时返回 CreateFailed，
     * 旧 active / target / mode 都不变）。只有 Ok 才算决策兑现，两个方向的累计一起清零；
     * 否则只清本方向，要重新连续命中 m_scale_up_samples 拍才会再次尝试，不会每拍重试同一个失败。
     * 新建 worker 经 out_notify 交回，由 _AutoScaleTick 在退出全部锁后发布 runnable。
     */
    const size_t target = m_target_num.load(std::memory_order_acquire);
    if (target >= m_max_num) {

        /**
         * 已在上限，扩容信号作废
         */
        m_scale_up_hits = 0;
        return;
    }

    const size_t remain = m_max_num - target;
    const size_t next = m_scale_step >= remain ? m_max_num : target + m_scale_step;
    const auto result = _ApplyTargetLocked(next, out_notify, lifecycle_lock);
    if (result == ProcesserResizeResult::Ok) {
        m_scale_up_hits = 0;
        m_scale_down_hits = 0;
    } else {
        m_scale_up_hits = 0;
    }
}

void Scheduler::_ScaleDownOneStepLocked(
    std::vector<Processer::SPtr>& out_notify, std::unique_lock<std::mutex>& lifecycle_lock)
{

    /**
     * 缩容一批：目标数 - m_scale_step，封底 m_min_num。
     * Ok 和 Pending 都算决策兑现（目标已提交，Pending 只是退役 worker 的物理回收还在推进，
     * 由 reaper 继续收口），两个方向的累计一起清零。
     */
    const size_t target = m_target_num.load(std::memory_order_acquire);
    if (target <= m_min_num) {

        /**
         * 已在下限，缩容信号作废
         */
        m_scale_down_hits = 0;
        return;
    }

    const size_t remain = target - m_min_num;
    const size_t next = m_scale_step >= remain ? m_min_num : target - m_scale_step;
    const auto result = _ApplyTargetLocked(next, out_notify, lifecycle_lock);
    if (result == ProcesserResizeResult::Ok || result == ProcesserResizeResult::Pending) {
        m_scale_up_hits = 0;
        m_scale_down_hits = 0;
    } else {

        /**
         * DriverBound / Busy / SelfRetire / CreateFailed：目标不变，
         * 复位本方向，等下一轮重新累计。
         */
        m_scale_down_hits = 0;
    }
}

void Scheduler::_ReapRetiredWorkers()
{
    if (!IsInitialized())
        return;

    /**
     * 一次只认领一个已完成 TLS 析构的线程，无临时 vector 分配：OOM 不会
     * 留下“已认领但没有收据”的记录。Exited 仍是未 join 的可观察状态；
     * 退出 future 未就绪时跳过，不能阻塞 S/LoopOnce 等待用户 TLS。
     */
    for (size_t reaped = 0; reaped < kMaxReapPerTick; ++reaped) {
        WorkerRecordSPtr claimed;
        {
            std::lock_guard<std::mutex> lock(m_processer_map_mutex);
            for (const auto& record : m_workers) {
                if (record->m_claimed.load(std::memory_order_acquire)
                    || record->m_processer->m_lifecycle.load(std::memory_order_acquire)
                           != ProcesserLifecycleState::Exited
                    || record->m_thread_exited.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                    continue;
                record->m_claimed.store(true, std::memory_order_release);
                claimed = record;
                break;
            }
        }
        if (claimed == nullptr)
            return;

        try {
            if (claimed->m_thread->joinable())
                claimed->m_thread->join();
        } catch (...) {
            claimed->m_claimed.store(false, std::memory_order_release);
            return;
        }
#ifdef BBT_COROUTINE_PROFILE
        g_bbt_profiler->OnEvent_StopPorcesser(claimed->m_processer);
#endif
        delete claimed->m_thread;
        claimed->m_thread = nullptr;
        claimed->m_processer->_MarkJoined();
        {
            std::lock_guard<std::mutex> lock(m_processer_map_mutex);
            for (auto it = m_workers.begin(); it != m_workers.end(); ++it) {
                if (it->get() == claimed.get()) {
                    AddWorkerCounters(m_retired_worker_totals, claimed->m_processer->SnapshotBaseStats());
                    m_base_retired_workers_total.fetch_add(1, std::memory_order_relaxed);
                    m_workers.erase(it);
                    break;
                }
            }
        }

        /**
         * 最后一个 Processer 强引用在全部锁外释放。
         */
        claimed->m_processer.reset();
    }
}

void Scheduler::_WakeActiveWorkers()
{
    std::shared_ptr<const ProcesserList> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_processer_map_mutex);
        snapshot = m_active_snapshot;
    }
    if (snapshot == nullptr)
        return;

    for (const auto& proc : *snapshot)
        if (proc != nullptr)
            proc->_NotifyRunnable();
}

bool Scheduler::_EnqueueGlobal(CoroutinePriority priority, Coroutine::Ptr coroutine)
{
    if (coroutine == nullptr)
        return false;
    std::lock_guard<std::mutex> lock(m_global_queue_mutex);
    return m_global_coroutine_queue[priority].enqueue(coroutine);
}

Processer::SPtr Scheduler::_LoadBlance2Proc(CoroutinePriority priority, Coroutine::Ptr co)
{
    std::lock_guard<std::mutex> _(m_processer_map_mutex);
    if (m_active_snapshot == nullptr || m_active_snapshot->empty())
        return nullptr;

    const ProcesserList& vec = *m_active_snapshot;
    const size_t count = vec.size();
    const uint32_t start = m_load_idx.fetch_add(1, std::memory_order_relaxed);

    /**
     * 按实际登记表容量取模，不能读 m_cfg_static_thread_num：worker 数在
     * 运行期可变化，m_active_snapshot 才是权威；候选若刚好在入队前关闭
     * admission，继续尝试下一个 active，全部失败才回全局/拒绝。
     */
    for (size_t i = 0; i < count; ++i) {
        const size_t index = (start + i) % count;
        auto proc = vec[index];
        if (proc == nullptr)
            continue;
        if (proc->AddCoroutineTask(priority, co))
            return proc;
    }

    return nullptr;
}

int Scheduler::TryWorkSteal(Processer::SPtr thief)
{

    /**
     * m_active_snapshot 在提交时整体替换；快照只保对象寿命，真正窃取前仍要
     * 检查双方 lifecycle/admission。thief 正在退役时不再收入新任务。
     */
    if (thief == nullptr || !thief->_IsActive())
        return 0;

    std::shared_ptr<const ProcesserList> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_processer_map_mutex);
        snapshot = m_active_snapshot;
    }
    if (snapshot == nullptr || snapshot->size() <= 1)
        return 0;

    const size_t max_processer_num = snapshot->size();
    const uint32_t start = m_steal_idx.fetch_add(1, std::memory_order_relaxed);
    for (size_t i = 0; i < max_processer_num; i++) {
        const size_t index = (start + i) % max_processer_num;
        auto proc = (*snapshot)[index];
        if (proc == nullptr || proc->GetId() == thief->GetId())
            continue;
        if (!proc->_IsActive())
            continue;

        const int steal_num = static_cast<int>(proc->Steal(thief));
        if (steal_num > 0)
            return steal_num;
    }

    return 0;
}

#ifdef _MSC_VER
#pragma optimize("", off)
#endif
void Scheduler::_InitGlobalUniqInstance()
{

    /**
     * 函数内静态单例在哪条线程首次触碰就在哪条线程构造：这里在 Start 的调用线程上先取一遍
     * poller/profiler/stackpool，避免 worker 在调度循环里首次惰性构造；g_bbt_tls_helper 是
     * thread_local，只保证 Start 所在线程有一份。局部引用用于强制求值，故关闭优化。
     */
    BBTATTR_COMM_UNUSED auto& _init_tls_helper = g_bbt_tls_helper;
    BBTATTR_COMM_UNUSED auto& _init_poller = g_bbt_poller;
    BBTATTR_COMM_UNUSED auto& _init_profile = g_bbt_profiler;
    BBTATTR_COMM_UNUSED auto& _init_stackpool = g_bbt_stackpoll;
}
#ifdef _MSC_VER
#pragma optimize("", on)
#endif

} // namespace bbt::co::detail
