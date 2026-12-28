#include <bbt/coroutine/sync/CoRWMutex.hpp>
#include <functional>
#include <bbt/coroutine/detail/DriverWakeDeferral.hpp>
#include <bbt/coroutine/detail/Coroutine.hpp>
#include <bbt/coroutine/detail/LocalThread.hpp>
#include <bbt/coroutine/detail/Processer.hpp>
#include <bbt/coroutine/diagnostic/detail/SyncWaitDiagnostics.hpp>
#include <bbt/coroutine/stats/detail/BaseStatsCounters.hpp>

namespace bbt::co::sync {

namespace {
using Counter = detail::BaseStatsCounter;
using detail::RecordBaseStat;

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
diagnostics::WaitResourceKind DiagLockKind(bool reader) noexcept
{
    return reader ? diagnostics::WaitResourceKind::CoRWMutexRead : diagnostics::WaitResourceKind::CoRWMutexWrite;
}
#endif
// clang-format off
}
// clang-format on

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
struct CoRWMutex::DiagHolder {
    diagnostics::HolderKind kind;
    std::uint64_t coroutine_id{0};
    std::uint32_t reader_count{0};
};
#endif

/**
 * 四条等待路径共用的入队与失败回滚：等待准备抛错时，本 waiter 必在队尾
 * （调用方仍持有 m_mutex，期间无人出队或入队），只把该槽位置空为
 * tombstone，不弹出——直接 pop 会误删队首的健康等待者。
 */
int CoRWMutex::_WaitOnQueue(bool reader, int timeout, const detail::CoroutineOnYieldCallback& cb)
{
    auto& waiters = reader ? m_wait_readlock_queue : m_wait_writelock_queue;
    auto waiter = CoWaiter::Create();
    waiters.push(waiter);
    detail::ScopedBaseStatsGauge active(reader ? Counter::RWMutexReadActive : Counter::RWMutexWriteActive);
    active.Activate();

    try {
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS

        /**
         * 回调只借用等待栈；在释放 m_mutex 前登记，每次唤醒独立结清等待边。
         */
        struct OnRegistered {
            CoRWMutex& mutex;
            bool reader;
            int timeout;
            const detail::CoroutineOnYieldCallback& cb;
            diagnostics::detail::ScopedSyncWait wait{diagnostics::detail::SyncWaitEnd::Wake};

            bool operator()()
            {
                if (bbt_unlikely(diagnostics::detail::ActiveGeneration() != 0)) {
                    if (mutex.m_diag_resource_gen == 0)
                        mutex.m_diag_resource_gen = diagnostics::detail::NextResourceGen();
                    const auto holder = mutex._GetDiagHolder();
                    wait.BeginWithTimeoutMs(
                        DiagLockKind(reader),
                        &mutex,
                        mutex.m_diag_resource_gen,
                        holder.kind,
                        holder.coroutine_id,
                        holder.reader_count,
                        timeout,
                        true);
                }
                return cb();
            }
        } on_reg{*this, reader, timeout, cb};

        const detail::CoroutineOnYieldCallback on_registered = std::ref(on_reg);
#else
        const auto& on_registered = cb;
#endif
        const int result = timeout < 0 ? waiter->WaitWithCallback(on_registered)
                                       : waiter->WaitWithTimeoutAndCallback(timeout, on_registered);
        if (result >= 0) {
            if (auto* co = g_bbt_tls_coroutine_co) {
                const auto event = co->GetLastResumeEvent();
                if (event & detail::POLL_EVENT_CANCELLED)
                    RecordBaseStat(reader ? Counter::RWMutexReadCancelled : Counter::RWMutexWriteCancelled);
                else if (event & detail::POLL_EVENT_TIMEOUT)
                    RecordBaseStat(reader ? Counter::RWMutexReadTimedOut : Counter::RWMutexWriteTimedOut);
            }
        }
        return result;
    } catch (...) {
        if (!waiters.empty() && waiters.back() == waiter)
            waiters.back().reset();
        throw;
    }
}

CoRWMutex::SPtr CoRWMutex::Create()
{
    return std::make_shared<CoRWMutex>(PrivateTag{});
}

CoRWMutex::CoRWMutex(PrivateTag)
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    : m_diag_flag(0)
#endif
{
}

CoRWMutex::~CoRWMutex()
{
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    if (m_diag_resource_gen != 0)
        diagnostics::detail::RecordResourceDestroyed(reinterpret_cast<std::uintptr_t>(this), m_diag_resource_gen);
#endif
}

int CoRWMutex::RLock()
{
    if (detail::IsInExternalExecutionDomain()) {
        RecordBaseStat(Counter::RWMutexReadFailed);
        return -1;
    }

    /**
     * 挂起回调里登记读阻塞并放锁；唤醒后重取锁复查并计数。
     */
    _SysLock();

    /**
     * 如果获取不到锁则持续挂起，直到获取到锁
     */
    const bool contended = m_status == CORWMUTEX_WLOCKED || m_has_wait_wlock;
    RecordBaseStat(contended ? Counter::RWMutexReadContended : Counter::RWMutexReadFastAcquired);
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    diagnostics::detail::ScopedLockWait logical_wait;
    if (contended)
        _RecordDiagContention(true, &logical_wait);
#endif
    while (m_status == CORWMUTEX_WLOCKED || m_has_wait_wlock) {

        /**
         * 等待失败时挂起回调未执行，m_mutex 仍由本线程持有，
         * 直接由下方唯一出口解锁并返回 -1；不得重入 _SysLock。
         * 等待准备（CoWaiter 构造/排队/RegistCustom/回调装配）
         * 的一次分配失败会把异常抛出本函数——此时 m_mutex 仍持有，catch 里
         * 由 cb_ran 严格区分「回调已解锁」与「回调未执行」，不得双解锁
         * 或把锁残留带走。
         */
        bool cb_ran = false;
        int wait_ret = -1;
        try {
            wait_ret = _WaitRLock([this, &cb_ran]() {
                /**
                 * 等待登记回调仍持 SysLock：若回调里触发 Wake，推迟到本
                 * lambda 退出（锁已释放）之后；guard 不跨 Yield。
                 */
                detail::DriverWakeDeferral _defer;
                _OnReaderBlocked();
                _SysUnLock();
                cb_ran = true;
                return true;
            });
        } catch (...) {
            if (!cb_ran)
                _SysUnLock();
            RecordBaseStat(Counter::RWMutexReadFailed);
            throw;
        }
        if (wait_ret != 0) {
            _SysUnLock();
            RecordBaseStat(Counter::RWMutexReadFailed);
            return -1;
        }

        _SysLock();
    }

    /**
     * 读锁获取成功
     */
    {

        /**
         * Notify 在锁内竞争首胜，已挂起的胜者在 _SysUnLock 后才投递；
         * guard 不覆盖上方可能 Yield 的等待循环。
         */
        detail::DriverWakeDeferral _defer;
        _OnReadAcquired();

        /**
         * 如果有等待中的写锁，那么就不在唤醒读锁了
         */
        if (!m_has_wait_wlock)
            _NotifyAll(true);

        _SysUnLock();
    }
    RecordBaseStat(Counter::RWMutexReadAcquired);
    return 0;
}

int CoRWMutex::WLock()
{
    if (detail::IsInExternalExecutionDomain()) {
        RecordBaseStat(Counter::RWMutexWriteFailed);
        return -1;
    }

    /**
     * 挂起回调里登记写者责任并放锁；唤醒后结清责任、重取锁复查。
     */
    _SysLock();
    const bool contended = m_status != CORWMUTEX_FREE;
    RecordBaseStat(contended ? Counter::RWMutexWriteContended : Counter::RWMutexWriteFastAcquired);
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    diagnostics::detail::ScopedLockWait logical_wait;
    if (contended)
        _RecordDiagContention(false, &logical_wait);
#endif
    while (m_status != CORWMUTEX_FREE) {

        /**
         * 失败补偿与 RLock 同——等待未挂起时锁仍在手，
         * 统一解锁返回 -1。写者责任改为计数——
         * 挂起回调在持锁临界区 +1，等待返回后由本写者 -1 并按
         * 计数重建 m_has_wait_wlock；先挂起再登记失败的写者不残留
         * 责任，也不掩盖其它仍存活排队写者。
         * 等待准备抛异常时 cb_ran 区分锁归属；回调已
         * 完整执行（含解锁与计数）的极端路径重取锁结清计数再抛出。
         */
        bool cb_ran = false;
        int wait_ret = -1;
        try {
            wait_ret = _WaitWLock([this, &cb_ran]() {
                /**
                 * 同 RLock：不跨 Yield
                 */
                detail::DriverWakeDeferral _defer;
                _OnWriterQueued();
                ++m_wait_wlock_num;
                m_has_wait_wlock = true;
                _SysUnLock();
                cb_ran = true;
                return true;
            });
        } catch (...) {
            if (cb_ran) {
                _SysLock();
                --m_wait_wlock_num;
                m_has_wait_wlock = (m_wait_wlock_num > 0);
            }
            _SysUnLock();
            RecordBaseStat(Counter::RWMutexWriteFailed);
            throw;
        }
        if (wait_ret == -1) {
            _SysUnLock();
            RecordBaseStat(Counter::RWMutexWriteFailed);
            return -1;
        }

        _SysLock();

        /**
         * 回调已执行（唤醒或超时恢复）：本写者排队责任到此结束，
         * 按仍存活等待写者重建标志。
         */
        --m_wait_wlock_num;
        m_has_wait_wlock = (m_wait_wlock_num > 0);
    }

    m_has_wait_wlock = (m_wait_wlock_num > 0);
    _OnWriteAcquired();
    _SysUnLock();
    RecordBaseStat(Counter::RWMutexWriteAcquired);
    return 0;
}

int CoRWMutex::RUnLock()
{
    if (detail::IsInExternalExecutionDomain())
        return -1;
    _SysLock();
    RecordBaseStat(Counter::RWMutexReadUnlocked);

    m_rlock_hold_num--;
    m_status = (m_rlock_hold_num == 0) ? CORWMUTEX_FREE : CORWMUTEX_RLOCKED;
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    m_diag_single_reader_co = 0;
    _PublishDiagHolder(true);
#endif

    if (m_status != CORWMUTEX_FREE || (m_wait_writelock_queue.empty() && m_wait_readlock_queue.empty())) {
        _SysUnLock();
        return 0;
    }

    /**
     * Notify 链 Wake 推迟到锁外
     */
    detail::DriverWakeDeferral _defer;
    _NotifyOne();
    _SysUnLock();
    return 0;
}

int CoRWMutex::WUnLock()
{
    if (detail::IsInExternalExecutionDomain())
        return -1;
    _SysLock();
    RecordBaseStat(Counter::RWMutexWriteUnlocked);

    m_status = CORWMUTEX_FREE;
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    m_diag_wlock_holder_co = 0;
    _PublishDiagHolder(false);
#endif

    const bool has_waiting_writer = !m_wait_writelock_queue.empty();
    if (!has_waiting_writer && m_wait_readlock_queue.empty()) {
        _SysUnLock();
        return 0;
    }

    /**
     * Notify 链 Wake 推迟到锁外
     */
    detail::DriverWakeDeferral _defer;
    if (has_waiting_writer)
        _NotifyOne();
    else
        _NotifyAll(true);

    _SysUnLock();
    return 0;
}

int CoRWMutex::TryRLock()
{
    if (detail::IsInExternalExecutionDomain()) {
        RecordBaseStat(Counter::RWMutexReadFailed);
        return -1;
    }

    /**
     * 非挂起路径，可整体覆盖
     */
    detail::DriverWakeDeferral _defer;
    _SysLock();
    if (m_status == CORWMUTEX_WLOCKED || m_has_wait_wlock) {
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
        _RecordDiagContention(true);
#endif
        _SysUnLock();
        RecordBaseStat(Counter::RWMutexReadContended);
        RecordBaseStat(Counter::RWMutexReadFailed);
        return -1;
    }

    _OnReadAcquired();

    if (!m_has_wait_wlock)
        _NotifyAll(true);

    _SysUnLock();
    RecordBaseStat(Counter::RWMutexReadFastAcquired);
    RecordBaseStat(Counter::RWMutexReadAcquired);
    return 0;
}

int CoRWMutex::TryRLock(int ms)
{
    if (detail::IsInExternalExecutionDomain()) {
        RecordBaseStat(Counter::RWMutexReadFailed);
        return -1;
    }
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    diagnostics::detail::ScopedLockWait logical_wait;
#endif

    /**
     * 快速路径先试一次；失败才挂起等待至多 ms 毫秒。
     * 未立即获锁时未发出 Notify，m_mutex 保持持有进入等待登记。
     */
    {

        /**
         * 首个非挂起段
         */
        detail::DriverWakeDeferral _defer;
        _SysLock();
        if (m_status != CORWMUTEX_WLOCKED && !m_has_wait_wlock) {
            _OnReadAcquired();

            if (!m_has_wait_wlock)
                _NotifyAll(true);

            RecordBaseStat(Counter::RWMutexReadFastAcquired);
            RecordBaseStat(Counter::RWMutexReadAcquired);
            _SysUnLock();
            return 0;
        }
    }

    RecordBaseStat(Counter::RWMutexReadContended);
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    _RecordDiagContention(true, &logical_wait);
#endif
    bool cb_ran = false;
    int ret = -1;
    try {
        ret = _WaitRLockWithTimeout(ms, [this, &cb_ran]() {
            /**
             * 不跨 Yield
             */
            detail::DriverWakeDeferral _defer;
            _OnReaderBlocked();
            _SysUnLock();
            cb_ran = true;
            return true;
        });
    } catch (...) {

        /**
         * 同 RLock——异常按回调是否已解锁区分。
         */
        if (!cb_ran)
            _SysUnLock();
        RecordBaseStat(Counter::RWMutexReadFailed);
        throw;
    }

    /**
     * 失败路径挂起回调未执行，锁仍在手不得重入；
     * 成功/超时路径回调已释放锁，必须重取后再看 m_status。
     */
    if (bbt_unlikely(ret == -1)) {
        _SysUnLock();
        RecordBaseStat(Counter::RWMutexReadFailed);
        return -1;
    }

    _SysLock();
    if (ret != 0) {
        _SysUnLock();
        return ret;
    }

    if (m_status == CORWMUTEX_WLOCKED || m_has_wait_wlock) {
        _SysUnLock();
        RecordBaseStat(Counter::RWMutexReadFailed);
        return -1;
    }

    {

        /**
         * 最终非挂起段
         */
        detail::DriverWakeDeferral _defer;
        _OnReadAcquired();

        if (!m_has_wait_wlock)
            _NotifyAll(true);

        _SysUnLock();
    }
    RecordBaseStat(Counter::RWMutexReadAcquired);
    return 0;
}

int CoRWMutex::TryWLock()
{
    if (detail::IsInExternalExecutionDomain()) {
        RecordBaseStat(Counter::RWMutexWriteFailed);
        return -1;
    }
    _SysLock();
    if (m_status != CORWMUTEX_FREE) {
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
        _RecordDiagContention(false);
#endif
        _SysUnLock();
        RecordBaseStat(Counter::RWMutexWriteContended);
        RecordBaseStat(Counter::RWMutexWriteFailed);
        return -1;
    }

    _OnWriteAcquired();
    _SysUnLock();
    RecordBaseStat(Counter::RWMutexWriteFastAcquired);
    RecordBaseStat(Counter::RWMutexWriteAcquired);
    return 0;
}

int CoRWMutex::TryWLock(int ms)
{
    if (detail::IsInExternalExecutionDomain()) {
        RecordBaseStat(Counter::RWMutexWriteFailed);
        return -1;
    }
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    diagnostics::detail::ScopedLockWait logical_wait;
#endif

    /**
     * 快速路径先试一次；失败才挂起等待至多 ms 毫秒。
     */
    _SysLock();
    if (m_status == CORWMUTEX_FREE) {
        _OnWriteAcquired();
        RecordBaseStat(Counter::RWMutexWriteFastAcquired);
        RecordBaseStat(Counter::RWMutexWriteAcquired);
        _SysUnLock();
        return 0;
    }

    /**
     * m_has_wait_wlock 的写者责任与 WLock 同一计数协议：挂起回调 +1，
     * 等待返回（ret!=-1，回调已执行）后 -1 重建；登记失败（-1）回调未
     * 执行不留责任；超时/被抢路径不再无条件清 false。
     */
    RecordBaseStat(Counter::RWMutexWriteContended);
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    _RecordDiagContention(false, &logical_wait);
#endif
    bool cb_ran = false;
    int ret = -1;
    try {
        ret = _WaitWLockWithTimeout(ms, [this, &cb_ran]() {
            /**
             * 不跨 Yield
             */
            detail::DriverWakeDeferral _defer;
            _OnWriterQueued();
            ++m_wait_wlock_num;
            m_has_wait_wlock = true;
            _SysUnLock();
            cb_ran = true;
            return true;
        });
    } catch (...) {
        if (cb_ran) {
            _SysLock();
            --m_wait_wlock_num;
            m_has_wait_wlock = (m_wait_wlock_num > 0);
        }
        _SysUnLock();
        RecordBaseStat(Counter::RWMutexWriteFailed);
        throw;
    }

    /**
     * 失败路径锁仍在手不得重入；同 RLock 失败补偿。
     */
    if (bbt_unlikely(ret == -1)) {
        _SysUnLock();
        RecordBaseStat(Counter::RWMutexWriteFailed);
        return -1;
    }

    _SysLock();
    --m_wait_wlock_num;
    m_has_wait_wlock = (m_wait_wlock_num > 0);
    if (ret != 0) {
        _SysUnLock();
        return ret;
    }

    if (m_status != CORWMUTEX_FREE) {
        _SysUnLock();
        RecordBaseStat(Counter::RWMutexWriteFailed);
        return -1;
    }

    _OnWriteAcquired();
    _SysUnLock();
    RecordBaseStat(Counter::RWMutexWriteAcquired);
    return 0;
}

int CoRWMutex::_NotifyOne()
{

    /**
     * tombstone（装配失败回滚置空的槽位）不占唤醒名额、不阻断扫描——
     * 与 Notify() 返回 -1 的已死 waiter 同一消费语义。
     */
    while (!m_wait_writelock_queue.empty()) {
        auto waiter = m_wait_writelock_queue.front();
        m_wait_writelock_queue.pop();
        if (waiter == nullptr)
            continue;
        if (waiter->Notify() == 0) {
            RecordBaseStat(Counter::RWMutexWriteWake);
            return 0;
        }
    }

    while (!m_wait_readlock_queue.empty()) {
        auto waiter = m_wait_readlock_queue.front();
        m_wait_readlock_queue.pop();
        if (waiter == nullptr)
            continue;
        if (waiter->Notify() == 0) {
            RecordBaseStat(Counter::RWMutexReadWake);
            return 0;
        }
    }

    return -1;
}

int CoRWMutex::_NotifyAll(bool reader)
{
    auto& notify_queue_ref = reader ? m_wait_readlock_queue : m_wait_writelock_queue;

    while (!notify_queue_ref.empty()) {
        auto waiter = notify_queue_ref.front();
        notify_queue_ref.pop();
        if (waiter == nullptr)
            continue;
        if (waiter->Notify() == 0)
            RecordBaseStat(reader ? Counter::RWMutexReadWake : Counter::RWMutexWriteWake);
    }

    return 0;
}

int CoRWMutex::_WaitRLock(detail::CoroutineOnYieldCallback&& cb)
{
    return _WaitOnQueue(true, -1, cb);
}

int CoRWMutex::_WaitWLock(detail::CoroutineOnYieldCallback&& cb)
{
    return _WaitOnQueue(false, -1, cb);
}

int CoRWMutex::_WaitRLockWithTimeout(int ms, detail::CoroutineOnYieldCallback&& cb)
{

    /**
     * 负期限的定时事件无法建立（RegistCustom→InitFdEvent 拒收），
     * 入队等待会永久悬挂且无唤醒源；按无效期限立即报错。
     */
    if (ms < 0)
        return -1;

    return _WaitOnQueue(true, ms, cb);
}

int CoRWMutex::_WaitWLockWithTimeout(int ms, detail::CoroutineOnYieldCallback&& cb)
{

    /**
     * 同 _WaitRLockWithTimeout：负期限等待无唤醒源。
     */
    if (ms < 0)
        return -1;

    return _WaitOnQueue(false, ms, cb);
}

void CoRWMutex::_OnReadAcquired() noexcept
{
    m_status = CORWMUTEX_RLOCKED;
    ++m_rlock_hold_num;
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    m_diag_single_reader_co = m_rlock_hold_num == 1 ? diagnostics::detail::CurrentCoroutineId() : 0;
    _PublishDiagHolder(true);
#endif
}

void CoRWMutex::_OnWriteAcquired() noexcept
{
    m_status = CORWMUTEX_WLOCKED;
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    m_diag_wlock_holder_co = diagnostics::detail::CurrentCoroutineId();
    _PublishDiagHolder(false);
#endif
}

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
CoRWMutex::DiagHolder CoRWMutex::_GetDiagHolder() const noexcept
{
    using diagnostics::HolderKind;
    if (m_status == CORWMUTEX_FREE)
        return {HolderKind::None};
    if (m_status == CORWMUTEX_RLOCKED && m_rlock_hold_num > 1)
        return {HolderKind::SharedReaders, 0, static_cast<std::uint32_t>(m_rlock_hold_num)};

    const auto co = m_status == CORWMUTEX_WLOCKED ? m_diag_wlock_holder_co : m_diag_single_reader_co;

    /**
     * 从共享读退回单读时，没有证据能确认剩下的读者。
     */
    return co != 0 ? DiagHolder{HolderKind::UniqueCoroutine, co} : DiagHolder{HolderKind::Unknown};
}

void CoRWMutex::_RecordDiagContention(bool reader, diagnostics::detail::ScopedLockWait* wait) noexcept
{
    const auto expected_gen = diagnostics::detail::ActiveGeneration();
    if (bbt_likely(expected_gen == 0))
        return;
    if (m_diag_resource_gen == 0)
        m_diag_resource_gen = diagnostics::detail::NextResourceGen();
    const auto kind = DiagLockKind(reader);
    const auto resource_id = reinterpret_cast<std::uintptr_t>(this);
    const auto start_ns =
        diagnostics::detail::RecordLockContended(expected_gen, kind, resource_id, m_diag_resource_gen);
    if (start_ns != 0) {
        if (wait)
            wait->Start(expected_gen, kind, resource_id, m_diag_resource_gen, start_ns);
        _PublishDiagHolder(reader);
    }
}

void CoRWMutex::_PublishDiagHolder(bool reader) noexcept
{
    if (m_diag_resource_gen == 0 || diagnostics::detail::ActiveGeneration() == 0)
        return;
    const auto holder = _GetDiagHolder();
    diagnostics::detail::RecordLockHolder(
        DiagLockKind(reader),
        reinterpret_cast<std::uintptr_t>(this),
        m_diag_resource_gen,
        holder.kind,
        holder.coroutine_id,
        holder.reader_count);
}
#endif

void CoRWMutex::_OnWriterQueued() noexcept
{
    if (m_writer_queued_callback == nullptr)
        return;

    try {
        m_writer_queued_callback();
    } catch (...) {
    }
}

void CoRWMutex::_OnReaderBlocked() noexcept
{
    if (m_reader_blocked_callback == nullptr)
        return;

    try {
        m_reader_blocked_callback();
    } catch (...) {
    }
}

void CoRWMutex::_SysLock()
{
    m_mutex.lock();
}

void CoRWMutex::_SysUnLock()
{
    m_mutex.unlock();
}

// clang-format off
}
// clang-format on
