#include <bbt/coroutine/sync/CoSignal.hpp>
#include <limits>
#include <bbt/coroutine/ExternalSync.hpp>
#include <bbt/coroutine/detail/CoPollEvent.hpp>
#include <bbt/coroutine/detail/DriverWakeDeferral.hpp>
#include <bbt/coroutine/detail/ExternalContextDetail.hpp>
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

namespace bbt::co {

namespace detail {

class ExternalSyncAccess::SignalWaitOp final : public ExternalWaitOp {
public:
    SignalWaitOp(sync::CoSignal::SPtr signal, WaitOptions options) noexcept
        : m_signal(std::move(signal))
        , m_deadline(options.deadline)
    {
    }

    ~SignalWaitOp() override { CleanupSubscription(); }

    ExternalFastOutcome TryFastComplete(Coroutine& co, ExternalResumeInput& out_input) override
    {
        RecordBaseStat(BaseStatsCounter::SignalWait);
        if (!m_signal) {
            RecordBaseStat(BaseStatsCounter::SignalFailed);
            out_input.reason = ExternalResumeReason::WaitFailed;
            out_input.error_code = -1;
            return ExternalFastOutcome::Failed;
        }
        if (co.IsCancelRequested()) {
            RecordBaseStat(BaseStatsCounter::SignalCancelled);
            out_input.reason = ExternalResumeReason::WaitCancelled;
            out_input.wake_events = POLL_EVENT_CANCELLED;
            return ExternalFastOutcome::Completed;
        }
        if (m_deadline != Deadline::max()) {
            const auto now = std::chrono::steady_clock::now();
            if (m_deadline <= now) {
                RecordBaseStat(BaseStatsCounter::SignalTimedOut);
                out_input.reason = ExternalResumeReason::WaitTimedOut;
                out_input.wake_events = POLL_EVENT_TIMEOUT;
                return ExternalFastOutcome::Completed;
            }
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(m_deadline - now).count();
            if (remaining >= std::numeric_limits<int>::max())
                m_deadline = Deadline::max();
        }
        if (m_signal->m_notified.load(std::memory_order_acquire)) {
            RecordBaseStat(BaseStatsCounter::SignalFastCompleted);
            RecordBaseStat(BaseStatsCounter::SignalCompleted);
            out_input.reason = ExternalResumeReason::WaitCompleted;
            out_input.wake_events = POLL_EVENT_CUSTOM;
            return ExternalFastOutcome::Completed;
        }
        return ExternalFastOutcome::NeedWait;
    }

    std::shared_ptr<CoPollEvent>
    CreateEvent(Coroutine& co, std::chrono::steady_clock::time_point& out_deadline) override
    {
        out_deadline = m_deadline;
        return MakeCustomEvent<sync::CoSignal::Registration>(co);
    }

    ExternalPublishOutcome Publish(Coroutine&, const std::shared_ptr<CoPollEvent>& event, ExternalResumeInput&) override
    {
        auto reg = std::static_pointer_cast<sync::CoSignal::Registration>(event);
        if (m_signal->_Subscribe(reg)) {
            m_entry = std::move(reg);
            m_active_gauge = true;
            RecordBaseStat(BaseStatsCounter::SignalActive, 1);
        } else {
            /**
             * 与原生 CoSignal::Wait 同口径：刚在锁前被广播，锁存 CUSTOM；
             * 若取消/超时已先胜 PENDING，Trigger 返回 -1 不改写首胜。
             */
            event->Trigger(POLL_EVENT_CUSTOM);
        }
        return ExternalPublishOutcome::Armed;
    }

    void OnDisarm(Coroutine&) noexcept override
    {
        CleanupSubscription();
        RecordBaseStat(BaseStatsCounter::SignalFailed);
    }

    ExternalWakeStep
    OnWake(Coroutine&, int resume_events, std::optional<CoEventValue>, ExternalResumeInput& out_input) override
    {
        CleanupSubscription();
        out_input.wake_events = resume_events;
        if (resume_events & POLL_EVENT_CANCELLED) {
            RecordBaseStat(BaseStatsCounter::SignalCancelled);
            out_input.reason = ExternalResumeReason::WaitCancelled;
        } else if (resume_events & POLL_EVENT_TIMEOUT) {
            RecordBaseStat(BaseStatsCounter::SignalTimedOut);
            out_input.reason = ExternalResumeReason::WaitTimedOut;
        } else {
            RecordBaseStat(BaseStatsCounter::SignalCompleted);
            out_input.reason = ExternalResumeReason::WaitCompleted;
        }
        return ExternalWakeStep::Deliver;
    }

private:
    void CleanupSubscription() noexcept
    {
        if (m_entry && m_signal)
            m_signal->_Unsubscribe(*m_entry);
        m_entry.reset();
        if (m_active_gauge) {
            m_active_gauge = false;
            RecordBaseStat(BaseStatsCounter::SignalActive, -1);
        }
    }

    sync::CoSignal::SPtr m_signal;
    Deadline m_deadline;
    std::shared_ptr<sync::CoSignal::Registration> m_entry;
    bool m_active_gauge{false};
};

} // namespace detail

ExternalWaitRequest ExternalWaitSignal(sync::CoSignal::SPtr signal, const WaitOptions& options)
{
    return detail::ExternalSubmitHooks::MakeWaitRequest(
        std::make_unique<detail::ExternalSyncAccess::SignalWaitOp>(std::move(signal), options));
}

} // namespace bbt::co
