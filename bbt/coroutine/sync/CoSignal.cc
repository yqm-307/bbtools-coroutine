#include <bbt/coroutine/sync/CoSignal.hpp>
#include <limits>
#include <bbt/coroutine/detail/CoPollEvent.hpp>
#include <bbt/coroutine/detail/DriverWakeDeferral.hpp>
#include <bbt/coroutine/detail/LocalThread.hpp>
#include <bbt/coroutine/detail/Processer.hpp>
#include <bbt/coroutine/diagnostic/detail/SyncWaitDiagnostics.hpp>
#include <bbt/coroutine/stats/detail/BaseStatsCounters.hpp>

namespace bbt::co::sync {

using detail::BaseStatsCounter;
using detail::RecordBaseStat;

struct CoSignal::Registration final : detail::CoPollEvent {
    using CoPollEvent::CoPollEvent;
    std::shared_ptr<Registration>* prev{nullptr};
    std::shared_ptr<Registration> next;
};

CoSignal::SPtr CoSignal::Create()
{
    return std::make_shared<CoSignal>();
}

void CoSignal::Notify() noexcept
{
    RecordBaseStat(BaseStatsCounter::SignalNotify);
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
        if (entry->Trigger(detail::POLL_EVENT_CUSTOM) == 0)
            RecordBaseStat(BaseStatsCounter::SignalWakesDelivered);
    }
}

WaitStatus CoSignal::Wait(const WaitOptions& options)
{
    RecordBaseStat(BaseStatsCounter::SignalWait);
    auto* local = detail::LocalThread::TryGetTLSInst();
    if (!local || !local->EnableUseCo()) {
        RecordBaseStat(BaseStatsCounter::SignalFailed);
        return WaitStatus::InvalidContext;
    }
    const auto worker = detail::Processer::TryGetLocalProcesser();
    auto* co = worker ? worker->GetCurrentCoroutine() : nullptr;
    if (!co) {
        RecordBaseStat(BaseStatsCounter::SignalFailed);
        return WaitStatus::InvalidContext;
    }
    if (co->IsCancelRequested()) {
        RecordBaseStat(BaseStatsCounter::SignalCancelled);
        return WaitStatus::Cancelled;
    }

    auto deadline = options.deadline;
    if (deadline != Deadline::max()) {
        const auto now = std::chrono::steady_clock::now();
        if (deadline <= now) {
            RecordBaseStat(BaseStatsCounter::SignalTimedOut);
            return WaitStatus::TimedOut;
        }
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
        if (remaining >= std::numeric_limits<int>::max())
            deadline = Deadline::max();
    }
    if (m_notified.load(std::memory_order_acquire)) {
        RecordBaseStat(BaseStatsCounter::SignalFastCompleted);
        RecordBaseStat(BaseStatsCounter::SignalCompleted);
        return WaitStatus::Completed;
    }

    detail::ScopedBaseStatsGauge active(BaseStatsCounter::SignalActive);
    std::shared_ptr<Registration> entry;
    try {
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
        diagnostics::detail::ScopedSyncWait diag_wait{diagnostics::detail::SyncWaitEnd::Wake};
#endif
        if (!co->_WaitForOperation<Registration>(deadline, {}, [&](const auto& node) {
                entry = node;
                if (_Subscribe(entry)) {
                    active.Activate();
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
                    if (bbt_unlikely(diagnostics::detail::ActiveGeneration() != 0))
                        diag_wait.Begin(
                            diagnostics::WaitResourceKind::CoSignal,
                            this,
                            0,
                            diagnostics::HolderKind::Unknown,
                            0,
                            0,
                            deadline,
                            true);
#endif
                } else {
                    node->Trigger(detail::POLL_EVENT_CUSTOM);
                }
                return true;
            })) {
            RecordBaseStat(BaseStatsCounter::SignalFailed);
            return WaitStatus::RuntimeUnavailable;
        }
    } catch (...) {
        if (entry)
            _Unsubscribe(*entry);
        RecordBaseStat(BaseStatsCounter::SignalFailed);
        throw;
    }
    /**
     * 计时准备失败前的首胜仍可恢复本轮；此时未发布订阅。
     */
    if (entry)
        _Unsubscribe(*entry);
    const auto event = co->GetLastResumeEvent();
    if (event & detail::POLL_EVENT_CANCELLED) {
        RecordBaseStat(BaseStatsCounter::SignalCancelled);
        return WaitStatus::Cancelled;
    }
    if (event & detail::POLL_EVENT_TIMEOUT) {
        RecordBaseStat(BaseStatsCounter::SignalTimedOut);
        return WaitStatus::TimedOut;
    }
    RecordBaseStat(BaseStatsCounter::SignalCompleted);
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

} // namespace bbt::co::sync
