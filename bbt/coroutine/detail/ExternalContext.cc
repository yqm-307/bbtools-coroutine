#include <bbt/coroutine/ExternalContext.hpp>
#include <bbt/coroutine/detail/ExternalContextDetail.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include <bbt/core/util/Assert.hpp>
#include <bbt/coroutine/detail/CoPollEvent.hpp>
#include <bbt/coroutine/detail/CoPoller.hpp>
#include <bbt/coroutine/detail/Coroutine.hpp>
#include <bbt/coroutine/detail/DriverWakeDeferral.hpp>
#include <bbt/coroutine/detail/LocalThread.hpp>
#include <bbt/coroutine/detail/Processer.hpp>
#include <bbt/coroutine/detail/Profiler.hpp>
#include <bbt/coroutine/detail/Scheduler.hpp>
#include <bbt/coroutine/detail/debug/DebugMgr.hpp>

namespace bbt::co {

namespace detail {

namespace {

thread_local ExecutionDomain tl_execution_domain{ExecutionDomain::NativeHost};
thread_local Coroutine* tl_external_coroutine{nullptr};

void AssignErrorMessageNoexcept(std::string& dst, const char* msg) noexcept
{
    try {
        dst.assign(msg ? msg : "");
    } catch (...) {
    }
}

struct PinEntry {
    uint64_t generation{0};
    bool active{true};
    size_t inflight_tasks{0};
};

struct ExternalPinRegistry {
    std::mutex mutex;
    std::atomic<uint64_t> next_generation{1};
    std::unordered_map<ProcesserId, std::vector<PinEntry>> pins;
    std::atomic<int> last_shrink_restriction{static_cast<int>(ExternalShrinkRestriction::None)};
};

ExternalPinRegistry& PinRegistry() noexcept
{
    alignas(ExternalPinRegistry) static unsigned char storage[sizeof(ExternalPinRegistry)];
    static ExternalPinRegistry* registry = ::new (static_cast<void*>(storage)) ExternalPinRegistry();
    return *registry;
}

class SleepWaitOp final : public ExternalWaitOp {
public:
    explicit SleepWaitOp(Deadline deadline) noexcept
        : m_deadline(deadline)
    {
    }

    ExternalFastOutcome TryFastComplete(Coroutine& co, ExternalResumeInput& out_input) override
    {
        if (co.IsCancelRequested()) {
            out_input.reason = ExternalResumeReason::WaitCancelled;
            out_input.wake_events = POLL_EVENT_CANCELLED;
            return ExternalFastOutcome::Completed;
        }
        if (m_deadline == Deadline::max()) {
            out_input.reason = ExternalResumeReason::WaitFailed;
            out_input.error_code = -1;
            return ExternalFastOutcome::Failed;
        }
        if (m_deadline <= std::chrono::steady_clock::now()) {
            out_input.reason = ExternalResumeReason::WaitCompleted;
            out_input.wake_events = POLL_EVENT_TIMEOUT;
            return ExternalFastOutcome::Completed;
        }
        return ExternalFastOutcome::NeedWait;
    }

    std::shared_ptr<CoPollEvent>
    CreateEvent(Coroutine& co, std::chrono::steady_clock::time_point& out_deadline) override
    {
        out_deadline = m_deadline;
        return MakeCustomEvent<CoPollEvent>(co);
    }

    ExternalPublishOutcome Publish(Coroutine&, const std::shared_ptr<CoPollEvent>&, ExternalResumeInput&) override
    {
        return ExternalPublishOutcome::Armed;
    }

    ExternalWakeStep
    OnWake(Coroutine&, int resume_events, std::optional<CoEventValue>, ExternalResumeInput& out_input) override
    {
        out_input.wake_events = resume_events;
        if (resume_events & POLL_EVENT_CANCELLED)
            out_input.reason = ExternalResumeReason::WaitCancelled;
        else
            out_input.reason = ExternalResumeReason::WaitCompleted;
        return ExternalWakeStep::Deliver;
    }

private:
    Deadline m_deadline;
};

class OneShotWaitOp final : public ExternalWaitOp {
public:
    OneShotWaitOp(std::shared_ptr<ExternalOneShotState> state, Deadline deadline) noexcept
        : m_state(std::move(state))
        , m_deadline(deadline)
    {
    }

    ~OneShotWaitOp() override
    {
        if (!m_state)
            return;
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->resolved = true;
        m_state->armed = false;
        m_state->event.reset();
        m_state->payload.reset();
    }

    ExternalFastOutcome TryFastComplete(Coroutine& co, ExternalResumeInput& out_input) override
    {
        if (co.IsCancelRequested()) {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            if (!m_state->resolved) {
                m_state->resolved = true;
                out_input.reason = ExternalResumeReason::WaitCancelled;
                out_input.wake_events = POLL_EVENT_CANCELLED;
                return ExternalFastOutcome::Completed;
            }
        }
        {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            if (m_state->resolved && m_state->notified) {
                out_input.reason = ExternalResumeReason::WaitCompleted;
                out_input.wake_events = POLL_EVENT_CUSTOM;
                out_input.payload = std::move(m_state->payload);
                m_state->payload.reset();
                return ExternalFastOutcome::Completed;
            }
        }
        if (m_deadline != Deadline::max() && m_deadline <= std::chrono::steady_clock::now()) {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            if (m_state->resolved && m_state->notified) {
                out_input.reason = ExternalResumeReason::WaitCompleted;
                out_input.wake_events = POLL_EVENT_CUSTOM;
                out_input.payload = std::move(m_state->payload);
                m_state->payload.reset();
                return ExternalFastOutcome::Completed;
            }
            m_state->resolved = true;
            out_input.reason = ExternalResumeReason::WaitTimedOut;
            out_input.wake_events = POLL_EVENT_TIMEOUT;
            return ExternalFastOutcome::Completed;
        }
        return ExternalFastOutcome::NeedWait;
    }

    std::shared_ptr<CoPollEvent>
    CreateEvent(Coroutine& co, std::chrono::steady_clock::time_point& out_deadline) override
    {
        out_deadline = m_deadline;
        std::weak_ptr<ExternalOneShotState> weak_state(m_state);
        return MakeCustomEvent<CoPollEvent>(co, [weak_state](short) {
            auto state = weak_state.lock();
            if (!state)
                return false;
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->resolved)
                return false;
            state->resolved = true;
            return true;
        });
    }

    ExternalPublishOutcome
    Publish(Coroutine&, const std::shared_ptr<CoPollEvent>& event, ExternalResumeInput& out_input) override
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        if (m_state->resolved) {
            if (m_state->notified) {
                out_input.reason = ExternalResumeReason::WaitCompleted;
                out_input.wake_events = POLL_EVENT_CUSTOM;
                out_input.payload = std::move(m_state->payload);
                m_state->payload.reset();
                return ExternalPublishOutcome::Ready;
            }
            // 已由取消/超时中断锁存 PENDING，须交给 CommitPark 消费。
            return ExternalPublishOutcome::Armed;
        }
        m_state->event = event;
        m_state->armed = true;
        return ExternalPublishOutcome::Armed;
    }

    void OnDisarm(Coroutine&) noexcept override
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->resolved = true;
        m_state->armed = false;
        m_state->event.reset();
        m_state->payload.reset();
    }

    ExternalWakeStep
    OnWake(
        Coroutine&,
        int resume_events,
        std::optional<CoEventValue> wake_payload,
        ExternalResumeInput& out_input) override
    {
        std::optional<CoEventValue> state_payload;
        bool notified = false;
        {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            notified = m_state->notified;
            state_payload = std::move(m_state->payload);
            m_state->payload.reset();
            m_state->armed = false;
            m_state->event.reset();
            m_state->resolved = true;
        }

        out_input.wake_events = resume_events;
        if (notified || (resume_events & POLL_EVENT_CUSTOM)) {
            out_input.reason = ExternalResumeReason::WaitCompleted;
            if (state_payload.has_value())
                out_input.payload = std::move(state_payload);
            else if (wake_payload.has_value())
                out_input.payload = std::move(wake_payload);
        } else if (resume_events & POLL_EVENT_CANCELLED) {
            out_input.reason = ExternalResumeReason::WaitCancelled;
        } else if (resume_events & POLL_EVENT_TIMEOUT) {
            out_input.reason = ExternalResumeReason::WaitTimedOut;
        } else {
            out_input.reason = ExternalResumeReason::WaitFailed;
            out_input.error_code = -1;
        }
        return ExternalWakeStep::Deliver;
    }

private:
    std::shared_ptr<ExternalOneShotState> m_state;
    Deadline m_deadline;
};

} // namespace

ScopedExecutionDomain::ScopedExecutionDomain(ExecutionDomain domain, Coroutine* external_co) noexcept
    : m_prev_domain(tl_execution_domain)
    , m_prev_external_co(tl_external_coroutine)
{
    tl_execution_domain = domain;
    tl_external_coroutine = external_co;
    if (domain == ExecutionDomain::ExternalCoroutine && m_prev_domain != ExecutionDomain::ExternalCoroutine) {
        if (auto* local = LocalThread::TryGetTLSInst()) {
            m_saved_enable_use_co = local->EnableUseCo();
            m_restore_enable_use_co = true;
            local->SetEnableUseCo(false);
        }
    }
}

ScopedExecutionDomain::~ScopedExecutionDomain() noexcept
{
    if (m_restore_enable_use_co) {
        if (auto* local = LocalThread::TryGetTLSInst())
            local->SetEnableUseCo(m_saved_enable_use_co);
    }
    tl_execution_domain = m_prev_domain;
    tl_external_coroutine = m_prev_external_co;
}

ExecutionDomain CurrentExecutionDomain() noexcept
{
    return tl_execution_domain;
}

bool IsInExternalExecutionDomain() noexcept
{
    return tl_execution_domain == ExecutionDomain::ExternalCoroutine;
}

Coroutine* CurrentExternalCoroutine() noexcept
{
    return tl_execution_domain == ExecutionDomain::ExternalCoroutine ? tl_external_coroutine : nullptr;
}

bool ExternalPinHasWorkerPinnedLocked(ProcesserId worker_id) noexcept
{
    auto& reg = PinRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    auto it = reg.pins.find(worker_id);
    if (it == reg.pins.end())
        return false;
    for (const auto& entry : it->second) {
        if (entry.active || entry.inflight_tasks > 0)
            return true;
    }
    return false;
}

bool ExternalPinValidateAndTrackTaskLocked(const ExternalWorkerPinToken& token) noexcept
{
    if (!token.Valid())
        return false;
    auto& reg = PinRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    auto it = reg.pins.find(token.worker_id);
    if (it == reg.pins.end())
        return false;
    for (auto& entry : it->second) {
        if (entry.generation == token.generation && entry.active) {
            ++entry.inflight_tasks;
            return true;
        }
    }
    return false;
}

void ExternalPinUntrackTask(ProcesserId worker_id, uint64_t generation) noexcept
{
    if (worker_id == BBT_COROUTINE_INVALID_PROCESSER_ID || generation == 0)
        return;
    auto& reg = PinRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    auto it = reg.pins.find(worker_id);
    if (it == reg.pins.end())
        return;
    auto& list = it->second;
    for (auto entry_it = list.begin(); entry_it != list.end(); ++entry_it) {
        if (entry_it->generation == generation) {
            if (entry_it->inflight_tasks > 0)
                --entry_it->inflight_tasks;
            if (!entry_it->active && entry_it->inflight_tasks == 0)
                list.erase(entry_it);
            if (list.empty())
                reg.pins.erase(it);
            return;
        }
    }
}

void ExternalPinSetLastShrinkRestriction(ExternalShrinkRestriction reason) noexcept
{
    PinRegistry().last_shrink_restriction.store(static_cast<int>(reason), std::memory_order_release);
}

ExternalWaitRequest ExternalSubmitHooks::MakeWaitRequest(std::unique_ptr<ExternalWaitOp> op) noexcept
{
    return ExternalWaitRequest(std::move(op));
}

std::unique_ptr<ExternalWaitOp> ExternalSubmitHooks::ExtractWaitOp(ExternalWaitRequest& request) noexcept
{
    return std::move(request.m_op);
}

ExternalWaitResult ExternalSubmitHooks::MakeWaitResult(std::unique_ptr<ExternalWaitResultData> data) noexcept
{
    return ExternalWaitResult(std::move(data));
}

ExternalCancelToken
ExternalSubmitHooks::MakeCancelToken(CoroutineId id, std::weak_ptr<ExternalControlBlock> cb) noexcept
{
    return ExternalCancelToken(id, std::move(cb));
}

ExternalSubmitResult
ExternalSubmitHooks::Submit(const ExternalTaskOptions& options, void* state, const ExternalOps* ops) noexcept
{
    ExternalSubmitResult result;
    auto cleanup_unadmitted = [&]() noexcept {
        void* owned = std::exchange(state, nullptr);
        if (ops != nullptr && owned != nullptr && ops->delete_storage != nullptr)
            ops->delete_storage(owned);
    };

    try {
        auto& scheduler = g_scheduler;
        if (!scheduler->IsInitialized()) {
            cleanup_unadmitted();
            AssignErrorMessageNoexcept(result.error, "scheduler not initialized");
            return result;
        }
        if (options.placement == ExternalPlacement::FixedWorker && !options.worker_pin.Valid()) {
            cleanup_unadmitted();
            AssignErrorMessageNoexcept(result.error, "FixedWorker placement requires valid worker_pin");
            return result;
        }

        auto rt = std::make_unique<ExternalRuntimeData>();
        rt->control_block = std::make_shared<ExternalControlBlock>();
        rt->placement = options.placement;
        rt->context_constructed = (ops != nullptr && ops->init_on_worker == nullptr);
        if (options.placement == ExternalPlacement::FixedWorker) {
            rt->fixed_worker_id = options.worker_pin.worker_id;
            rt->pin_generation = options.worker_pin.generation;
        }
        rt->on_complete = options.on_complete;

        ExternalExecutionSlot slot{};
        slot.state = state;
        slot.ops = ops;
        slot.runtime = rt.get();

        std::unique_ptr<Coroutine> co(Coroutine::CreateExternal(slot, options.desc));
        /* Coroutine 接管 slot.state 与 slot.runtime 唯一所有权，清零局部指针避免任何重复释放。 */
        rt.release();
        state = nullptr;

        const CoroutineId id = co->GetId();
        auto cb = co->m_storage.external.runtime->control_block;
        cb->id = id;
        cb->co = co.get();

        std::string submit_error;
        if (!scheduler->_SubmitExternalCoroutine(options, std::move(co), submit_error)) {
            if (submit_error.empty())
                AssignErrorMessageNoexcept(result.error, "external task submission rejected");
            else
                result.error = std::move(submit_error);
            return result;
        }

        result.ok = true;
        result.id = id;
        result.cancel_token = MakeCancelToken(id, cb);
        return result;
    } catch (const std::exception& ex) {
        cleanup_unadmitted();
        AssignErrorMessageNoexcept(result.error, ex.what());
        return result;
    } catch (...) {
        cleanup_unadmitted();
        AssignErrorMessageNoexcept(result.error, "unknown error submitting external task");
        return result;
    }
}

void Coroutine::_FinalizeExternal(ProcesserId worker_id) noexcept
{
    auto& ext = m_storage.external;
    auto* rt = ext.runtime;
    if (rt == nullptr) {
        m_run_status = CoroutineStatus::CO_FINAL;
        m_yield_disposition = CoroutineYieldDisposition::FINAL;
        return;
    }

    if (rt->active_timer)
        g_bbt_poller->DeferDestroyEvent(std::move(rt->active_timer));
    rt->active_wait_op.reset();
    _SetAwaitEvent(nullptr);

    if (rt->control_block) {
        std::lock_guard<std::mutex> lock(rt->control_block->mutex);
        rt->control_block->terminal = true;
        rt->control_block->co = nullptr;
    }

    {
        ScopedExecutionDomain domain(ExecutionDomain::ExternalCoroutine, this);
        if (!rt->destroyed && ext.ops != nullptr && ext.state != nullptr) {
            if (rt->context_constructed) {
                ext.ops->destroy(ext.state, rt->destroy_reason, rt->cleanup_exception);
            } else if (
                rt->destroy_reason == ExternalDestroyReason::CancelledBeforeRun
                && ext.ops->destroy_unstarted != nullptr) {
                ext.ops->destroy_unstarted(ext.state);
            }
            rt->destroyed = true;
        }

        if (rt->on_complete) {
            ExternalCompletionInfo info{};
            info.id = m_id;
            info.worker_id = worker_id;
            info.destroy_reason = rt->destroy_reason;
            info.error_message = std::move(rt->error_message);
            info.error_exception = rt->error_exception;
            info.cleanup_exception = rt->cleanup_exception;
            auto cb = std::move(rt->on_complete);
            try {
                cb(info);
            } catch (...) {
                // 终态观察回调异常不得逃出 Worker。
            }
        }
    }

    m_run_status = CoroutineStatus::CO_FINAL;
    m_yield_disposition = CoroutineYieldDisposition::FINAL;
}

bool Coroutine::_ArmExternalWaitOp(ProcesserId worker_id)
{
    auto* rt = m_storage.external.runtime;
    Assert(rt != nullptr && rt->active_wait_op != nullptr);

    ExternalResumeInput fast_input{};
    fast_input.id = m_id;
    fast_input.worker_id = worker_id;
    fast_input.cancel_requested = IsCancelRequested();
    ExternalFastOutcome fast = ExternalFastOutcome::NeedWait;
    try {
        fast = rt->active_wait_op->TryFastComplete(*this, fast_input);
    } catch (...) {
        fast_input.reason = ExternalResumeReason::WaitFailed;
        fast_input.error_code = -1;
        fast_input.error_exception = std::current_exception();
        fast = ExternalFastOutcome::Failed;
    }
    if (fast != ExternalFastOutcome::NeedWait) {
        if (fast == ExternalFastOutcome::Failed && fast_input.reason == ExternalResumeReason::FirstRun) {
            fast_input.reason = ExternalResumeReason::WaitFailed;
            if (fast_input.error_code == 0)
                fast_input.error_code = -1;
        }
        rt->active_wait_op.reset();
        rt->pending_input = std::move(fast_input);
        rt->has_pending_input = true;
        return false;
    }

    Deadline deadline = Deadline::max();
    std::shared_ptr<CoPollEvent> event;
    try {
        event = rt->active_wait_op->CreateEvent(*this, deadline);
    } catch (...) {
        rt->active_wait_op.reset();
        rt->pending_input = ExternalResumeInput{};
        rt->pending_input.id = m_id;
        rt->pending_input.worker_id = worker_id;
        rt->pending_input.reason = ExternalResumeReason::WaitFailed;
        rt->pending_input.error_code = -1;
        rt->pending_input.error_exception = std::current_exception();
        rt->has_pending_input = true;
        return false;
    }

    if (!event) {
        rt->active_wait_op.reset();
        rt->pending_input = ExternalResumeInput{};
        rt->pending_input.id = m_id;
        rt->pending_input.worker_id = worker_id;
        rt->pending_input.reason = ExternalResumeReason::WaitFailed;
        rt->pending_input.error_code = -1;
        rt->has_pending_input = true;
        return false;
    }

    _SetAwaitEvent(event);
    if (!_RegistAwaitEvent()) {
        rt->active_wait_op->OnDisarm(*this);
        rt->active_wait_op.reset();
        rt->pending_input = ExternalResumeInput{};
        rt->pending_input.id = m_id;
        rt->pending_input.worker_id = worker_id;
        rt->pending_input.reason = ExternalResumeReason::WaitFailed;
        rt->pending_input.error_code = -1;
        rt->has_pending_input = true;
        return false;
    }

    auto clear_wait = [&]() {
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
        _EndDiagPollWait();
#endif
        _SetAwaitEvent(nullptr);
        m_parked_us = 0;
    };
    auto retire_timer = [&]() {
        if (rt->active_timer)
            g_bbt_poller->DeferDestroyEvent(std::move(rt->active_timer));
    };

    bool timer_ready = true;
    bool armed_early_winner = false;
    if (deadline != Deadline::max()) {
        try {
            timer_ready = ArmOperationDeadline(event, deadline, rt->active_timer);
        } catch (...) {
            if (event->UnRegist() == 0) {
                clear_wait();
                retire_timer();
                rt->active_wait_op->OnDisarm(*this);
                rt->active_wait_op.reset();
                rt->pending_input = ExternalResumeInput{};
                rt->pending_input.id = m_id;
                rt->pending_input.worker_id = worker_id;
                rt->pending_input.reason = ExternalResumeReason::WaitFailed;
                rt->pending_input.error_code = -1;
                rt->pending_input.error_exception = std::current_exception();
                rt->has_pending_input = true;
                return false;
            }
            timer_ready = false;
            armed_early_winner = true;
        }
        if (!timer_ready && !armed_early_winner) {
            if (event->UnRegist() == 0) {
                clear_wait();
                retire_timer();
                rt->active_wait_op->OnDisarm(*this);
                rt->active_wait_op.reset();
                rt->pending_input = ExternalResumeInput{};
                rt->pending_input.id = m_id;
                rt->pending_input.worker_id = worker_id;
                rt->pending_input.reason = ExternalResumeReason::WaitFailed;
                rt->pending_input.error_code = -1;
                rt->has_pending_input = true;
                return false;
            }
            armed_early_winner = true;
        }
    }

    if (armed_early_winner)
        return true;

    ExternalResumeInput sync_input{};
    sync_input.id = m_id;
    sync_input.worker_id = worker_id;
    sync_input.cancel_requested = IsCancelRequested();
    ExternalPublishOutcome pub = ExternalPublishOutcome::Failed;
    std::exception_ptr pub_err;
    try {
        pub = rt->active_wait_op->Publish(*this, event, sync_input);
    } catch (...) {
        pub_err = std::current_exception();
        pub = ExternalPublishOutcome::Failed;
    }

    if (pub == ExternalPublishOutcome::Armed)
        return true;

    /**
     * 事件已登记后才发现无需挂起或发布失败：必须以 UnRegist()==0 确认无 PENDING 首胜
     * 才能清槽走 READY；若已有首胜锁存，转 EVENT_WAIT 交给 CommitPark 唯一兑现。
     */
    if (event->UnRegist() != 0)
        return true;

    clear_wait();
    retire_timer();
    if (pub == ExternalPublishOutcome::Failed) {
        rt->active_wait_op->OnDisarm(*this);
        if (pub_err) {
            sync_input.reason = ExternalResumeReason::WaitFailed;
            sync_input.error_code = -1;
            sync_input.error_exception = pub_err;
        } else if (sync_input.reason == ExternalResumeReason::FirstRun) {
            sync_input.reason = ExternalResumeReason::WaitFailed;
            sync_input.error_code = -1;
        }
    }
    rt->active_wait_op.reset();
    rt->pending_input = std::move(sync_input);
    rt->has_pending_input = true;
    return false;
}

void Coroutine::_RunExternalSlice(ProcesserId worker_id)
{
    Assert(m_is_external);
    Assert(m_run_status == CoroutineStatus::CO_RUNNABLE || m_run_status == CoroutineStatus::CO_SUSPEND);
    m_run_status = CoroutineStatus::CO_RUNNING;
#ifdef BBT_COROUTINE_STRINGENT_DEBUG
    g_bbt_dbgmgr->OnEvent_ResumeCo(this);
#endif

    auto& ext = m_storage.external;
    auto* rt = ext.runtime;
    Assert(rt != nullptr && ext.ops != nullptr && ext.state != nullptr);

    ExternalResumeInput input{};
    input.id = m_id;
    input.worker_id = worker_id;
    input.cancel_requested = IsCancelRequested();

    if (!rt->started) {
        rt->started = true;
        if (IsCancelRequested()) {
            rt->destroy_reason = ExternalDestroyReason::CancelledBeforeRun;
            _FinalizeExternal(worker_id);
            return;
        }
        if (ext.ops->init_on_worker != nullptr) {
            std::exception_ptr init_err;
            bool ok = false;
            {
                ScopedExecutionDomain domain(ExecutionDomain::ExternalCoroutine, this);
                ok = ext.ops->init_on_worker(ext.state, init_err);
            }
            if (!ok) {
                rt->destroy_reason = ExternalDestroyReason::Failed;
                AssignErrorMessageNoexcept(rt->error_message, "external context init failed");
                rt->error_exception = init_err;
                _FinalizeExternal(worker_id);
                return;
            }
        }
        rt->context_constructed = true;
        input.reason = ExternalResumeReason::FirstRun;
    } else if (rt->active_wait_op != nullptr) {
        if (rt->active_timer)
            g_bbt_poller->DeferDestroyEvent(std::move(rt->active_timer));
        auto wake_payload = std::move(rt->last_wake_payload);
        rt->last_wake_payload.reset();

        ExternalWakeStep step = ExternalWakeStep::Deliver;
        try {
            step = rt->active_wait_op->OnWake(*this, m_last_resume_event, std::move(wake_payload), input);
        } catch (...) {
            input.reason = ExternalResumeReason::WaitFailed;
            input.error_code = -1;
            input.error_exception = std::current_exception();
            step = ExternalWakeStep::Deliver;
        }
        if (step == ExternalWakeStep::Rearm) {
            const bool park = _ArmExternalWaitOp(worker_id);
            m_yield_disposition = park ? CoroutineYieldDisposition::EVENT_WAIT : CoroutineYieldDisposition::READY;
            m_run_status = CoroutineStatus::CO_SUSPEND;
#ifdef BBT_COROUTINE_STRINGENT_DEBUG
            g_bbt_dbgmgr->OnEvent_YieldCo(this);
#endif
            return;
        }
        rt->active_wait_op.reset();
        input.id = m_id;
        input.worker_id = worker_id;
        input.cancel_requested = IsCancelRequested();
    } else if (rt->has_pending_input) {
        input = std::move(rt->pending_input);
        rt->pending_input = ExternalResumeInput{};
        rt->has_pending_input = false;
        input.id = m_id;
        input.worker_id = worker_id;
        input.cancel_requested = IsCancelRequested();
    } else {
        input.reason = ExternalResumeReason::Yielded;
    }

    auto clear_input = [&]() noexcept {
        input.wait_result = ExternalWaitResult{};
        input.payload.reset();
    };

    ExternalAction action = ExternalAction::Complete();
    try {
        ScopedExecutionDomain domain(ExecutionDomain::ExternalCoroutine, this);
        action = ext.ops->resume(ext.state, input);
        clear_input();
    } catch (const std::exception& ex) {
        {
            ScopedExecutionDomain domain(ExecutionDomain::ExternalCoroutine, this);
            clear_input();
        }
        rt->destroy_reason = ExternalDestroyReason::Failed;
        AssignErrorMessageNoexcept(rt->error_message, ex.what());
        rt->error_exception = std::current_exception();
        _FinalizeExternal(worker_id);
        return;
    } catch (...) {
        {
            ScopedExecutionDomain domain(ExecutionDomain::ExternalCoroutine, this);
            clear_input();
        }
        rt->destroy_reason = ExternalDestroyReason::Failed;
        AssignErrorMessageNoexcept(rt->error_message, "uncaught exception in external Resume");
        rt->error_exception = std::current_exception();
        _FinalizeExternal(worker_id);
        return;
    }

    switch (action.GetKind()) {
    case ExternalAction::Kind::Ready:
        m_yield_disposition = CoroutineYieldDisposition::READY;
        m_run_status = CoroutineStatus::CO_SUSPEND;
#ifdef BBT_COROUTINE_STRINGENT_DEBUG
        g_bbt_dbgmgr->OnEvent_YieldCo(this);
#endif
        return;

    case ExternalAction::Kind::Wait: {
        auto op = ExternalSubmitHooks::ExtractWaitOp(action.WaitRequest());
        if (!op) {
            rt->pending_input = ExternalResumeInput{};
            rt->pending_input.id = m_id;
            rt->pending_input.worker_id = worker_id;
            rt->pending_input.reason = ExternalResumeReason::WaitFailed;
            rt->pending_input.error_code = -1;
            rt->has_pending_input = true;
            m_yield_disposition = CoroutineYieldDisposition::READY;
        } else {
            rt->active_wait_op = std::move(op);
            const bool park = _ArmExternalWaitOp(worker_id);
            m_yield_disposition = park ? CoroutineYieldDisposition::EVENT_WAIT : CoroutineYieldDisposition::READY;
        }
        m_run_status = CoroutineStatus::CO_SUSPEND;
#ifdef BBT_COROUTINE_STRINGENT_DEBUG
        g_bbt_dbgmgr->OnEvent_YieldCo(this);
#endif
        return;
    }

    case ExternalAction::Kind::Complete:
        rt->destroy_reason = ExternalDestroyReason::Completed;
        _FinalizeExternal(worker_id);
        return;

    case ExternalAction::Kind::Fail:
        rt->destroy_reason = ExternalDestroyReason::Failed;
        AssignErrorMessageNoexcept(rt->error_message, action.ErrorMessage().c_str());
        rt->error_exception = action.ErrorException();
        _FinalizeExternal(worker_id);
        return;
    }
}

ExternalWorkerPinStatus ExternalSubmitHooks::AcquirePin(ProcesserId target, ExternalWorkerPinToken& out_token) noexcept
{
    auto& scheduler = g_scheduler;
    if (!scheduler->IsInitialized())
        return ExternalWorkerPinStatus::NotInitialized;
    return static_cast<ExternalWorkerPinStatus>(scheduler->_AcquireExternalWorkerPin(target, out_token));
}

ExternalWorkerPinStatus ExternalSubmitHooks::ReleasePin(const ExternalWorkerPinToken& token) noexcept
{
    auto& scheduler = g_scheduler;
    if (!scheduler->IsInitialized())
        return ExternalWorkerPinStatus::NotInitialized;
    return static_cast<ExternalWorkerPinStatus>(scheduler->_ReleaseExternalWorkerPin(token));
}

} // namespace detail

ExternalWorkerPinStatus AcquireExternalWorkerPin(detail::ProcesserId target, ExternalWorkerPinToken& out_token) noexcept
{
    return detail::ExternalSubmitHooks::AcquirePin(target, out_token);
}

ExternalWorkerPinStatus ReleaseExternalWorkerPin(const ExternalWorkerPinToken& token) noexcept
{
    return detail::ExternalSubmitHooks::ReleasePin(token);
}

size_t GetExternalWorkerPinCount(detail::ProcesserId target) noexcept
{
    auto& reg = detail::PinRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    auto it = reg.pins.find(target);
    if (it == reg.pins.end())
        return 0;
    size_t count = 0;
    for (const auto& entry : it->second) {
        if (entry.active || entry.inflight_tasks > 0)
            ++count;
    }
    return count;
}

ExternalShrinkRestriction GetLastShrinkRestriction() noexcept
{
    return static_cast<ExternalShrinkRestriction>(
        detail::PinRegistry().last_shrink_restriction.load(std::memory_order_acquire));
}

bool ExternalCancelToken::RequestCancel() const noexcept
{
    auto cb = m_cb.lock();
    if (!cb)
        return false;
    std::shared_ptr<detail::CoPollEvent> await_event;
    {
        std::lock_guard<std::mutex> lock(cb->mutex);
        if (cb->terminal || cb->co == nullptr)
            return false;
        cb->cancel_requested.store(true, std::memory_order_release);
        cb->co->m_cancel_requested.store(true, std::memory_order_release);
        await_event = cb->co->_AwaitEvent();
    }
    if (await_event != nullptr)
        await_event->Interrupt(detail::POLL_EVENT_CANCELLED);
    return true;
}

bool ExternalCancelToken::IsCancelRequested() const noexcept
{
    auto cb = m_cb.lock();
    if (!cb)
        return false;
    return cb->cancel_requested.load(std::memory_order_acquire);
}

bool ExternalCancelToken::IsTerminal() const noexcept
{
    auto cb = m_cb.lock();
    if (!cb)
        return true;
    std::lock_guard<std::mutex> lock(cb->mutex);
    return cb->terminal;
}

int ExternalOneShotHandle::Notify() const noexcept
{
    auto state = m_state.lock();
    if (!state)
        return -1;
    std::shared_ptr<detail::CoPollEvent> ev;
    {
        detail::DriverWakeDeferral defer;
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->resolved)
            return -1;
        state->resolved = true;
        state->notified = true;
        if (!state->armed)
            return 0;
        ev = state->event.lock();
        if (!ev) {
            state->notified = false;
            return -1;
        }
        const int rc = ev->TriggerCustom();
        if (rc != 0)
            state->notified = false;
        return rc;
    }
}

int ExternalOneShotHandle::Notify(CoEventValue value) const noexcept
{
    auto state = m_state.lock();
    if (!state)
        return -1;
    std::shared_ptr<detail::CoPollEvent> ev;
    {
        detail::DriverWakeDeferral defer;
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->resolved)
            return -1;
        state->resolved = true;
        state->notified = true;
        state->payload = std::move(value);
        if (!state->armed)
            return 0;
        ev = state->event.lock();
        if (!ev) {
            state->notified = false;
            state->payload.reset();
            return -1;
        }
        const int rc = ev->TriggerCustom();
        if (rc != 0) {
            state->notified = false;
            state->payload.reset();
        }
        return rc;
    }
}

ExternalWaitResult::ExternalWaitResult(std::unique_ptr<detail::ExternalWaitResultData> data) noexcept
    : m_data(std::move(data))
{
}

ExternalWaitResult::ExternalWaitResult() noexcept = default;
ExternalWaitResult::~ExternalWaitResult() = default;
ExternalWaitResult::ExternalWaitResult(ExternalWaitResult&&) noexcept = default;
ExternalWaitResult& ExternalWaitResult::operator=(ExternalWaitResult&&) noexcept = default;

ExternalWaitRequest::ExternalWaitRequest(std::unique_ptr<detail::ExternalWaitOp> op) noexcept
    : m_op(std::move(op))
{
}

ExternalWaitRequest::ExternalWaitRequest() noexcept = default;
ExternalWaitRequest::~ExternalWaitRequest() = default;
ExternalWaitRequest::ExternalWaitRequest(ExternalWaitRequest&&) noexcept = default;
ExternalWaitRequest& ExternalWaitRequest::operator=(ExternalWaitRequest&&) noexcept = default;

ExternalWaitRequest ExternalWait::SleepUntil(Deadline deadline)
{
    return ExternalWaitRequest(std::make_unique<detail::SleepWaitOp>(deadline));
}

ExternalWaitRequest ExternalWait::SleepFor(std::chrono::milliseconds duration)
{
    const auto now = std::chrono::steady_clock::now();
    if (duration.count() <= 0)
        return ExternalWaitRequest(std::make_unique<detail::SleepWaitOp>(now));
    const auto max_delta = std::chrono::duration_cast<std::chrono::milliseconds>(Deadline::max() - now);
    if (duration >= max_delta)
        return ExternalWaitRequest(
            std::make_unique<detail::SleepWaitOp>(
                now + std::chrono::milliseconds(max_delta.count() > 0 ? max_delta.count() - 1 : 0)));
    return ExternalWaitRequest(std::make_unique<detail::SleepWaitOp>(now + duration));
}

ExternalWaitRequest ExternalWait::OneShot(ExternalOneShotHandle& out_handle, Deadline deadline)
{
    auto state = std::make_shared<detail::ExternalOneShotState>();
    out_handle = ExternalOneShotHandle(state);
    return ExternalWaitRequest(std::make_unique<detail::OneShotWaitOp>(std::move(state), deadline));
}

namespace detail {

int Scheduler::_AcquireExternalWorkerPin(ProcesserId target, ExternalWorkerPinToken& out_token) noexcept
{
    std::lock_guard<std::mutex> lifecycle_lock(m_lifecycle_mutex);
    Processer::SPtr proc;
    bool found_retiring = false;
    {
        std::lock_guard<std::mutex> map_lock(m_processer_map_mutex);
        auto it = m_processer_map.find(target);
        if (it != m_processer_map.end()) {
            proc = it->second;
        } else {
            for (const auto& record : m_workers) {
                if (record && record->m_processer && record->m_processer->GetId() == target) {
                    found_retiring = true;
                    break;
                }
            }
        }
    }
    if (proc == nullptr)
        return static_cast<int>(
            found_retiring ? ExternalWorkerPinStatus::TargetRetiring : ExternalWorkerPinStatus::InvalidTarget);
    if (proc->m_lifecycle.load(std::memory_order_acquire) != ProcesserLifecycleState::Active)
        return static_cast<int>(ExternalWorkerPinStatus::TargetRetiring);

    auto& reg = PinRegistry();
    const uint64_t gen = reg.next_generation.fetch_add(1, std::memory_order_relaxed);
    try {
        std::lock_guard<std::mutex> pin_lock(reg.mutex);
        reg.pins[target].push_back(PinEntry{gen, true, 0});
    } catch (...) {
        return static_cast<int>(ExternalWorkerPinStatus::ResourceExhausted);
    }
    out_token.worker_id = target;
    out_token.generation = gen;
    return static_cast<int>(ExternalWorkerPinStatus::Ok);
}

int Scheduler::_ReleaseExternalWorkerPin(const ExternalWorkerPinToken& token) noexcept
{
    if (!token.Valid())
        return static_cast<int>(ExternalWorkerPinStatus::StaleToken);

    std::lock_guard<std::mutex> lifecycle_lock(m_lifecycle_mutex);
    auto& reg = PinRegistry();
    std::lock_guard<std::mutex> pin_lock(reg.mutex);
    auto it = reg.pins.find(token.worker_id);
    if (it == reg.pins.end())
        return static_cast<int>(ExternalWorkerPinStatus::StaleToken);
    auto& list = it->second;
    for (auto entry_it = list.begin(); entry_it != list.end(); ++entry_it) {
        if (entry_it->generation == token.generation && entry_it->active) {
            entry_it->active = false;
            if (entry_it->inflight_tasks == 0)
                list.erase(entry_it);
            if (list.empty())
                reg.pins.erase(it);
            return static_cast<int>(ExternalWorkerPinStatus::Ok);
        }
    }
    return static_cast<int>(ExternalWorkerPinStatus::StaleToken);
}

const void* ExternalChannelWriteResultTypeTag() noexcept
{
    static const char kTag = 0;
    return &kTag;
}

const void* ExternalSelectResultTypeTag() noexcept
{
    static const char kTag = 0;
    return &kTag;
}

} // namespace detail

bool IsInExternalCoroutineContext() noexcept
{
    return detail::IsInExternalExecutionDomain();
}

bool IsOnSchedulerWorkerThread() noexcept
{
    return detail::IsInExternalExecutionDomain() || detail::Processer::TryGetLocalProcesser() != nullptr;
}

} // namespace bbt::co
