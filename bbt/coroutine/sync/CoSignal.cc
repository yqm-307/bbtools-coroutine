#include <bbt/coroutine/sync/CoSignal.hpp>
#include <bbt/coroutine/detail/DriverWakeDeferral.hpp>
#include <bbt/coroutine/sync/CoWaiter.hpp>

namespace bbt::coroutine::sync {

void CoSignal::Set() noexcept
{
    if (IsSet())
        return;

    std::shared_ptr<Registration> entries;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_isSet.load(std::memory_order_relaxed))
            return;
        entries = std::move(m_first);
        m_isSet.store(true, std::memory_order_release);
    }

    /**
     * 置位后摘除方不再改动链接。整条链持有本轮事件，不会被并发恢复的协程提前释放。
     * 此处已经解锁，可以直接完成已挂起的事件，仅合并最后的 driver Wake。
     */
    detail::DriverWakeDeferral defer;
    while (entries) {
        auto entry = std::move(entries);
        entries = std::move(entry->next);
        entry->trigger(*entry);
    }
}

bool CoSignal::IsSet() const noexcept
{
    return m_isSet.load(std::memory_order_acquire);
}

WaitStatus CoSignal::Wait(const WaitOptions& options)
{
    CoWaiter waiter;
    CombinedWaitOptions wait;
    wait.deadline = options.deadline;
    switch (waiter.WaitWithSignal(*this, wait)) {
    case CombinedWaitStatus::Signaled:
        return WaitStatus::Completed;
    case CombinedWaitStatus::Cancelled:
        return WaitStatus::Cancelled;
    case CombinedWaitStatus::TimedOut:
        return WaitStatus::TimedOut;
    case CombinedWaitStatus::InvalidContext:
        return WaitStatus::InvalidContext;
    default:
        return WaitStatus::RuntimeUnavailable;
    }
}

bool CoSignal::_Subscribe(const std::shared_ptr<Registration>& entry) noexcept
{
    if (IsSet())
        return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_isSet.load(std::memory_order_relaxed))
        return false;
    entry->prev = &m_first;
    entry->next = std::move(m_first);
    if (entry->next)
        entry->next->prev = &entry->next;
    m_first = entry;
    return true;
}

void CoSignal::_Unsubscribe(Registration& entry) noexcept
{
    if (IsSet())
        return;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_isSet.load(std::memory_order_relaxed))
        return;

    /**
     * 调用方仍持有本轮事件；这里仅移交信号侧的引用，不在锁内析构事件。
     */
    if (entry.next)
        entry.next->prev = entry.prev;
    *entry.prev = std::move(entry.next);
    entry.prev = nullptr;
}

} // namespace bbt::coroutine::sync
