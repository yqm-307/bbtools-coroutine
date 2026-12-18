#include <bbt/core/util/Assert.hpp>
#include <bbt/coroutine/sync/CoMutex.hpp>
#include <bbt/coroutine/detail/LocalThread.hpp>
#include <bbt/coroutine/detail/Coroutine.hpp>
#include <bbt/coroutine/detail/CoPollEvent.hpp>
#include <bbt/coroutine/detail/Processer.hpp>
#include <bbt/coroutine/detail/Profiler.hpp>
#include <bbt/coroutine/detail/DriverWakeDeferral.hpp>
#include <bbt/coroutine/stats/detail/BaseStatsCounters.hpp>

namespace bbt::coroutine::sync {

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

} // namespace

CoMutex::SPtr CoMutex::Create()
{
    return std::make_shared<CoMutex>(PrivateTag{});
}

CoMutex::CoMutex(PrivateTag) {}

CoMutex::~CoMutex() {}

void CoMutex::Lock()
{

    /**
     * 返回时 m_mutex 已释放、m_locked_co 是本协程。
     */
    _SysLock();

    AssertWithInfo(g_bbt_tls_helper->EnableUseCo(), "must use in coroutine!");
    AssertWithInfo(m_locked_co != CurrentCoroutine(g_bbt_tls_processer), "comutex deadlock!");

    const bool contended = m_status == CoMutexStatus::COMUTEX_LOCKED;
    RecordBaseStat(contended ? Counter::MutexContended : Counter::MutexFastAcquired);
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

    int ret = 0;
    _SysLock();
    AssertWithInfo(m_locked_co != CurrentCoroutine(g_bbt_tls_processer), "comutex deadlock!");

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

    /**
     * 等待失败时锁仍在手，由下面唯一出口释放，不重入已释放的锁。
     */
    int ret = 0;
    _SysLock();
    AssertWithInfo(m_locked_co != CurrentCoroutine(g_bbt_tls_processer), "comutex deadlock!");

    if (m_status == CoMutexStatus::COMUTEX_LOCKED) {
        RecordBaseStat(Counter::MutexContended);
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
        const int result = coroutine->YieldWithCallback([coroutine, cb, &cb_ran]() {
            if (!coroutine->_RegistAwaitEvent())
                return false;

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
    RecordBaseStat(Counter::MutexAcquired);
}

void CoMutex::_OnUnLocked()
{
    m_status = CoMutexStatus::COMUTEX_FREE;
    _NotifyOne();
    m_locked_co = nullptr;
}

} // namespace bbt::coroutine::sync