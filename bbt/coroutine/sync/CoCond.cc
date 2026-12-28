#include <bbt/coroutine/sync/CoCond.hpp>
#include <optional>
#include <bbt/coroutine/detail/Coroutine.hpp>
#include <bbt/coroutine/detail/DriverWakeDeferral.hpp>
#include <bbt/coroutine/detail/LocalThread.hpp>
#include <bbt/coroutine/detail/Processer.hpp>
#include <bbt/coroutine/diagnostic/detail/SyncWaitDiagnostics.hpp>
#include <bbt/coroutine/stats/detail/BaseStatsCounters.hpp>
#include <bbt/coroutine/utils/DebugPrint.hpp>

namespace bbt::co::sync {

namespace {
using Counter = detail::BaseStatsCounter;
using detail::RecordBaseStat;

/**
 * 条件等待沿用旧返回值口径（定时等待的取消也返回 1），但统计区分取消与超时。
 */
int RecordCondWaitResult(int result) noexcept
{
    if (result == 0) {
        RecordBaseStat(Counter::CondCompleted);
    } else if (result == 1) {
        const auto event = g_bbt_tls_coroutine_co ? g_bbt_tls_coroutine_co->GetLastResumeEvent() : 0;
        if (event & detail::POLL_EVENT_CANCELLED)
            RecordBaseStat(Counter::CondCancelled);
        else
            RecordBaseStat(Counter::CondTimedOut);
    } else {
        RecordBaseStat(Counter::CondFailed);
    }
    return result;
}

int WaitOnCond(
    [[maybe_unused]] const CoCond* cond,
    const CoWaiter::SPtr& waiter,
    const detail::CoroutineOnYieldCallback& enqueue,
    std::optional<int> timeout)
{
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    diagnostics::detail::ScopedSyncWait diag_wait{diagnostics::detail::SyncWaitEnd::Wake};
    auto registered_enqueue = [&]() {
        if (!enqueue())
            return false;
        if (bbt_unlikely(diagnostics::detail::ActiveGeneration() != 0))
            diag_wait.BeginWithTimeoutMs(
                diagnostics::WaitResourceKind::CoCond,
                cond,
                0,
                diagnostics::HolderKind::Unknown,
                0,
                0,
                timeout.value_or(-1),
                true);
        return true;
    };
    const detail::CoroutineOnYieldCallback on_registered = std::ref(registered_enqueue);
#else
    const auto& on_registered = enqueue;
#endif
    return timeout ? waiter->WaitWithTimeoutAndCallback(*timeout, on_registered)
                   : waiter->WaitWithCallback(on_registered);
}
} // namespace

CoCond::SPtr CoCond::Create()
{
    return std::make_shared<CoCond>(PrivateTag{});
}

CoCond::CoCond(PrivateTag)
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    : m_diag_flag(0)
#endif
{
}

CoCond::~CoCond()
{
    _SysLock();
    if (!m_waiter_queue.empty())
        g_bbt_dbgp_full(
            (std::to_string(m_waiter_queue.size()) + " coroutine maybe have been lost permanently!").c_str());
    _SysUnLock();
}

detail::CoroutineOnYieldCallback CoCond::_MakeEnqueueCallback(const CoWaiter::SPtr& waiter)
{
    /**
     * 入队放在挂起回调里：回调只在挂起成功后执行，Notify 不会 pop 到
     * 未登记的 waiter（那会返回 -1 丢唤醒）。
     */
    return [waiter, this]() {
        _SysLock();
        m_waiter_queue.push(waiter);
        _SysUnLock();
        return true;
    };
}

int CoCond::Wait()
try {
    RecordBaseStat(Counter::CondWait);
    if (detail::IsInExternalExecutionDomain()) {
        RecordBaseStat(Counter::CondFailed);
        return -1;
    }
    auto waiter = CoWaiter::Create();
    const auto enqueue = _MakeEnqueueCallback(waiter);
    detail::ScopedBaseStatsGauge active(Counter::CondActive);
    active.Activate();
    return RecordCondWaitResult(WaitOnCond(this, waiter, enqueue, std::nullopt));
} catch (...) {
    RecordBaseStat(Counter::CondFailed);
    throw;
}

int CoCond::WaitFor(int ms)
try {
    RecordBaseStat(Counter::CondWait);
    if (detail::IsInExternalExecutionDomain()) {
        RecordBaseStat(Counter::CondFailed);
        return -1;
    }
    auto waiter = CoWaiter::Create();
    const auto enqueue = _MakeEnqueueCallback(waiter);
    detail::ScopedBaseStatsGauge active(Counter::CondActive);
    active.Activate();
    return RecordCondWaitResult(WaitOnCond(this, waiter, enqueue, ms));
} catch (...) {
    RecordBaseStat(Counter::CondFailed);
    throw;
}

void CoCond::NotifyAll()
{
    RecordBaseStat(Counter::CondNotifyAll);

    /**
     * 一次摘下整条队列作为本轮广播快照：摘取是唯一线性化点，之后入队的
     * 新 waiter 不属于本次广播。快照由本调用独占，锁外按队列 FIFO 逐个
     * Notify，已取消/已触发的项由 Notify 自身跳过（返回 -1），与
     * NotifyOne 的跳过口径一致。
     */
    std::queue<std::shared_ptr<CoWaiter>> pending;
    _SysLock();
    pending.swap(m_waiter_queue);
    _SysUnLock();

    while (!pending.empty()) {
        auto waiter = pending.front();
        pending.pop();
        if (waiter->Notify() == 0)
            RecordBaseStat(Counter::CondWakesDelivered);
    }
}

int CoCond::NotifyOne()
{
    RecordBaseStat(Counter::CondNotifyOne);
    return _NotifyOne();
}

int CoCond::_NotifyOne()
{
    int ret = -1;

    /**
     * 在队列锁内跳过无效 waiter 并竞争首胜，恢复投递需等解锁。
     */
    detail::DriverWakeDeferral _defer;
    _SysLock();
    while (!m_waiter_queue.empty()) {
        auto waiter = m_waiter_queue.front();
        m_waiter_queue.pop();
        ret = waiter->Notify();

        /**
         * 成功唤醒
         */
        if (ret == 0) {
            RecordBaseStat(Counter::CondWakesDelivered);
            break;
        }

        /**
         * ret == -1: 已取消或已触发，继续尝试下一个
         */
    }
    _SysUnLock();
    return ret;
}

} // namespace bbt::co::sync
