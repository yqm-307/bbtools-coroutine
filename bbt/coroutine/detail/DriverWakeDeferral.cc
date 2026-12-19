#include <bbt/coroutine/detail/DriverWakeDeferral.hpp>
#include <utility>

#include <bbt/coroutine/detail/CoPollEvent.hpp>
#include <bbt/coroutine/detail/Scheduler.hpp>

namespace bbt::co::detail {

namespace {

thread_local DriverWakeBatch* tl_wake_batch{nullptr};

struct PendingWake {
    bool pending{false};
    ProcesserId target{BBT_COROUTINE_INVALID_PROCESSER_ID};
};

thread_local PendingWake tl_pending;

} // namespace

#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
DriverWakeDeferral*& DriverWakeDeferral::_TlsOutermost() noexcept
{
    static thread_local DriverWakeDeferral* tl_outermost = nullptr;
    return tl_outermost;
}

DriverWakeBatch::DriverWakeBatch() noexcept
{
    if (!tl_wake_batch)
        tl_wake_batch = this;
}

DriverWakeBatch::~DriverWakeBatch() noexcept
{
    if (tl_wake_batch != this)
        return;
    tl_wake_batch = nullptr;
    if (!DriverWakeDeferral::IsActive()) {
        const auto wake = std::exchange(tl_pending, {});
        if (wake.pending)
            Scheduler::_WakeProcesserDrivers(wake.target);
    }
}

bool DriverWakeBatch::Defer(ProcesserId target) noexcept
{
    if (!tl_wake_batch && !DriverWakeDeferral::IsActive())
        return false;

    if (!tl_pending.pending)
        tl_pending = {true, target};
    else if (tl_pending.target != target)
        tl_pending.target = BBT_COROUTINE_INVALID_PROCESSER_ID;
    return true;
}

bool DriverWakeDeferral::DeferCompletion(CoPollEvent& event) noexcept
{
    auto* outermost = _TlsOutermost();
    if (outermost == nullptr)
        return false;

    /**
     * 首胜线程独占事件的链接字段；队列持有寿命，入队不分配且保持完成顺序。
     */
    *outermost->m_event_tail = event.shared_from_this();
    outermost->m_event_tail = &event.m_next_completion;
    return true;
}

DriverWakeDeferral::~DriverWakeDeferral() noexcept
{
    auto& outermost = _TlsOutermost();
    if (outermost != this)
        return;

    /**
     * 先脱离 TLS：完成回调或 Wake 重入时应建立自己的通知临界区。
     */
    outermost = nullptr;
    const auto wake = tl_wake_batch ? PendingWake{} : std::exchange(tl_pending, {});

    while (m_first_event != nullptr) {
        auto event = std::move(m_first_event);
        m_first_event = std::move(event->m_next_completion);
        event->_FinishTrigger(GetCoPollEventFlags(event->m_state.load(std::memory_order_relaxed)));
    }

    if (wake.pending)
        Scheduler::_WakeProcesserDrivers(wake.target);
}

} // namespace bbt::co::detail
