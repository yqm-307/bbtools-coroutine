#include <bbt/coroutine/sync/CoSignal.hpp>
#include <limits>
#include <bbt/coroutine/detail/DriverWakeDeferral.hpp>
#include <bbt/coroutine/detail/LocalThread.hpp>
#include <bbt/coroutine/detail/Processer.hpp>
#include <bbt/coroutine/detail/WaitNode.hpp>

namespace bbt::coroutine::sync {

struct CoSignal::Registration final : detail::WaitNode {
    using WaitNode::WaitNode;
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
    detail::DriverWakeDeferral defer;
    while (entries) {
        auto entry = std::move(entries);
        entries = std::move(entry->next);
        entry->TriggerSignal();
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
    if (co->_HasAwait())
        return WaitStatus::RuntimeUnavailable;

    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(options.deadline - now).count();
    const auto deadline = remaining < std::numeric_limits<int>::max() ? options.deadline : Deadline::max();
    const auto entry = std::make_shared<Registration>(co->GetId(), [co](short event) { co->OnWaitNode(event); });
    const std::function<bool(const detail::WaitNode::SPtr&)> publish = [&](const auto&) {
        // 通知早于入链时，仍由同一个节点与已经到达的超时或取消仲裁。
        if (!_Subscribe(entry))
            entry->TriggerSignal();
        return true;
    };
    co->_SetWaitNode(entry);
    try {
        if (!co->_WaitOnInstalledNode(entry, deadline, publish))
            return WaitStatus::RuntimeUnavailable;
    } catch (...) {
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
