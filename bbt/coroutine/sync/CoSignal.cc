#include <bbt/coroutine/sync/CoSignal.hpp>
#include <limits>
#include <bbt/coroutine/detail/CoPollEvent.hpp>
#include <bbt/coroutine/detail/DriverWakeDeferral.hpp>
#include <bbt/coroutine/detail/LocalThread.hpp>
#include <bbt/coroutine/detail/Processer.hpp>

namespace bbt::coroutine::sync {

struct CoSignal::Registration final : detail::CoPollEvent {
    using CoPollEvent::CoPollEvent;
    std::shared_ptr<Registration>* prev{nullptr};
    std::shared_ptr<Registration> next;
};

void CoSignal::Notify() noexcept
{
    if (m_notified.load(std::memory_order_acquire))
        return;

    std::shared_ptr<Registration> entries;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_notified.load(std::memory_order_relaxed))
            return;
        entries = std::move(m_first);
        m_notified.store(true, std::memory_order_release);
    }

    /**
     * 置位后摘除方不再改动链接。整条链持有本轮事件，不会被并发恢复的协程提前释放。
     * 此处已经解锁，可以直接完成已挂起的事件，仅合并最后的 driver Wake。
     */
    detail::DriverWakeBatch wakes;
    while (entries) {
        auto entry = std::move(entries);
        entries = std::move(entry->next);
        entry->Trigger(detail::POLL_EVENT_CUSTOM);
    }
}

WaitStatus CoSignal::Wait(const WaitOptions& options)
{
    auto* local = detail::LocalThread::TryGetTLSInst();
    if (!local || !local->EnableUseCo())
        return WaitStatus::InvalidContext;
    const auto worker = detail::Processer::TryGetLocalProcesser();
    auto* co = worker ? worker->GetCurrentCoroutine() : nullptr;
    if (!co)
        return WaitStatus::InvalidContext;
    if (co->IsCancelRequested())
        return WaitStatus::Cancelled;
    const auto now = std::chrono::steady_clock::now();
    if (options.deadline <= now)
        return WaitStatus::TimedOut;
    if (m_notified.load(std::memory_order_acquire))
        return WaitStatus::Completed;

    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(options.deadline - now).count();
    const auto deadline = remaining < std::numeric_limits<int>::max() ? options.deadline : Deadline::max();
    std::shared_ptr<Registration> entry;
    try {
        if (!co->_WaitForOperation<Registration>(deadline, {}, [&](const auto& node) {
                entry = node;
                if (!_Subscribe(entry))
                    node->Trigger(detail::POLL_EVENT_CUSTOM);
                return true;
            }))
            return WaitStatus::RuntimeUnavailable;
    } catch (...) {
        if (entry)
            _Unsubscribe(*entry);
        throw;
    }
    _Unsubscribe(*entry);
    const auto event = co->GetLastResumeEvent();
    if (event & detail::POLL_EVENT_CANCELLED)
        return WaitStatus::Cancelled;
    if (event & detail::POLL_EVENT_TIMEOUT)
        return WaitStatus::TimedOut;
    return WaitStatus::Completed;
}

bool CoSignal::_Subscribe(const std::shared_ptr<Registration>& entry) noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_notified.load(std::memory_order_relaxed))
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
    if (m_notified.load(std::memory_order_acquire))
        return;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_notified.load(std::memory_order_relaxed) || !entry.prev)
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
