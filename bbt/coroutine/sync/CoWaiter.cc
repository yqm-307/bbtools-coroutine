#include <chrono>
#include <functional>
#include <limits>
#include <bbt/coroutine/sync/CoWaiter.hpp>
#include <bbt/pollevent/Event.hpp>

#include <bbt/coroutine/detail/CoPollEvent.hpp>
#include <bbt/coroutine/detail/Scheduler.hpp>
#include <bbt/coroutine/detail/Coroutine.hpp>
#include <bbt/coroutine/detail/LocalThread.hpp>
#include <bbt/coroutine/detail/DriverWakeDeferral.hpp>
#include <bbt/coroutine/stats/detail/BaseStatsCounters.hpp>
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
#include <bbt/coroutine/diagnostic/detail/SyncWaitDiagnostics.hpp>
#endif

namespace bbt::co::sync {

using namespace bbt::co::detail;

namespace {
using Counter = BaseStatsCounter;

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS

/**
 * 等待栈拥有记录；挂起回调只借用它，正常收尾或回滚后自动清账。
 */
struct ScopedWaiterDiagnostic {
    const CoWaiter* waiter;
    Deadline deadline{Deadline::max()};
    diagnostics::detail::ScopedSyncWait wait{diagnostics::detail::SyncWaitEnd::Wake};

    void Begin(int timeout_ms = -1) noexcept
    {
        if (bbt_likely(diagnostics::detail::ActiveGeneration() == 0))
            return;
        if (timeout_ms >= 0) {
            wait.BeginWithTimeoutMs(
                diagnostics::WaitResourceKind::CoWaiter,
                waiter,
                0,
                diagnostics::HolderKind::None,
                0,
                0,
                timeout_ms,
                true);
        } else {
            wait.Begin(
                diagnostics::WaitResourceKind::CoWaiter,
                waiter,
                0,
                diagnostics::HolderKind::None,
                0,
                0,
                deadline,
                true);
        }
    }
};
#endif

/**
 * 入口拒绝保留可区分的原因，并将上下文错误和等待位冲突计入失败总数。
 */
template <class Status> Status RecordEarlyWaitResult(Status status, Counter reason) noexcept
{
    RecordBaseStat(reason);
    if (reason == Counter::WaiterAlreadyWaiting || reason == Counter::WaiterInvalidContext)
        RecordBaseStat(Counter::WaiterFailed);
    return status;
}
} // namespace

CoWaiter::SPtr CoWaiter::Create()
{
    return std::make_shared<CoWaiter>();
}

CoWaiter::CoWaiter()
    : m_run_status(COND_FREE)
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    , m_diag_flag(0)
#endif
{
}

CoWaiter::~CoWaiter() {}

int CoWaiter::_WaitCustom(const detail::CoroutineOnYieldCallback& cb)
try {
    RecordBaseStat(Counter::WaiterWait);
    if (detail::IsInExternalExecutionDomain())
        return RecordEarlyWaitResult(-1, Counter::WaiterFailed);
    AssertWithInfo(g_bbt_tls_helper->EnableUseCo(), "not in coroutine!");
    auto* coroutine = g_bbt_tls_coroutine_co;
    AssertWithInfo(coroutine != nullptr, "current coroutine is nullptr!");

    ScopedBaseStatsGauge active(Counter::WaiterActive);
    std::shared_ptr<detail::CoPollEvent> wait_event;
    {
        std::lock_guard<std::mutex> lock(m_notify_mutex);
        if (m_co_event != nullptr)
            return RecordEarlyWaitResult(-1, Counter::WaiterAlreadyWaiting);

        wait_event = coroutine->RegistCustom(POLL_EVENT_CUSTOM_COND);
        if (wait_event == nullptr)
            return RecordEarlyWaitResult(-1, Counter::WaiterFailed);
        m_co_event = wait_event;
        m_run_status = COND_WAIT;
        active.Activate();
    }

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    ScopedWaiterDiagnostic diag_wait{this};
#endif
    try {
        int ret;
        {
            /**
             * 回调副本留在本次等待栈上；挂起回调在等待返回前执行完，不必再复制它。
             */
            const auto on_registered = cb;
            const auto register_wait = [&]() {
                if (!coroutine->_RegistAwaitEvent())
                    return false;
                if (on_registered)
                    on_registered();
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS

                /**
                 * 让封装本 waiter 的同步原语先登记更具体的等待边。
                 */
                diag_wait.Begin();
#endif
                return true;
            };
            ret = coroutine->YieldWithCallback(std::cref(register_wait));
        }

        _FinishWait(coroutine, wait_event, ret, nullptr);
        return ret;
    } catch (...) {
        _RollbackWait(coroutine, wait_event);
        throw;
    }
} catch (...) {
    RecordBaseStat(Counter::WaiterFailed);
    throw;
}

WaitStatus
CoWaiter::_WaitCustom(const WaitOptions& options, const detail::CoroutineOnYieldCallback& cb, CoEventValue* value)
{
    RecordBaseStat(Counter::WaiterWait);
    if (!g_bbt_tls_helper->EnableUseCo())
        return RecordEarlyWaitResult(WaitStatus::InvalidContext, Counter::WaiterInvalidContext);
    auto* coroutine = g_bbt_tls_coroutine_co;
    if (coroutine == nullptr)
        return RecordEarlyWaitResult(WaitStatus::InvalidContext, Counter::WaiterInvalidContext);
    if (coroutine->IsCancelRequested())
        return RecordEarlyWaitResult(WaitStatus::Cancelled, Counter::WaiterCancelled);
    if (options.deadline != Deadline::max())
        return RecordEarlyWaitResult(WaitStatus::TimedOut, Counter::WaiterTimedOut);

    ScopedBaseStatsGauge active(Counter::WaiterActive);
    std::shared_ptr<detail::CoPollEvent> wait_event;
    {
        std::lock_guard<std::mutex> lock(m_notify_mutex);
        if (m_co_event != nullptr) {
            if (!m_co_event->IsFinal())
                return RecordEarlyWaitResult(WaitStatus::AlreadyWaiting, Counter::WaiterAlreadyWaiting);
            m_co_event = nullptr;
            m_run_status = COND_FREE;
        }
        wait_event = coroutine->RegistCustom(POLL_EVENT_CUSTOM_COND);
        if (wait_event == nullptr)
            return RecordEarlyWaitResult(WaitStatus::RuntimeUnavailable, Counter::WaiterFailed);
        m_co_event = wait_event;
        m_run_status = COND_WAIT;
        active.Activate();
    }

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    ScopedWaiterDiagnostic diag_wait{this};
#endif
    int yield_ret = 0;
    try {
        const auto on_registered = cb;
        const auto register_wait = [&]() {
            if (!coroutine->_RegistAwaitEvent())
                return false;
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
            diag_wait.Begin();
#endif
            if (on_registered)
                on_registered();
            return true;
        };
        yield_ret = coroutine->YieldWithCallback(std::cref(register_wait));
    } catch (...) {
        _RollbackWait(coroutine, wait_event);
        throw;
    }

    const int resume_event = _FinishWait(coroutine, wait_event, yield_ret, value);

    if (yield_ret != 0)
        return WaitStatus::RuntimeUnavailable;
    if (resume_event & POLL_EVENT_CANCELLED)
        return WaitStatus::Cancelled;
    if (resume_event & POLL_EVENT_CUSTOM)
        return WaitStatus::Completed;
    return WaitStatus::Cancelled;
}

void CoWaiter::_RollbackWait(detail::Coroutine* coroutine, const std::shared_ptr<detail::CoPollEvent>& wait_event)
{
    /**
     * 抛点只可能在真正挂起前：on_registered 未执行，事件仍是 INITED，
     * UnRegist 只收敛终态并交还底层 Event。协程 await 登记与等待位都
     * 必须退回未占用，等待者才能复用。活动计数由本轮等待的栈帧回收，
     * 不依赖等待位是否已被替换。
     */
    coroutine->_SetAwaitEvent(nullptr);
    wait_event->UnRegist();
    std::lock_guard<std::mutex> lock(m_notify_mutex);
    if (m_co_event == wait_event) {
        m_co_event = nullptr;
        m_run_status = COND_FREE;
    }
}

int CoWaiter::_FinishWait(
    detail::Coroutine* coroutine,
    const std::shared_ptr<detail::CoPollEvent>& wait_event,
    int yield_ret,
    CoEventValue* value)
{
    /**
     * 唤醒原因与载荷同锁取出：只有 custom 首胜才交付载荷，定时器/取消
     * 首胜一律置空，败方 Notify 不覆盖赢家。未真正挂起时掩码是上一次
     * 等待的旧值，不能参与决议。
     */
    const int resume_event = yield_ret == 0 ? coroutine->GetLastResumeEvent() : 0;
    if (yield_ret != 0)
        RecordBaseStat(Counter::WaiterFailed);
    else if (resume_event & POLL_EVENT_CANCELLED)
        RecordBaseStat(Counter::WaiterCancelled);
    else if (resume_event & POLL_EVENT_TIMEOUT)
        RecordBaseStat(Counter::WaiterTimedOut);
    else if (resume_event & POLL_EVENT_CUSTOM)
        RecordBaseStat(Counter::WaiterCompleted);
    else if (resume_event & (POLL_EVENT_READABLE | POLL_EVENT_WRITEABLE))
        RecordBaseStat(Counter::WaiterFdReady);
    else if (resume_event & POLL_EVENT_CLOSED)
        RecordBaseStat(Counter::WaiterFdClosed);
    else
        RecordBaseStat(Counter::WaiterCancelled);

    std::lock_guard<std::mutex> lock(m_notify_mutex);
    if (m_co_event == wait_event) {
        m_co_event = nullptr;
        m_run_status = COND_FREE;
    }

    /**
     * 载荷从本轮事件取出（不是共享槽）：上一轮等待的载荷留在上一轮
     * 事件对象上，不会被本轮等待覆写。
     */
    if (value) {
        if (resume_event & POLL_EVENT_CUSTOM)
            *value = wait_event->GetNotifyValue();
        else
            *value = CoEventValue{};
    }
    return resume_event;
}

int CoWaiter::Wait()
{
    return _WaitCustom({});
}

int CoWaiter::WaitWithCallback(const detail::CoroutineOnYieldCallback& cb)
{
    Assert(cb != nullptr);
    return _WaitCustom(cb);
}

int CoWaiter::WaitWithTimeout(int ms)
try {
    RecordBaseStat(Counter::WaiterWait);
    if (detail::IsInExternalExecutionDomain())
        return RecordEarlyWaitResult(-1, Counter::WaiterFailed);
    AssertWithInfo(g_bbt_tls_helper->EnableUseCo(), "not in coroutine!");
    auto* coroutine = g_bbt_tls_coroutine_co;
    AssertWithInfo(coroutine != nullptr, "current coroutine is nullptr!");
    ScopedBaseStatsGauge active(Counter::WaiterActive);
    std::shared_ptr<detail::CoPollEvent> wait_event;
    int ret = 0;

    {
        std::lock_guard<std::mutex> lock(m_notify_mutex);
        if (m_co_event != nullptr)
            return RecordEarlyWaitResult(-1, Counter::WaiterAlreadyWaiting);

        wait_event = coroutine->RegistCustom(detail::CoPollEventCustom::POLL_EVENT_CUSTOM_COND, ms);
        m_co_event = wait_event;
        if (m_co_event == nullptr)
            return RecordEarlyWaitResult(-1, Counter::WaiterFailed);

        m_run_status = COND_WAIT;
        active.Activate();
    }

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    ScopedWaiterDiagnostic diag_wait{this};
#endif

    /**
     * 同 Wait() 的回滚约定。
     */
    try {
        ret = coroutine->YieldWithCallback([&, coroutine]() {
            if (!coroutine->_RegistAwaitEvent())
                return false;
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
            diag_wait.Begin(ms);
#endif
            return true;
        });
    } catch (...) {
        _RollbackWait(coroutine, wait_event);
        throw;
    }

    /**
     * 登记失败（ret != 0）时本协程未真正挂起，
     * 唤醒掩码仍是上一次等待的旧值，不得参与超时/取消映射。
     * 兼容映射：协程级取消现以独立取消位唤醒，旧超时族入口对取消
     * 仍上报 1，与取消借用超时位时期的可观察行为逐条一致。
     */
    const int resume_event = _FinishWait(coroutine, wait_event, ret, nullptr);
    if (ret == 0 && (resume_event & (POLL_EVENT_TIMEOUT | POLL_EVENT_CANCELLED)))
        ret = 1;

    return ret;
} catch (...) {
    RecordBaseStat(Counter::WaiterFailed);
    throw;
}

int CoWaiter::WaitWithTimeoutAndCallback(int ms, const detail::CoroutineOnYieldCallback& cb)
try {
    RecordBaseStat(Counter::WaiterWait);
    if (detail::IsInExternalExecutionDomain())
        return RecordEarlyWaitResult(-1, Counter::WaiterFailed);
    AssertWithInfo(g_bbt_tls_helper->EnableUseCo(), "not in coroutine!");
    auto* coroutine = g_bbt_tls_coroutine_co;
    AssertWithInfo(coroutine != nullptr, "current coroutine is nullptr!");
    Assert(cb != nullptr);
    ScopedBaseStatsGauge active(Counter::WaiterActive);
    std::shared_ptr<detail::CoPollEvent> wait_event;
    int ret = 0;

    {
        std::lock_guard<std::mutex> lock(m_notify_mutex);
        if (m_co_event != nullptr)
            return RecordEarlyWaitResult(-1, Counter::WaiterAlreadyWaiting);

        wait_event = coroutine->RegistCustom(detail::CoPollEventCustom::POLL_EVENT_CUSTOM_COND, ms);
        m_co_event = wait_event;
        if (m_co_event == nullptr)
            return RecordEarlyWaitResult(-1, Counter::WaiterFailed);

        m_run_status = COND_WAIT;
        active.Activate();
    }

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    ScopedWaiterDiagnostic diag_wait{this};
#endif

    /**
     * 同 Wait() 的回滚约定。
     */
    try {
        const auto on_registered = cb;
        const auto register_wait = [&]() {
            if (!coroutine->_RegistAwaitEvent())
                return false;
            on_registered();
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
            diag_wait.Begin(ms);
#endif
            return true;
        };
        ret = coroutine->YieldWithCallback(std::cref(register_wait));
    } catch (...) {
        _RollbackWait(coroutine, wait_event);
        throw;
    }

    /**
     * 同 WaitWithTimeout：取消位并入超时族返回值，保证旧行为不变
     */
    const int resume_event = _FinishWait(coroutine, wait_event, ret, nullptr);
    if (ret == 0 && (resume_event & (POLL_EVENT_TIMEOUT | POLL_EVENT_CANCELLED)))
        ret = 1;

    return ret;
} catch (...) {
    RecordBaseStat(Counter::WaiterFailed);
    throw;
}

WaitStatus CoWaiter::Wait(const WaitOptions& options)
{
    return WaitWithCallback(options, {}, nullptr);
}

WaitStatus CoWaiter::WaitWithCallback(
    const WaitOptions& options, const detail::CoroutineOnYieldCallback& on_registered, CoEventValue* value)
try {
    if (options.deadline == Deadline::max())
        return _WaitCustom(options, on_registered, value);

    RecordBaseStat(Counter::WaiterWait);
    /**
     * 五段：入口校验 → 建事件 → 挂起 → 决议 → 解绑；任何一段失败都不得留下占位的等待位。
     * 入口校验与等待位占用判断都在 m_notify_mutex 内，与 Notify 的 COND_WAIT→COND_ACTIVE 翻转互斥。
     * 环境检查先于一切：非协程上下文一律拒绝
     */
    if (!g_bbt_tls_helper->EnableUseCo())
        return RecordEarlyWaitResult(WaitStatus::InvalidContext, Counter::WaiterInvalidContext);
    auto* coroutine = g_bbt_tls_coroutine_co;
    if (coroutine == nullptr)
        return RecordEarlyWaitResult(WaitStatus::InvalidContext, Counter::WaiterInvalidContext);

    int timeout_ms = -1;
    ScopedBaseStatsGauge active(Counter::WaiterActive);
    std::shared_ptr<detail::CoPollEvent> wait_event;
    {
        std::lock_guard<std::mutex> lock(m_notify_mutex);

        /**
         * 入口校验顺序对齐运行时契约：已有取消先于 deadline 与等待位占用检查。
         * 预取消在此直接返回，不进入挂起；挂起中到达的取消则全部由下方
         * 唤醒掩码仲裁，两条路径产出同一 WaitStatus::Cancelled。
         */
        if (coroutine->IsCancelRequested())
            return RecordEarlyWaitResult(WaitStatus::Cancelled, Counter::WaiterCancelled);

        /**
         * 已过期：不注册事件（对齐运行时契约）
         */
        if (options.deadline <= std::chrono::steady_clock::now())
            return RecordEarlyWaitResult(WaitStatus::TimedOut, Counter::WaiterTimedOut);
        if (m_co_event != nullptr) {

            /**
             * 终态残留不占等待位：前一等待的结果已在事件状态机定死，
             * 但等待者可能尚未恢复出账——若认占位，单 worker 下自旋
             * 重试者与未恢复的占位者互相饿死（恢复需要 worker，而
             * worker 正被重试方占着）。IsFinal 只读事件相位，不触碰
             * 等待者。PENDING/TRIGGERING 不算终态：决议在途仍占。
             */
            if (!m_co_event->IsFinal())
                return RecordEarlyWaitResult(WaitStatus::AlreadyWaiting, Counter::WaiterAlreadyWaiting);
            m_co_event = nullptr;
            m_run_status = COND_FREE;
        }

        /**
         * deadline 转毫秒定时：粒度上取整保证不提前超时；剩余期限达到
         * INT_MAX 毫秒（含 max() 无期限）即不挂定时器。第二次取时可能已
         * 越过 deadline，此时不能注册不会触发的 0ms 定时器。
         */
        const auto remain_ms =
            std::chrono::ceil<std::chrono::milliseconds>(options.deadline - std::chrono::steady_clock::now()).count();
        if (remain_ms <= 0)
            return RecordEarlyWaitResult(WaitStatus::TimedOut, Counter::WaiterTimedOut);
        const bool has_timer = remain_ms < std::numeric_limits<int>::max();
        if (has_timer)
            timeout_ms = static_cast<int>(remain_ms);

        /**
         * 与 Wait 族同一等待位与登记路径：RegistCustom 只建事件不挂起，
         * 真正注册在挂起成功后的 _RegistAwaitEvent 中完成。
         */
        wait_event = has_timer ? coroutine->RegistCustom(detail::CoPollEventCustom::POLL_EVENT_CUSTOM_COND, timeout_ms)
                               : coroutine->RegistCustom(detail::CoPollEventCustom::POLL_EVENT_CUSTOM_COND);
        if (wait_event == nullptr)
            return RecordEarlyWaitResult(WaitStatus::RuntimeUnavailable, Counter::WaiterFailed);

        m_co_event = wait_event;

        /**
         * 本轮载荷归属本轮事件（CoPollEvent）：共享槽无需清旧值
         */
        m_run_status = COND_WAIT;
        active.Activate();
    }

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    ScopedWaiterDiagnostic diag_wait{this, options.deadline};
#endif

    /**
     * 装配失败的同一回滚约定——协程未挂起、on_registered
     * 未执行（登记失败本就不投递），清 await 与等待位后原样上抛。
     */
    int yield_ret = 0;
    try {
        yield_ret = coroutine->YieldWithCallback([&, coroutine, on_registered]() {
            /**
             * 登记失败不投递回调，调用方按 RuntimeUnavailable 收尾
             */
            if (!coroutine->_RegistAwaitEvent())
                return false;
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
            diag_wait.Begin();
#endif
            if (on_registered)
                on_registered();
            return true;
        });
    } catch (...) {
        _RollbackWait(coroutine, wait_event);
        throw;
    }

    /**
     * 决议只读唤醒原因掩码：CoPollEvent 状态机保证仅首个胜出 Trigger 的
     * flags 被锁存并交付（PENDING 提前触发同样经掩码兑现），恢复后不按
     * 优先级重判第二遍。
     */
    const int resume_event = _FinishWait(coroutine, wait_event, yield_ret, value);

    /**
     * 事件登记失败即未真正挂起，唤醒掩码仍是上一次等待的旧值，不能参与决议
     */
    if (yield_ret != 0)
        return WaitStatus::RuntimeUnavailable;

    if (resume_event & detail::POLL_EVENT_CANCELLED)
        return WaitStatus::Cancelled;
    if (resume_event & detail::POLL_EVENT_TIMEOUT)
        return WaitStatus::TimedOut;
    if (resume_event & detail::POLL_EVENT_CUSTOM)
        return WaitStatus::Completed;

    /**
     * 无明确决议位的异常唤醒按取消处理（同窄接口口径）
     */
    return WaitStatus::Cancelled;
} catch (...) {
    RecordBaseStat(Counter::WaiterFailed);
    throw;
}

CombinedWaitStatus CoWaiter::Wait(const CombinedWaitOptions& options)
{
    return Wait(options, {}, nullptr);
}

CombinedWaitStatus
CoWaiter::Wait(const CombinedWaitOptions& options, const detail::CoroutineOnYieldCallback& on_registered)
{
    return Wait(options, on_registered, nullptr);
}

CombinedWaitStatus CoWaiter::Wait(
    const CombinedWaitOptions& options, const detail::CoroutineOnYieldCallback& on_registered, CoEventValue* value)
try {
    RecordBaseStat(Counter::WaiterCombinedWait);
    if (!options.want_readable && !options.want_writeable && options.deadline == Deadline::max()) {
        const auto status = _WaitCustom(WaitOptions{}, on_registered, value);
        switch (status) {
        case WaitStatus::Completed:
            return CombinedWaitStatus::Completed;
        case WaitStatus::Cancelled:
            return CombinedWaitStatus::Cancelled;
        case WaitStatus::AlreadyWaiting:
            return CombinedWaitStatus::AlreadyWaiting;
        case WaitStatus::InvalidContext:
            return CombinedWaitStatus::InvalidContext;
        case WaitStatus::RuntimeUnavailable:
            return CombinedWaitStatus::RuntimeUnavailable;
        case WaitStatus::TimedOut:
            return CombinedWaitStatus::TimedOut;
        }
    }

    RecordBaseStat(Counter::WaiterWait);
    /**
     * 五段：选项/入口校验 → 建事件 → 挂起 → 决议 → 解绑。fd interest 与定时器必须
     * 挂在同一个 CoPollEvent 上：m_event 只能建立一次。
     *
     * 环境检查先于一切（对齐窄接口）：非协程上下文一律拒绝
     */
    if (!g_bbt_tls_helper->EnableUseCo())
        return RecordEarlyWaitResult(CombinedWaitStatus::InvalidContext, Counter::WaiterInvalidContext);
    auto* coroutine = g_bbt_tls_coroutine_co;
    if (coroutine == nullptr)
        return RecordEarlyWaitResult(CombinedWaitStatus::InvalidContext, Counter::WaiterInvalidContext);

    const bool want_fd = options.want_readable || options.want_writeable;

    /**
     * fd<0 时 fd 事件无法建立，立即拒绝；READABLE/WRITEABLE 可同时申请，
     * 底层 Event 以 OR interest 监听，恢复时按首个交付位返回原因。
     */
    if (want_fd && options.fd < 0)
        return RecordEarlyWaitResult(CombinedWaitStatus::InvalidOptions, Counter::WaiterFailed);

    const short fd_listen_events = (options.want_readable ? pollevent::EventOpt::READABLE : 0)
                                   | (options.want_writeable ? pollevent::EventOpt::WRITEABLE : 0);

    int timeout_ms = -1;
    ScopedBaseStatsGauge active(Counter::WaiterActive);
    std::shared_ptr<detail::CoPollEvent> wait_event;
    {
        std::lock_guard<std::mutex> lock(m_notify_mutex);

        /**
         * 入口校验顺序对齐窄接口：取消先于 deadline 与等待位占用检查
         */
        if (coroutine->IsCancelRequested())
            return RecordEarlyWaitResult(CombinedWaitStatus::Cancelled, Counter::WaiterCancelled);

        /**
         * 已过期：不注册事件
         */
        if (options.deadline != Deadline::max() && options.deadline <= std::chrono::steady_clock::now())
            return RecordEarlyWaitResult(CombinedWaitStatus::TimedOut, Counter::WaiterTimedOut);
        if (m_co_event != nullptr) {

            /**
             * 终态残留不占等待位（同窄接口 Wait）：避免恢复前占位互饿
             */
            if (!m_co_event->IsFinal())
                return RecordEarlyWaitResult(CombinedWaitStatus::AlreadyWaiting, Counter::WaiterAlreadyWaiting);
            m_co_event = nullptr;
            m_run_status = COND_FREE;
        }

        const auto remain_ms =
            options.deadline == Deadline::max()
                ? std::numeric_limits<int>::max()
                : std::chrono::ceil<std::chrono::milliseconds>(options.deadline - std::chrono::steady_clock::now())
                      .count();

        /**
         * 上方过期检查与 remain 计算之间可能刚好耗尽剩余期限：remain<=0
         * 时定时器口径为 0ms 不挂定时器，fd 等待会永久悬挂，按已过期拒绝
         */
        if (remain_ms <= 0)
            return RecordEarlyWaitResult(CombinedWaitStatus::TimedOut, Counter::WaiterTimedOut);
        const bool has_timer = remain_ms < std::numeric_limits<int>::max();
        if (has_timer)
            timeout_ms = static_cast<int>(remain_ms);

        /**
         * 单事件同时承载 fd interest、custom 通知与定时器（Event 的 fd 与
         * timer 可共存）：RegistCustom 只建 custom 骨架，fd interest 与
         * 定时器经一次 InitFdEvent 挂上——同一事件 m_event 仅能建立一次，
         * 不能先 RegistCustom(timeout) 再补 fd。真正注册在挂起成功后的
         * _RegistAwaitEvent 中完成。
         */
        wait_event = coroutine->RegistCustom(detail::CoPollEventCustom::POLL_EVENT_CUSTOM_COND);
        if (wait_event == nullptr)
            return RecordEarlyWaitResult(CombinedWaitStatus::RuntimeUnavailable, Counter::WaiterFailed);

        const short listen_events = fd_listen_events | (has_timer ? pollevent::EventOpt::TIMEOUT : 0);
        if (listen_events != 0 && wait_event->InitFdEvent(options.fd, listen_events, has_timer ? timeout_ms : 0) != 0) {

            /**
             * 事件建立失败：事件未注册，清掉 await 登记防协程悬挂
             */
            coroutine->_SetAwaitEvent(nullptr);
            m_co_event = nullptr;
            m_run_status = COND_FREE;
            return RecordEarlyWaitResult(CombinedWaitStatus::RuntimeUnavailable, Counter::WaiterFailed);
        }

        m_co_event = wait_event;
        m_run_status = COND_WAIT;
        active.Activate();
    }

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    ScopedWaiterDiagnostic diag_wait{this, options.deadline};
#endif

    /**
     * 同一回滚约定。
     */
    int yield_ret = 0;
    try {
        yield_ret = coroutine->YieldWithCallback([&, coroutine, on_registered]() {
            if (!coroutine->_RegistAwaitEvent())
                return false;
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
            diag_wait.Begin();
#endif
            if (on_registered)
                on_registered();
            return true;
        });
    } catch (...) {
        _RollbackWait(coroutine, wait_event);
        throw;
    }

    const int resume_event = _FinishWait(coroutine, wait_event, yield_ret, value);

    if (yield_ret != 0)
        return CombinedWaitStatus::RuntimeUnavailable;

    /**
     * 决议只读已归一化的 PollEventType 唤醒原因掩码；底层 EventOpt
     * 与运行时 PollEventType 的 READABLE/WRITEABLE 位值不同，不能混比。
     */
    if (resume_event & detail::POLL_EVENT_CANCELLED)
        return CombinedWaitStatus::Cancelled;
    if (resume_event & detail::POLL_EVENT_TIMEOUT)
        return CombinedWaitStatus::TimedOut;
    if (resume_event & detail::POLL_EVENT_CUSTOM)
        return CombinedWaitStatus::Completed;
    if (resume_event & detail::POLL_EVENT_READABLE)
        return CombinedWaitStatus::FdReadable;
    if (resume_event & detail::POLL_EVENT_WRITEABLE)
        return CombinedWaitStatus::FdWriteable;

    /**
     * 无明确决议位的异常唤醒按取消处理（同窄接口口径）
     */
    return CombinedWaitStatus::Cancelled;
} catch (...) {
    RecordBaseStat(Counter::WaiterFailed);
    throw;
}

int CoWaiter::Notify()
{
    RecordBaseStat(Counter::WaiterNotify);

    /**
     * 没有可唤醒的登记就返回 -1，不断言：fresh（COND_DEFAULT）、FREE、
     * ACTIVE 都没有等待位。唤醒是「尝试」而不是「必须命中」，因此调用方
     * 不能把 Notify 的返回值当成完成凭据；先通知后等待的丢唤醒窗口由调用
     * 方持有的持久完成谓词关闭（登记后复查一次）。
     */

    /**
     * 在锁内锁存本轮首胜；已挂起事件的调度投递等最外层通知锁释放。
     */
    detail::DriverWakeDeferral _defer;
    std::lock_guard<std::mutex> lock(m_notify_mutex);
    if (m_run_status != COND_WAIT || m_co_event == nullptr)
        return -1;

    m_run_status = COND_ACTIVE;
    return m_co_event->TriggerCustom();
}

int CoWaiter::Notify(const CoEventValue& value)
{
    RecordBaseStat(Counter::WaiterNotify);

    /**
     * 与无参 Notify 同语义：fresh / 无等待位 / 已决议都返回 -1，不保存
     * 载荷。载荷只在本次等待确实被本事件唤醒时交付，因此不存在「把旧
     * 载荷留给下一轮等待」的问题。
     */

    /**
     * 同无参 Notify：外调推迟到锁外
     */
    detail::DriverWakeDeferral _defer;
    std::lock_guard<std::mutex> lock(m_notify_mutex);
    if (m_run_status != COND_WAIT || m_co_event == nullptr)
        return -1;

    m_co_event->SetNotifyValue(value);
    m_run_status = COND_ACTIVE;
    return m_co_event->TriggerCustom();
}

} // namespace bbt::co::sync
