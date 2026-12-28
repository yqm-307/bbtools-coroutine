#include <bbt/core/util/Assert.hpp>
#include <bbt/coroutine/sync/CoMutex.hpp>
#include <atomic>
#include <stdexcept>
#include <unordered_map>
#include <bbt/coroutine/ExternalSync.hpp>
#include <bbt/coroutine/detail/ExternalContextDetail.hpp>
#include <bbt/coroutine/detail/LocalThread.hpp>
#include <bbt/coroutine/detail/Coroutine.hpp>
#include <bbt/coroutine/detail/CoPollEvent.hpp>
#include <bbt/coroutine/detail/Processer.hpp>
#include <bbt/coroutine/detail/Profiler.hpp>
#include <bbt/coroutine/detail/DriverWakeDeferral.hpp>
#include <bbt/coroutine/diagnostic/detail/SyncWaitDiagnostics.hpp>
#include <bbt/coroutine/stats/detail/BaseStatsCounters.hpp>

namespace bbt::co::sync {

namespace {

using Counter = detail::BaseStatsCounter;
using detail::RecordBaseStat;

/**
 * 从调用处传入，让 worker 的临时强引用覆盖可能挂起的完整表达式。
 */
detail::Coroutine::Ptr CurrentCoroutine(const detail::Processer::SPtr& processer)
{
    return processer ? processer->GetCurrentCoroutine() : nullptr;
}

struct ExternalMutexHolder {
    detail::CoroutineId owner_id{BBT_COROUTINE_INVALID_COROUTINE_ID};
    uint64_t generation{0};
};

struct ExternalMutexHolderTable {
    std::mutex mutex;
    std::atomic<uint64_t> next_generation{1};
    std::atomic<size_t> active_count{0};
    std::unordered_map<const CoMutex*, ExternalMutexHolder> holders;
};

ExternalMutexHolderTable& HolderTable() noexcept
{
    alignas(ExternalMutexHolderTable) static unsigned char storage[sizeof(ExternalMutexHolderTable)];
    static ExternalMutexHolderTable* table = ::new (static_cast<void*>(storage)) ExternalMutexHolderTable();
    return *table;
}

void EraseExternalHolder(const CoMutex* mutex) noexcept
{
    auto& table = HolderTable();
    if (table.active_count.load(std::memory_order_acquire) == 0)
        return;
    std::lock_guard<std::mutex> lock(table.mutex);
    if (table.holders.erase(mutex) > 0)
        table.active_count.fetch_sub(1, std::memory_order_release);
}

bool IsHeldByExternalOwner(const CoMutex* mutex, detail::CoroutineId owner_id) noexcept
{
    auto& table = HolderTable();
    if (table.active_count.load(std::memory_order_acquire) == 0)
        return false;
    std::lock_guard<std::mutex> lock(table.mutex);
    auto it = table.holders.find(mutex);
    return it != table.holders.end() && it->second.owner_id == owner_id;
}

uint64_t RecordExternalHolder(const CoMutex* mutex, detail::CoroutineId owner_id)
{
    auto& table = HolderTable();
    const uint64_t gen = table.next_generation.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(table.mutex);
    auto [it, inserted] = table.holders.emplace(mutex, ExternalMutexHolder{owner_id, gen});
    if (inserted)
        table.active_count.fetch_add(1, std::memory_order_release);
    else
        it->second = ExternalMutexHolder{owner_id, gen};
    return gen;
}

bool ReleaseExternalHolderIfMatch(const CoMutex* mutex, detail::CoroutineId owner_id, uint64_t generation) noexcept
{
    auto& table = HolderTable();
    if (table.active_count.load(std::memory_order_acquire) == 0)
        return false;
    std::lock_guard<std::mutex> lock(table.mutex);
    auto it = table.holders.find(mutex);
    if (it == table.holders.end() || it->second.owner_id != owner_id || it->second.generation != generation)
        return false;
    table.holders.erase(it);
    table.active_count.fetch_sub(1, std::memory_order_release);
    return true;
}

} // namespace

CoMutex::SPtr CoMutex::Create()
{
    return std::make_shared<CoMutex>(PrivateTag{});
}

CoMutex::CoMutex(PrivateTag)
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    : m_diag_flag(0)
#endif
{
}

CoMutex::~CoMutex()
{
    EraseExternalHolder(this);
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    if (m_diag_resource_gen != 0)
        diagnostics::detail::RecordResourceDestroyed(reinterpret_cast<std::uintptr_t>(this), m_diag_resource_gen);
#endif
}

void CoMutex::Lock()
{
    if (detail::IsInExternalExecutionDomain())
        throw std::logic_error("CoMutex::Lock requires native coroutine context");

    /**
     * 返回时 m_mutex 已释放、m_locked_co 是本协程。
     */
    _SysLock();

    AssertWithInfo(g_bbt_tls_helper->EnableUseCo(), "must use in coroutine!");
    const auto* cur_co = CurrentCoroutine(g_bbt_tls_processer);
    AssertWithInfo(cur_co == nullptr || m_locked_co != cur_co, "comutex deadlock!");

    if (bbt_likely(m_status != CoMutexStatus::COMUTEX_LOCKED)) {
        RecordBaseStat(Counter::MutexFastAcquired);
        _OnLocked();
        _SysUnLock();
        return;
    }

    RecordBaseStat(Counter::MutexContended);
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    diagnostics::detail::ScopedLockWait logical_wait;
    _RecordContention(logical_wait);
#endif
    while (m_status == CoMutexStatus::COMUTEX_LOCKED) {
#if defined(BBT_COROUTINE_PROFILE)
        detail::Profiler::GetInstance()->OnEvent_CoMutexLockYield();
#endif

        /**
         * 登记失败（ret<0）时挂起回调未执行、锁仍在手，不返回、
         * 不重入已持有的锁；释放 m_mutex 后经全局就绪队列让权——持锁
         * 方的 UnLock 需要同一把 m_mutex，且单 worker 下只有本协程让出
         * 处理器它才能运行——再重取锁复查 m_status，保持"返回即获锁"
         * 与持锁方最终可解锁的进展前提。失败推入的死事件留给下一次
         * _NotifyOne 经 Trigger()==-1 跳扫清理，与既有队列语义一致。
         * 本重试只在登记恢复后终止等待循环；持续登记失败时持续让权，
         * 不承诺通用持续 OOM 恢复。
         */
        if (_WaitUnLock([this]() {
                _SysUnLock();
                return true;
            })
            == 0) {
            _SysLock();
            continue;
        }

        _SysUnLock();
        CurrentCoroutine(g_bbt_tls_processer)->YieldAndPushGCoQueue();
        _SysLock();
    }

    _OnLocked();
    _SysUnLock();
}

void CoMutex::UnLock()
{
    if (detail::IsInExternalExecutionDomain())
        throw std::logic_error("CoMutex::UnLock requires native coroutine context");

    /**
     * 所有权变更与选中 waiter 在同一临界区；恢复投递需等解锁。
     */
    detail::DriverWakeDeferral _defer;
    _SysLock();

    _OnUnLocked();
    RecordBaseStat(Counter::MutexUnlocked);

    _SysUnLock();
}

int CoMutex::TryLock()
{
    if (detail::IsInExternalExecutionDomain())
        return -1;

    int ret = 0;
    _SysLock();
    const auto* cur_co = CurrentCoroutine(g_bbt_tls_processer);
    AssertWithInfo(cur_co == nullptr || m_locked_co != cur_co, "comutex deadlock!");

    if (m_status == CoMutexStatus::COMUTEX_FREE) {
        _OnLocked();
        RecordBaseStat(Counter::MutexFastAcquired);
    } else {
        RecordBaseStat(Counter::MutexContended);
        RecordBaseStat(Counter::MutexFailed);
        ret = -1;
    }

    _SysUnLock();
    return ret;
}

int CoMutex::TryLock(int ms)
{
    if (detail::IsInExternalExecutionDomain())
        return -1;
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    diagnostics::detail::ScopedLockWait logical_wait;
#endif

    /**
     * 等待失败时锁仍在手，由下面唯一出口释放，不重入已释放的锁。
     */
    int ret = 0;
    _SysLock();
    const auto* cur_co = CurrentCoroutine(g_bbt_tls_processer);
    AssertWithInfo(cur_co == nullptr || m_locked_co != cur_co, "comutex deadlock!");

    if (m_status == CoMutexStatus::COMUTEX_LOCKED) {
        RecordBaseStat(Counter::MutexContended);
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
        _RecordContention(logical_wait);
#endif
        ret = _WaitUnLockUnitlTimeout(ms, [this]() {
            _SysUnLock();
            return true;
        });

        /**
         * 失败路径挂起回调未执行，锁仍在手不得重入；
         * 成功/超时路径回调已释放锁，必须重取后再看 m_status。
         */
        if (bbt_unlikely(ret == -1)) {
            _SysUnLock();
            return -1;
        }

        _SysLock();
    } else {
        RecordBaseStat(Counter::MutexFastAcquired);
    }

    if (ret != 0) {
        _SysUnLock();
        return ret;
    }

    if (m_status != CoMutexStatus::COMUTEX_FREE) {
        RecordBaseStat(Counter::MutexFailed);
        _SysUnLock();
        return -1;
    }

    _OnLocked();
    _SysUnLock();
    return 0;
}

void CoMutex::_SysLock()
{
    m_mutex.lock();
}

void CoMutex::_SysUnLock()
{
    m_mutex.unlock();
}

int CoMutex::_WaitUnLockImpl(detail::Coroutine::Ptr coroutine, int timeout, const detail::CoroutineOnYieldCallback& cb)
{
    /**
     * 进入时调用方仍持有 m_mutex，挂起回调（内含 _SysUnLock）负责在协程
     * 挂起后释放。等待准备阶段的一次分配失败（RegistCustom 的 CoPollEvent
     * 构造、队列 push、回调装配）会把异常抛出本函数——此时回调未执行、锁
     * 仍持有，catch 必须释放后重抛；cb_ran 严格区分回调是否已执行过解锁，
     * 异常路径不得双解锁。本协程的 await 登记清空，已入队的死事件置空为
     * tombstone，由 _NotifyOne 跳过，避免占用下一次等待。
     */
    bool cb_ran = false;
    std::shared_ptr<detail::CoPollEvent> event;
    detail::ScopedBaseStatsGauge active(Counter::MutexActive);
    try {
        event = timeout >= 0 ? coroutine->RegistCustom(detail::POLL_EVENT_CUSTOM_COMUTEX, timeout)
                             : coroutine->RegistCustom(detail::POLL_EVENT_CUSTOM_COMUTEX);
        if (event == nullptr) {
            RecordBaseStat(Counter::MutexFailed);
            return -1;
        }

        /**
         * 定时器建立失败会以负期限回传，等待无唤醒源；此时 await 登记已
         * 落在协程上，先清账再返回，避免下一次等待被拒。
         */
        if (timeout >= 0 && event->GetTimeout() < 0) {
            coroutine->_SetAwaitEvent(nullptr);
            RecordBaseStat(Counter::MutexFailed);
            return -1;
        }

        m_wait_event_queue.push(event);
        active.Activate();
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
        diagnostics::detail::ScopedSyncWait diag_wait{diagnostics::detail::SyncWaitEnd::Wake};
#endif
        const int result = coroutine->YieldWithCallback([&, coroutine]() {
            if (!coroutine->_RegistAwaitEvent())
                return false;

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
            if (bbt_unlikely(diagnostics::detail::ActiveGeneration() != 0)) {
                if (m_diag_resource_gen == 0)
                    m_diag_resource_gen = diagnostics::detail::NextResourceGen();
                diag_wait.BeginWithTimeoutMs(
                    diagnostics::WaitResourceKind::CoMutex,
                    this,
                    m_diag_resource_gen,
                    m_diag_holder_co != 0 ? diagnostics::HolderKind::UniqueCoroutine : diagnostics::HolderKind::Unknown,
                    m_diag_holder_co,
                    0,
                    timeout,
                    true);
            }

#endif

            /**
             * cb 一旦执行即已解锁 m_mutex（其语义就是挂起前放锁），
             * 先于其返回值置位，保证 catch 不重入已释放的锁。
             */
            cb_ran = true;
            return cb();
        });
        if (result != 0)
            RecordBaseStat(Counter::MutexFailed);
        else if (coroutine->GetLastResumeEvent() & detail::POLL_EVENT_CANCELLED)
            RecordBaseStat(Counter::MutexCancelled);
        return result;
    } catch (...) {
        if (!cb_ran) {
            coroutine->_SetAwaitEvent(nullptr);
            if (event != nullptr && !m_wait_event_queue.empty() && m_wait_event_queue.back() == event)
                m_wait_event_queue.back().reset();
            _SysUnLock();
        }
        RecordBaseStat(Counter::MutexFailed);
        throw;
    }
}

int CoMutex::_WaitUnLockUnitlTimeout(int timeout, const detail::CoroutineOnYieldCallback& cb)
{
    auto* coroutine = CurrentCoroutine(g_bbt_tls_processer);
    AssertWithInfo(coroutine != nullptr, "current coroutine is nullptr!");

    /**
     * 负期限没有可建立的定时器，入队等待将永久悬挂；按无效期限立即失败。
     */
    if (timeout < 0) {
        RecordBaseStat(Counter::MutexFailed);
        return -1;
    }

    int ret = _WaitUnLockImpl(coroutine, timeout, cb);

    /**
     * 登记失败（ret != 0）时本协程未真正挂起，唤醒掩码仍是上一次等待的
     * 旧值，不得参与超时/取消映射——否则失败会被误报为超时 1。
     * 兼容映射：协程级取消现以独立取消位唤醒（原借用超时位），
     * 本处把取消仍按超时上报 1，保持 TryLock(ms) 既有可观察行为不变。
     */
    if (ret == 0) {
        const auto event = coroutine->GetLastResumeEvent();
        if (event & detail::POLL_EVENT_CANCELLED)
            return 1;
        if (event & detail::POLL_EVENT_TIMEOUT) {
            RecordBaseStat(Counter::MutexTimedOut);
            return 1;
        }
    }

    return ret;
}

int CoMutex::_WaitUnLock(const detail::CoroutineOnYieldCallback& cb)
{
    auto* coroutine = CurrentCoroutine(g_bbt_tls_processer);
    AssertWithInfo(coroutine != nullptr, "current coroutine is nullptr!");

    return _WaitUnLockImpl(coroutine, -1, cb);
}

void CoMutex::_NotifyOne()
{
    while (!m_wait_event_queue.empty()) {
        auto waiter = std::move(m_wait_event_queue.front());
        m_wait_event_queue.pop();

        /**
         * 空槽和已结束的等待不占唤醒名额；两种等待按同一入队顺序竞争。
         */
        if (waiter && waiter->TriggerCustom() == 0) {
            RecordBaseStat(Counter::MutexWake);
            break;
        }
    }
}

void CoMutex::_OnLocked()
{
    Assert(m_status == CoMutexStatus::COMUTEX_FREE);
    m_locked_co = CurrentCoroutine(g_bbt_tls_processer);
    m_status = CoMutexStatus::COMUTEX_LOCKED;
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    m_diag_holder_co = m_locked_co ? m_locked_co->GetId() : 0;
    if (bbt_unlikely(m_diag_resource_gen != 0) && bbt_unlikely(diagnostics::detail::ActiveGeneration() != 0))
        _PublishDiagHolder();
#endif
    RecordBaseStat(Counter::MutexAcquired);
}

void CoMutex::_OnUnLocked()
{
    m_status = CoMutexStatus::COMUTEX_FREE;
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    m_diag_holder_co = 0;
    if (bbt_unlikely(m_diag_resource_gen != 0) && bbt_unlikely(diagnostics::detail::ActiveGeneration() != 0))
        _PublishDiagHolder();
#endif
    _NotifyOne();
    m_locked_co = nullptr;
}

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
void CoMutex::_RecordContention(diagnostics::detail::ScopedLockWait& wait) noexcept
{
    const auto expected_gen = diagnostics::detail::ActiveGeneration();
    if (bbt_likely(expected_gen == 0))
        return;
    if (m_diag_resource_gen == 0)
        m_diag_resource_gen = diagnostics::detail::NextResourceGen();
    constexpr auto kind = diagnostics::WaitResourceKind::CoMutex;
    const auto resource_id = reinterpret_cast<std::uintptr_t>(this);
    const auto start_ns =
        diagnostics::detail::RecordLockContended(expected_gen, kind, resource_id, m_diag_resource_gen);
    if (start_ns != 0) {
        wait.Start(expected_gen, kind, resource_id, m_diag_resource_gen, start_ns);
        _PublishDiagHolder();
    }
}

void CoMutex::_PublishDiagHolder() noexcept
{
    using diagnostics::HolderKind;
    const auto kind = m_status == CoMutexStatus::COMUTEX_FREE
                          ? HolderKind::None
                          : (m_diag_holder_co != 0 ? HolderKind::UniqueCoroutine : HolderKind::Unknown);
    diagnostics::detail::RecordLockHolder(
        diagnostics::WaitResourceKind::CoMutex,
        reinterpret_cast<std::uintptr_t>(this),
        m_diag_resource_gen,
        kind,
        m_diag_holder_co,
        0);
}
#endif

} // namespace bbt::co::sync

namespace bbt::co {

namespace detail {

struct ExternalSyncAccessMutexImpl {
    static ExternalMutexTryStatus
    TryAcquire(sync::CoMutex::SPtr mutex, CoroutineId owner_id, ExternalMutexLease& out_lease) noexcept
    {
        if (!mutex)
            return ExternalMutexTryStatus::InvalidMutex;

        ExternalMutexLease acquired;
        {
            std::lock_guard<std::mutex> lock(ExternalSyncAccess::MutexLock(*mutex));
            if (ExternalSyncAccess::MutexStatus(*mutex) == sync::CoMutexStatus::COMUTEX_LOCKED) {
                if (sync::IsHeldByExternalOwner(mutex.get(), owner_id))
                    return ExternalMutexTryStatus::ReentryRejected;
                RecordBaseStat(BaseStatsCounter::MutexContended);
                RecordBaseStat(BaseStatsCounter::MutexFailed);
                return ExternalMutexTryStatus::Busy;
            }

            try {
                const uint64_t gen = sync::RecordExternalHolder(mutex.get(), owner_id);
                ExternalSyncAccess::MutexMarkExternalLocked(*mutex, owner_id);
                RecordBaseStat(BaseStatsCounter::MutexFastAcquired);
                acquired = ExternalSyncAccess::MakeMutexLease(std::move(mutex), owner_id, gen);
            } catch (...) {
                RecordBaseStat(BaseStatsCounter::MutexFailed);
                return ExternalMutexTryStatus::Busy;
            }
        }
        /* 必须在释放新锁的 m_mutex 后再覆盖 out_lease，避免覆盖旧租约触发嵌套加锁或锁内唤醒。 */
        out_lease = std::move(acquired);
        return ExternalMutexTryStatus::Acquired;
    }

    static ExternalMutexUnlockStatus Release(
        sync::CoMutex::SPtr& mutex,
        CoroutineId owner_id,
        uint64_t generation,
        bool& active,
        bool check_caller_owner) noexcept
    {
        if (!mutex)
            return ExternalMutexUnlockStatus::InvalidLease;
        if (!active)
            return ExternalMutexUnlockStatus::AlreadyReleased;
        if (check_caller_owner) {
            auto* cur = CurrentExternalCoroutine();
            if (cur == nullptr || cur->GetId() != owner_id)
                return ExternalMutexUnlockStatus::WrongCoroutine;
        }

        DriverWakeDeferral defer;
        std::lock_guard<std::mutex> lock(ExternalSyncAccess::MutexLock(*mutex));
        if (!sync::ReleaseExternalHolderIfMatch(mutex.get(), owner_id, generation)) {
            active = false;
            return ExternalMutexUnlockStatus::AlreadyReleased;
        }
        active = false;
        ExternalSyncAccess::MutexMarkExternalUnlocked(*mutex);
        RecordBaseStat(BaseStatsCounter::MutexUnlocked);
        return ExternalMutexUnlockStatus::Ok;
    }
};

namespace {

class ExternalMutexWaitOp final : public ExternalWaitOp {
public:
    ExternalMutexWaitOp(sync::CoMutex::SPtr mutex, Deadline deadline, bool timed) noexcept
        : m_mutex(std::move(mutex))
        , m_deadline(deadline)
        , m_timed(timed)
    {
    }

    ~ExternalMutexWaitOp() override { CleanupAbandonedWait(); }

    ExternalFastOutcome TryFastComplete(Coroutine& co, ExternalResumeInput& out_input) override
    {
        if (!m_mutex) {
            RecordBaseStat(BaseStatsCounter::MutexFailed);
            out_input.reason = ExternalResumeReason::WaitFailed;
            out_input.error_code = -1;
            return ExternalFastOutcome::Failed;
        }
        if (co.IsCancelRequested()) {
            RecordBaseStat(BaseStatsCounter::MutexCancelled);
            out_input.reason = ExternalResumeReason::WaitCancelled;
            out_input.wake_events = POLL_EVENT_CANCELLED;
            return ExternalFastOutcome::Completed;
        }
        if (m_timed && m_deadline <= std::chrono::steady_clock::now()) {
            RecordBaseStat(BaseStatsCounter::MutexTimedOut);
            out_input.reason = ExternalResumeReason::WaitTimedOut;
            out_input.wake_events = POLL_EVENT_TIMEOUT;
            return ExternalFastOutcome::Completed;
        }

        std::lock_guard<std::mutex> lock(ExternalSyncAccess::MutexLock(*m_mutex));
        if (ExternalSyncAccess::MutexStatus(*m_mutex) == sync::CoMutexStatus::COMUTEX_LOCKED) {
            if (sync::IsHeldByExternalOwner(m_mutex.get(), co.GetId())) {
                RecordBaseStat(BaseStatsCounter::MutexFailed);
                out_input.reason = ExternalResumeReason::WaitFailed;
                out_input.error_code = -2;
                return ExternalFastOutcome::Failed;
            }
            if (!m_counted_contended) {
                m_counted_contended = true;
                RecordBaseStat(BaseStatsCounter::MutexContended);
            }
            return ExternalFastOutcome::NeedWait;
        }

        /* 获锁前准备结果载体；分配失败不改锁状态。 */
        try {
            auto result_box = std::make_unique<TypedExternalWaitResultData<ExternalMutexLease>>();
            const uint64_t gen = sync::RecordExternalHolder(m_mutex.get(), co.GetId());
            ExternalSyncAccess::MutexMarkExternalLocked(*m_mutex, co.GetId());
            if (!m_counted_contended)
                RecordBaseStat(BaseStatsCounter::MutexFastAcquired);
            result_box->value = ExternalSyncAccess::MakeMutexLease(m_mutex, co.GetId(), gen);
            out_input.reason = ExternalResumeReason::WaitCompleted;
            out_input.wake_events = POLL_EVENT_CUSTOM;
            out_input.wait_result = ExternalSubmitHooks::MakeWaitResult(std::move(result_box));
            return ExternalFastOutcome::Completed;
        } catch (...) {
            RecordBaseStat(BaseStatsCounter::MutexFailed);
            out_input.reason = ExternalResumeReason::WaitFailed;
            out_input.error_code = -3;
            return ExternalFastOutcome::Failed;
        }
    }

    std::shared_ptr<CoPollEvent>
    CreateEvent(Coroutine& co, std::chrono::steady_clock::time_point& out_deadline) override
    {
        out_deadline = m_timed ? m_deadline : Deadline::max();
        return MakeCustomEvent<CoPollEvent>(co);
    }

    ExternalPublishOutcome Publish(Coroutine&, const std::shared_ptr<CoPollEvent>& event, ExternalResumeInput&) override
    {
        bool already_free = false;
        {
            std::lock_guard<std::mutex> lock(ExternalSyncAccess::MutexLock(*m_mutex));
            if (ExternalSyncAccess::MutexStatus(*m_mutex) == sync::CoMutexStatus::COMUTEX_FREE) {
                already_free = true;
            } else {
                ExternalSyncAccess::MutexEnqueueWaiter(*m_mutex, event);
                if (!m_active_gauge) {
                    m_active_gauge = true;
                    RecordBaseStat(BaseStatsCounter::MutexActive, 1);
                }
            }
            m_armed = true;
        }
        if (already_free) {
            /**
             * 不在事件已登记态直接占锁：用 TriggerCustom 交给 CommitPark，
             * 在 OnWake 安全获锁或兑现已锁存的取消/超时首胜。
             */
            event->TriggerCustom();
        }
        return ExternalPublishOutcome::Armed;
    }

    void OnDisarm(Coroutine&) noexcept override
    {
        CleanupAbandonedWait();
        RecordBaseStat(BaseStatsCounter::MutexFailed);
    }

    ExternalWakeStep
    OnWake(Coroutine& co, int resume_events, std::optional<CoEventValue>, ExternalResumeInput& out_input) override
    {
        m_armed = false;
        const bool cancelled = (resume_events & POLL_EVENT_CANCELLED) != 0 || co.IsCancelRequested();
        const bool timed_out =
            !cancelled && m_timed
            && ((resume_events & POLL_EVENT_TIMEOUT) != 0 || std::chrono::steady_clock::now() >= m_deadline);

        if (cancelled || timed_out) {
            PassBatonIfFree();
            ReleaseActiveGauge();
            out_input.wake_events = resume_events;
            if (cancelled) {
                RecordBaseStat(BaseStatsCounter::MutexCancelled);
                out_input.reason = ExternalResumeReason::WaitCancelled;
            } else {
                RecordBaseStat(BaseStatsCounter::MutexTimedOut);
                out_input.reason = ExternalResumeReason::WaitTimedOut;
            }
            return ExternalWakeStep::Deliver;
        }

        /* 先在锁外预分配结果载体，避免获锁后才因 bad_alloc 抛错。 */
        try {
            auto result_box = std::make_unique<TypedExternalWaitResultData<ExternalMutexLease>>();
            {
                std::lock_guard<std::mutex> lock(ExternalSyncAccess::MutexLock(*m_mutex));
                if (ExternalSyncAccess::MutexStatus(*m_mutex) == sync::CoMutexStatus::COMUTEX_FREE) {
                    const uint64_t gen = sync::RecordExternalHolder(m_mutex.get(), co.GetId());
                    ExternalSyncAccess::MutexMarkExternalLocked(*m_mutex, co.GetId());
                    result_box->value = ExternalSyncAccess::MakeMutexLease(m_mutex, co.GetId(), gen);
                    ReleaseActiveGauge();
                    out_input.reason = ExternalResumeReason::WaitCompleted;
                    out_input.wake_events = resume_events;
                    out_input.wait_result = ExternalSubmitHooks::MakeWaitResult(std::move(result_box));
                    return ExternalWakeStep::Deliver;
                }
            }
        } catch (...) {
            PassBatonIfFree();
            ReleaseActiveGauge();
            RecordBaseStat(BaseStatsCounter::MutexFailed);
            out_input.reason = ExternalResumeReason::WaitFailed;
            out_input.wake_events = resume_events;
            out_input.error_code = -3;
            return ExternalWakeStep::Deliver;
        }

        /* 被其他竞争者抢先获锁：不向脚本交付中间唤醒，继续沿用原绝对期限重入等待。 */
        return ExternalWakeStep::Rearm;
    }

private:
    void PassBatonIfFree() noexcept
    {
        if (!m_mutex)
            return;
        DriverWakeDeferral defer;
        std::lock_guard<std::mutex> lock(ExternalSyncAccess::MutexLock(*m_mutex));
        if (ExternalSyncAccess::MutexStatus(*m_mutex) == sync::CoMutexStatus::COMUTEX_FREE)
            ExternalSyncAccess::MutexNotifyOneLocked(*m_mutex);
    }

    void ReleaseActiveGauge() noexcept
    {
        if (m_active_gauge) {
            m_active_gauge = false;
            RecordBaseStat(BaseStatsCounter::MutexActive, -1);
        }
    }

    void CleanupAbandonedWait() noexcept
    {
        if (m_armed) {
            m_armed = false;
            PassBatonIfFree();
        }
        ReleaseActiveGauge();
    }

    sync::CoMutex::SPtr m_mutex;
    Deadline m_deadline;
    bool m_timed{false};
    bool m_counted_contended{false};
    bool m_armed{false};
    bool m_active_gauge{false};
};

} // namespace

std::mutex& ExternalSyncAccess::MutexLock(sync::CoMutex& mutex) noexcept
{
    return mutex.m_mutex;
}

sync::CoMutexStatus ExternalSyncAccess::MutexStatus(const sync::CoMutex& mutex) noexcept
{
    return mutex.m_status;
}

void ExternalSyncAccess::MutexEnqueueWaiter(sync::CoMutex& mutex, const std::shared_ptr<CoPollEvent>& event)
{
    mutex.m_wait_event_queue.push(event);
}

void ExternalSyncAccess::MutexNotifyOneLocked(sync::CoMutex& mutex)
{
    mutex._NotifyOne();
}

void ExternalSyncAccess::MutexMarkExternalLocked(sync::CoMutex& mutex, CoroutineId owner_id) noexcept
{
    mutex.m_locked_co = nullptr;
    mutex.m_status = sync::CoMutexStatus::COMUTEX_LOCKED;
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    mutex.m_diag_holder_co = owner_id;
    if (bbt_unlikely(mutex.m_diag_resource_gen != 0) && bbt_unlikely(diagnostics::detail::ActiveGeneration() != 0))
        mutex._PublishDiagHolder();
#else
    (void)owner_id;
#endif
    RecordBaseStat(BaseStatsCounter::MutexAcquired);
}

void ExternalSyncAccess::MutexMarkExternalUnlocked(sync::CoMutex& mutex) noexcept
{
    mutex._OnUnLocked();
}

ExternalMutexLease
ExternalSyncAccess::MakeMutexLease(sync::CoMutex::SPtr mutex, CoroutineId owner_id, uint64_t generation) noexcept
{
    return ExternalMutexLease(std::move(mutex), owner_id, generation);
}

} // namespace detail

ExternalMutexLease::ExternalMutexLease(
    sync::CoMutex::SPtr mutex, detail::CoroutineId owner_id, uint64_t generation) noexcept
    : m_mutex(std::move(mutex))
    , m_owner_id(owner_id)
    , m_generation(generation)
    , m_active(m_mutex != nullptr && generation != 0)
{
}

ExternalMutexLease::ExternalMutexLease(ExternalMutexLease&& other) noexcept
    : m_mutex(std::move(other.m_mutex))
    , m_owner_id(other.m_owner_id)
    , m_generation(other.m_generation)
    , m_active(other.m_active)
{
    other.m_owner_id = BBT_COROUTINE_INVALID_COROUTINE_ID;
    other.m_generation = 0;
    other.m_active = false;
}

ExternalMutexLease& ExternalMutexLease::operator=(ExternalMutexLease&& other) noexcept
{
    if (this == &other)
        return *this;
    ReleaseOnDestroy();
    m_mutex = std::move(other.m_mutex);
    m_owner_id = other.m_owner_id;
    m_generation = other.m_generation;
    m_active = other.m_active;
    other.m_owner_id = BBT_COROUTINE_INVALID_COROUTINE_ID;
    other.m_generation = 0;
    other.m_active = false;
    return *this;
}

ExternalMutexLease::~ExternalMutexLease() noexcept
{
    ReleaseOnDestroy();
}

ExternalMutexUnlockStatus ExternalMutexLease::Unlock() noexcept
{
    return detail::ExternalSyncAccessMutexImpl::Release(m_mutex, m_owner_id, m_generation, m_active, true);
}

void ExternalMutexLease::ReleaseOnDestroy() noexcept
{
    if (m_active)
        detail::ExternalSyncAccessMutexImpl::Release(m_mutex, m_owner_id, m_generation, m_active, false);
}

ExternalMutexTryStatus TryLockExternalMutex(sync::CoMutex::SPtr mutex, ExternalMutexLease& out_lease) noexcept
{
    auto* cur = detail::CurrentExternalCoroutine();
    if (cur == nullptr)
        return ExternalMutexTryStatus::InvalidContext;
    return detail::ExternalSyncAccessMutexImpl::TryAcquire(std::move(mutex), cur->GetId(), out_lease);
}

ExternalWaitRequest ExternalWaitMutexLock(sync::CoMutex::SPtr mutex)
{
    return detail::ExternalSubmitHooks::MakeWaitRequest(
        std::make_unique<detail::ExternalMutexWaitOp>(std::move(mutex), Deadline::max(), false));
}

ExternalWaitRequest ExternalWaitMutexTryLock(sync::CoMutex::SPtr mutex, Deadline deadline)
{
    return detail::ExternalSubmitHooks::MakeWaitRequest(
        std::make_unique<detail::ExternalMutexWaitOp>(std::move(mutex), deadline, true));
}

namespace detail {

const void* ExternalMutexLeaseTypeTag() noexcept
{
    static const char kTag = 0;
    return &kTag;
}

} // namespace detail

} // namespace bbt::co