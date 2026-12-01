#include <bbt/coroutine/sync/CoCond.hpp>
#include <bbt/coroutine/detail/DriverWakeDeferral.hpp>
#include <bbt/coroutine/utils/DebugPrint.hpp>

namespace bbt::coroutine::sync {

CoCond::SPtr CoCond::Create()
{
    return std::make_shared<CoCond>(PrivateTag{});
}

CoCond::CoCond(PrivateTag) {}

CoCond::~CoCond()
{
    _SysLock();
    if (!m_waiter_queue.empty())
        g_bbt_dbgp_full(
            (std::to_string(m_waiter_queue.size()) + " coroutine maybe have been lost permanently!").c_str());
    _SysUnLock();
}

int CoCond::Wait()
{
    auto waiter = CoWaiter::Create();

    /**
     * 入队放在挂起回调里：回调只在挂起成功后执行，Notify 不会 pop 到未登记的 waiter（那会返回 -1 丢唤醒）。
     */
    return waiter->WaitWithCallback([waiter, this]() {
        _SysLock();
        m_waiter_queue.push(waiter);
        _SysUnLock();
        return true;
    });
}

int CoCond::WaitFor(int ms)
{
    auto waiter = CoWaiter::Create();

    /**
     * 同 Wait：入队放在挂起回调里，避免 Notify 命中尚未登记的 waiter。
     */
    return waiter->WaitWithTimeoutAndCallback(ms, [waiter, this]() {
        _SysLock();
        m_waiter_queue.push(waiter);
        _SysUnLock();
        return true;
    });
}

void CoCond::NotifyAll()
{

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
        waiter->Notify();
    }
}

int CoCond::NotifyOne()
{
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
        if (ret == 0)
            break;

        /**
         * ret == -1: 已取消或已触发，继续尝试下一个
         */
    }
    _SysUnLock();
    return ret;
}

} // namespace bbt::coroutine::sync
