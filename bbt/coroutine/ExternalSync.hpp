/**
 * @file ExternalSync.hpp
 * @brief 外部执行体与原生 C++ 共享的四类同步原语接入面：CoSignal、CoMutex、Chan<T,0/N> 与 CoSelect。
 *
 * 两侧直接操作同一组原语实例（无代理通道、无转发协程、无第二套选胜仲裁），
 * 复用统一单等待位与 CoPollEvent 交接协议。本头为显式可选引入，不影响纯 C++ 既有调用与 ABI。
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <random>
#include <stdexcept>
#include <utility>
#include <vector>

#include <bbt/coroutine/ExternalContext.hpp>
#include <bbt/coroutine/detail/ExternalContextDetail.hpp>
#include <bbt/coroutine/stats/detail/BaseStatsCounters.hpp>
#include <bbt/coroutine/sync/Chan.hpp>
#include <bbt/coroutine/sync/CoMutex.hpp>
#include <bbt/coroutine/sync/CoSelect.hpp>
#include <bbt/coroutine/sync/CoSignal.hpp>

namespace bbt::co {

class ExternalMutexLease;

/**
 * @brief 外部互斥锁立即尝试结果。
 */
enum class ExternalMutexTryStatus {
    Acquired = 0,
    Busy = 1,
    ReentryRejected = 2,
    InvalidContext = 3,
    InvalidMutex = 4,
};

/**
 * @brief 外部持锁记录释放结果。
 */
enum class ExternalMutexUnlockStatus {
    Ok = 0,
    WrongCoroutine = 1,
    AlreadyReleased = 2,
    InvalidLease = 3,
};

/**
 * @brief 外部通道读写操作终态。
 */
enum class ExternalChannelStatus {
    Ok = 0,
    Closed = 1,
    TimedOut = 2,
    Cancelled = 3,
    Unavailable = 4,
    Failed = 5,
};

/**
 * @brief 外部多路选择终态。
 */
enum class ExternalSelectStatus {
    Selected = 0,
    Default = 1,
    TimedOut = 2,
    Cancelled = 3,
    Failed = 4,
};

namespace detail {

struct ExternalSyncAccess {
    class SignalWaitOp;

    static std::mutex& MutexLock(sync::CoMutex& mutex) noexcept;
    static sync::CoMutexStatus MutexStatus(const sync::CoMutex& mutex) noexcept;
    static void MutexEnqueueWaiter(sync::CoMutex& mutex, const std::shared_ptr<CoPollEvent>& event);
    static void MutexNotifyOneLocked(sync::CoMutex& mutex);
    static void MutexMarkExternalLocked(sync::CoMutex& mutex, CoroutineId owner_id) noexcept;
    static void MutexMarkExternalUnlocked(sync::CoMutex& mutex) noexcept;
    static ExternalMutexLease
    MakeMutexLease(sync::CoMutex::SPtr mutex, CoroutineId owner_id, uint64_t generation) noexcept;

    template <class TItem, int Max> struct ChanTraits {
        using Core = sync::ChannelCore<TItem, Max>;
        using Attempt = typename Core::Attempt;
        using Mode = typename Core::Mode;
        using State = typename Core::State;
        using Operation = typename Core::Operation;
        using Op = typename Core::Op;
        using Queue = typename Core::Queue;
        using Value = typename Core::Value;

        static Op MakeOp(
            bool sending,
            Value& value,
            Deadline deadline,
            std::vector<Value>* batch = nullptr,
            bool drain_on_close = false)
        {
            return std::make_shared<Operation>(sending, value, deadline, batch, drain_on_close);
        }
    };

    template <class TItem, int Max>
    static std::shared_ptr<sync::ChannelCore<TItem, Max>> ChanCore(const sync::Chan<TItem, Max>& ch) noexcept
    {
        return ch.m_core;
    }

    template <class TItem, int Max>
    static typename sync::ChannelCore<TItem, Max>::Attempt ChanAdmit(
        sync::ChannelCore<TItem, Max>& core,
        typename sync::ChannelCore<TItem, Max>::Operation& op,
        const typename sync::ChannelCore<TItem, Max>::Op& owned,
        Coroutine* co,
        typename sync::ChannelCore<TItem, Max>::Mode mode,
        const std::shared_ptr<CoPollEvent>& wait,
        typename sync::ChannelCore<TItem, Max>::Queue* prepared = nullptr)
    {
        return core.Admit(op, owned, co, mode, wait, prepared);
    }

    template <class TItem, int Max>
    static bool ChanResolve(
        sync::ChannelCore<TItem, Max>& core,
        const typename sync::ChannelCore<TItem, Max>::Op& op,
        typename sync::ChannelCore<TItem, Max>::State state)
    {
        return core.Resolve(op, state);
    }

    template <class TItem, int Max>
    static typename sync::ChannelCore<TItem, Max>::State
    ChanReadState(sync::ChannelCore<TItem, Max>& core, const typename sync::ChannelCore<TItem, Max>::Op& op)
    {
        return core.ReadState(op);
    }

    template <class TItem, int Max>
    static void ChanFinish(
        sync::ChannelCore<TItem, Max>& core,
        typename sync::ChannelCore<TItem, Max>::Operation& receiver,
        typename sync::ChannelCore<TItem, Max>::State state) noexcept
    {
        core.FinishExternal(receiver, state);
    }

    template <class TItem, int Max>
    static typename sync::ChannelCore<TItem, Max>::State ChanRecordSelected(
        sync::ChannelCore<TItem, Max>& core, const typename sync::ChannelCore<TItem, Max>::Op& op, bool immediate)
    {
        return core._RecordSelected(op, immediate);
    }

    template <class TItem, int Max>
    static typename sync::ChannelCore<TItem, Max>::State ChanRecordCompletedSendOrNonMatchedRecv(
        sync::ChannelCore<TItem, Max>& core,
        const typename sync::ChannelCore<TItem, Max>::Op& op,
        bool sending,
        bool immediate)
    {
        std::lock_guard<std::mutex> lock(core.m_mutex);
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
        op->diag_wait.End();
#endif
        auto state = op->state;
        if (sending && immediate
            && (state == sync::ChannelCore<TItem, Max>::State::Matched
                || state == sync::ChannelCore<TItem, Max>::State::Failed)) {
            state = sync::ChannelCore<TItem, Max>::State::Completed;
        }
        if (sending || state != sync::ChannelCore<TItem, Max>::State::Matched)
            core._RecordResultLocked(sending, state, op->blocked);
        return state;
    }

    template <class TItem, int Max>
    static ExternalChannelStatus
    MapChannelState(typename sync::ChannelCore<TItem, Max>::State state, bool sending, bool immediate) noexcept
    {
        using State = typename sync::ChannelCore<TItem, Max>::State;
        if (sending && immediate && (state == State::Matched || state == State::Failed))
            return ExternalChannelStatus::Ok;
        switch (state) {
        case State::Completed:
        case State::Matched:
            return ExternalChannelStatus::Ok;
        case State::Closed:
            return ExternalChannelStatus::Closed;
        case State::TimedOut:
            return ExternalChannelStatus::TimedOut;
        case State::Cancelled:
            return ExternalChannelStatus::Cancelled;
        case State::Unavailable:
            return ExternalChannelStatus::Unavailable;
        default:
            return ExternalChannelStatus::Failed;
        }
    }
};

} // namespace detail

/**
 * @brief 外部任务绑定的一次性互斥锁持有记录（move-only）。
 *
 * 绑定锁实例、持锁任务 ID 与本次获取代次：显式 Unlock() 仅允许由所属外部任务调用，
 * 错协程调用返回 WrongCoroutine，重复释放返回 AlreadyReleased。
 * 若因脚本抛错、交付失败或执行域关闭未显式释放，析构在所属执行域自动释放一次并唤醒后继。
 */
class ExternalMutexLease {
public:
    ExternalMutexLease() noexcept = default;
    ~ExternalMutexLease() noexcept;
    ExternalMutexLease(ExternalMutexLease&& other) noexcept;
    ExternalMutexLease& operator=(ExternalMutexLease&& other) noexcept;
    ExternalMutexLease(const ExternalMutexLease&) = delete;
    ExternalMutexLease& operator=(const ExternalMutexLease&) = delete;

    bool Valid() const noexcept { return m_active && m_mutex != nullptr; }

    detail::CoroutineId OwnerId() const noexcept { return m_owner_id; }

    uint64_t Generation() const noexcept { return m_generation; }

    ExternalMutexUnlockStatus Unlock() noexcept;

private:
    friend struct detail::ExternalSyncAccess;
    ExternalMutexLease(sync::CoMutex::SPtr mutex, detail::CoroutineId owner_id, uint64_t generation) noexcept;
    void ReleaseOnDestroy() noexcept;

    sync::CoMutex::SPtr m_mutex;
    detail::CoroutineId m_owner_id{BBT_COROUTINE_INVALID_COROUTINE_ID};
    uint64_t m_generation{0};
    bool m_active{false};
};

/* -------------------- 1. CoSignal 外部等待 -------------------- */

/**
 * @brief 为外部执行体构造共享 CoSignal 等待请求；Notify() 可直接从任意线程或外部切片调用。
 */
ExternalWaitRequest ExternalWaitSignal(sync::CoSignal::SPtr signal, const WaitOptions& options = {});

/* -------------------- 2. CoMutex 外部获取与释放 -------------------- */

/**
 * @brief 外部执行体立即尝试加锁（不挂起）；同任务重入返回 ReentryRejected。
 */
ExternalMutexTryStatus TryLockExternalMutex(sync::CoMutex::SPtr mutex, ExternalMutexLease& out_lease) noexcept;

/**
 * @brief 外部执行体阻塞加锁请求；唤醒后重竞失败会自动重等，获锁时在 wait_result 中交付 ExternalMutexLease。
 */
ExternalWaitRequest ExternalWaitMutexLock(sync::CoMutex::SPtr mutex);

/**
 * @brief 外部执行体限时加锁请求；沿用原绝对 deadline，超时/取消时不占锁且不截断后继唤醒。
 */
ExternalWaitRequest ExternalWaitMutexTryLock(sync::CoMutex::SPtr mutex, Deadline deadline);

/* -------------------- 3. Chan<T, 0/N> 外部读写与受控交付 -------------------- */

/**
 * @brief 受控的一次性通道读交付对象（move-only）。
 *
 * 接收方完成转换后调用 Confirm() 结算成功（零缓冲阻塞/限时写者由此获得 0）；
 * 转换失败或放弃调用 Fail()（或析构自动 Fail()），零缓冲写者获得失败 -2 且值不回队，
 * 缓冲写已接纳完成不受反判。Confirm 与 Fail 互斥且至多执行一次。
 */
template <class TItem, int Max> class ExternalChannelDelivery {
    using Traits = detail::ExternalSyncAccess::ChanTraits<TItem, Max>;
    using Core = typename Traits::Core;
    using State = typename Traits::State;
    using Value = typename Traits::Value;
    using Op = typename Traits::Op;

public:
    ExternalChannelDelivery() noexcept = default;

    ExternalChannelDelivery(std::shared_ptr<Core> core, std::shared_ptr<Value> owned_value, Op op) noexcept
        : m_core(std::move(core))
        , m_owned_value(std::move(owned_value))
        , m_op(std::move(op))
        , m_settled(false)
    {
    }

    ~ExternalChannelDelivery() noexcept
    {
        if (!m_settled && m_core && m_op)
            Fail();
    }

    ExternalChannelDelivery(ExternalChannelDelivery&& other) noexcept
        : m_core(std::move(other.m_core))
        , m_owned_value(std::move(other.m_owned_value))
        , m_op(std::move(other.m_op))
        , m_settled(other.m_settled)
    {
        other.m_settled = true;
    }

    ExternalChannelDelivery& operator=(ExternalChannelDelivery&& other) noexcept
    {
        if (this == &other)
            return *this;
        if (!m_settled && m_core && m_op)
            Fail();
        m_core = std::move(other.m_core);
        m_owned_value = std::move(other.m_owned_value);
        m_op = std::move(other.m_op);
        m_settled = other.m_settled;
        other.m_settled = true;
        return *this;
    }

    ExternalChannelDelivery(const ExternalChannelDelivery&) = delete;
    ExternalChannelDelivery& operator=(const ExternalChannelDelivery&) = delete;

    bool Valid() const noexcept { return !m_settled && m_core != nullptr && m_owned_value && *m_owned_value; }

    const TItem& ValueRef() const
    {
        if (!Valid())
            throw std::logic_error("ExternalChannelDelivery is empty or already settled");
        return **m_owned_value;
    }

    TItem TakeValue()
    {
        if (!Valid())
            throw std::logic_error("ExternalChannelDelivery is empty or already settled");
        return std::move(**m_owned_value);
    }

    void Confirm() noexcept
    {
        if (m_settled || !m_core || !m_op)
            return;
        m_settled = true;
        detail::ExternalSyncAccess::ChanFinish(*m_core, *m_op, State::Completed);
        m_op.reset();
        m_owned_value.reset();
        m_core.reset();
    }

    void Fail() noexcept
    {
        if (m_settled || !m_core || !m_op)
            return;
        m_settled = true;
        detail::ExternalSyncAccess::ChanFinish(*m_core, *m_op, State::Failed);
        m_op.reset();
        m_owned_value.reset();
        m_core.reset();
    }

private:
    std::shared_ptr<Core> m_core;
    /* 声明早于 m_op：确保 m_op 先析构，避免 m_op->value 引用悬空。 */
    std::shared_ptr<Value> m_owned_value;
    Op m_op;
    bool m_settled{true};
};

template <class TItem, int Max> struct ExternalChannelReadResult {
    ExternalChannelStatus status{ExternalChannelStatus::Failed};
    std::optional<ExternalChannelDelivery<TItem, Max>> delivery;
};

struct ExternalChannelWriteResult {
    ExternalChannelStatus status{ExternalChannelStatus::Failed};
};

namespace detail {

const void* ExternalMutexLeaseTypeTag() noexcept;
const void* ExternalChannelWriteResultTypeTag() noexcept;
const void* ExternalSelectResultTypeTag() noexcept;

template <> struct ExternalWaitResultTypeTag<ExternalMutexLease> {
    static const void* Tag() noexcept { return ExternalMutexLeaseTypeTag(); }
};

template <> struct ExternalWaitResultTypeTag<ExternalChannelWriteResult> {
    static const void* Tag() noexcept { return ExternalChannelWriteResultTypeTag(); }
};

template <class TItem, int Max> class ExternalChanReadWaitOp final : public ExternalWaitOp {
    using ChanType = sync::Chan<TItem, Max>;
    using Traits = ExternalSyncAccess::ChanTraits<TItem, Max>;
    using Core = typename Traits::Core;
    using Attempt = typename Traits::Attempt;
    using Mode = typename Traits::Mode;
    using State = typename Traits::State;
    using Value = typename Traits::Value;
    using Operation = typename Traits::Operation;
    using Op = typename Traits::Op;

public:
    ExternalChanReadWaitOp(std::shared_ptr<ChanType> chan, Mode mode, Deadline deadline)
        : m_chan(std::move(chan))
        , m_core(m_chan ? ExternalSyncAccess::ChanCore(*m_chan) : nullptr)
        , m_mode(mode)
        , m_deadline(deadline)
        , m_owned_value(std::make_shared<Value>())
        , m_result_box(std::make_unique<TypedExternalWaitResultData<ExternalChannelReadResult<TItem, Max>>>())
    {
        if (m_core) {
            const bool drain_on_close = (mode == Mode::Blocking);
            m_op = Traits::MakeOp(
                false, *m_owned_value, mode == Mode::Timed ? deadline : Deadline::max(), nullptr, drain_on_close);
        }
    }

    ~ExternalChanReadWaitOp() override { CleanupUnsettled(); }

    ExternalFastOutcome TryFastComplete(Coroutine& co, ExternalResumeInput& out_input) override
    {
        if (!m_core || !m_op) {
            auto box = TakeResultBox();
            box->value.status = ExternalChannelStatus::Failed;
            out_input.reason = ExternalResumeReason::WaitFailed;
            out_input.error_code = -1;
            out_input.wait_result = ExternalSubmitHooks::MakeWaitResult(std::move(box));
            return ExternalFastOutcome::Failed;
        }
        const auto attempt = ExternalSyncAccess::ChanAdmit(*m_core, *m_op, m_op, &co, m_mode, {});
        if (attempt != Attempt::Register && attempt != Attempt::Arm) {
            PopulateResult(out_input);
            return ExternalFastOutcome::Completed;
        }
        return ExternalFastOutcome::NeedWait;
    }

    std::shared_ptr<CoPollEvent>
    CreateEvent(Coroutine& co, std::chrono::steady_clock::time_point& out_deadline) override
    {
        out_deadline = (m_mode == Mode::Timed) ? m_deadline : Deadline::max();
        std::weak_ptr<Core> weak_core(m_core);
        std::weak_ptr<Operation> weak_op(m_op);
        return MakeCustomEvent<CoPollEvent>(co, [weak_core, weak_op](short events) {
            auto core = weak_core.lock();
            auto op = weak_op.lock();
            return core && op
                   && ExternalSyncAccess::ChanResolve(
                       *core, op, events == POLL_EVENT_TIMEOUT ? State::TimedOut : State::Cancelled);
        });
    }

    ExternalPublishOutcome
    Publish(Coroutine& co, const std::shared_ptr<CoPollEvent>& event, ExternalResumeInput& out_input) override
    {
        const auto attempt = ExternalSyncAccess::ChanAdmit(*m_core, *m_op, m_op, &co, m_mode, event);
        if (attempt == Attempt::Park)
            return ExternalPublishOutcome::Armed;
        PopulateResult(out_input);
        return ExternalPublishOutcome::Ready;
    }

    void OnDisarm(Coroutine&) noexcept override { CleanupUnsettled(); }

    ExternalWakeStep
    OnWake(Coroutine&, int resume_events, std::optional<CoEventValue>, ExternalResumeInput& out_input) override
    {
        out_input.wake_events = resume_events;
        PopulateResult(out_input);
        return ExternalWakeStep::Deliver;
    }

private:
    std::unique_ptr<TypedExternalWaitResultData<ExternalChannelReadResult<TItem, Max>>> TakeResultBox()
    {
        if (m_result_box)
            return std::move(m_result_box);
        return std::make_unique<TypedExternalWaitResultData<ExternalChannelReadResult<TItem, Max>>>();
    }

    void PopulateResult(ExternalResumeInput& out_input)
    {
        /* 优先复用构造期预分配的结果载体，避免已配对的读结果在交接点因 OOM 抛错。 */
        auto box = TakeResultBox();
        const auto state =
            m_stats_recorded ? ExternalSyncAccess::ChanReadState(*m_core, m_op)
                             : ExternalSyncAccess::ChanRecordCompletedSendOrNonMatchedRecv(*m_core, m_op, false, false);
        m_stats_recorded = true;
        if (state == State::Matched) {
            m_delivered = true;
            box->value.status = ExternalChannelStatus::Ok;
            box->value.delivery.emplace(m_core, m_owned_value, m_op);
            out_input.reason = ExternalResumeReason::WaitCompleted;
        } else {
            box->value.status = ExternalSyncAccess::MapChannelState<TItem, Max>(state, false, false);
            if (state == State::TimedOut)
                out_input.reason = ExternalResumeReason::WaitTimedOut;
            else if (state == State::Cancelled)
                out_input.reason = ExternalResumeReason::WaitCancelled;
            else if (state == State::Closed)
                out_input.reason = ExternalResumeReason::WaitCompleted;
            else
                out_input.reason = ExternalResumeReason::WaitFailed;
        }
        out_input.wait_result = ExternalSubmitHooks::MakeWaitResult(std::move(box));
    }

    void CleanupUnsettled() noexcept
    {
        if (!m_core || !m_op || m_delivered)
            return;
        if (!ExternalSyncAccess::ChanResolve(*m_core, m_op, State::Unavailable)
            && ExternalSyncAccess::ChanReadState(*m_core, m_op) == State::Matched) {
            ExternalSyncAccess::ChanFinish(*m_core, *m_op, State::Failed);
            m_delivered = true;
        }
    }

    std::shared_ptr<ChanType> m_chan;
    std::shared_ptr<Core> m_core;
    Mode m_mode;
    Deadline m_deadline;
    std::shared_ptr<Value> m_owned_value;
    Op m_op;
    std::unique_ptr<TypedExternalWaitResultData<ExternalChannelReadResult<TItem, Max>>> m_result_box;
    bool m_delivered{false};
    bool m_stats_recorded{false};
};

template <class TItem, int Max> class ExternalChanWriteWaitOp final : public ExternalWaitOp {
    using ChanType = sync::Chan<TItem, Max>;
    using Traits = ExternalSyncAccess::ChanTraits<TItem, Max>;
    using Core = typename Traits::Core;
    using Attempt = typename Traits::Attempt;
    using Mode = typename Traits::Mode;
    using State = typename Traits::State;
    using Value = typename Traits::Value;
    using Operation = typename Traits::Operation;
    using Op = typename Traits::Op;

public:
    ExternalChanWriteWaitOp(std::shared_ptr<ChanType> chan, TItem item, Mode mode, Deadline deadline)
        : m_chan(std::move(chan))
        , m_core(m_chan ? ExternalSyncAccess::ChanCore(*m_chan) : nullptr)
        , m_mode(mode)
        , m_deadline(deadline)
        , m_owned_value(std::make_shared<Value>(std::make_unique<TItem>(std::move(item))))
        , m_result_box(std::make_unique<TypedExternalWaitResultData<ExternalChannelWriteResult>>())
    {
        if (m_core) {
            m_op = Traits::MakeOp(true, *m_owned_value, mode == Mode::Timed ? deadline : Deadline::max());
        }
    }

    ~ExternalChanWriteWaitOp() override { CleanupPending(); }

    ExternalFastOutcome TryFastComplete(Coroutine& co, ExternalResumeInput& out_input) override
    {
        if (!m_core || !m_op) {
            auto box = TakeResultBox();
            box->value.status = ExternalChannelStatus::Failed;
            out_input.reason = ExternalResumeReason::WaitFailed;
            out_input.error_code = -1;
            out_input.wait_result = ExternalSubmitHooks::MakeWaitResult(std::move(box));
            return ExternalFastOutcome::Failed;
        }
        const auto attempt = ExternalSyncAccess::ChanAdmit(*m_core, *m_op, m_op, &co, m_mode, {});
        if (attempt != Attempt::Register && attempt != Attempt::Arm) {
            PopulateResult(out_input);
            return ExternalFastOutcome::Completed;
        }
        return ExternalFastOutcome::NeedWait;
    }

    std::shared_ptr<CoPollEvent>
    CreateEvent(Coroutine& co, std::chrono::steady_clock::time_point& out_deadline) override
    {
        out_deadline = (m_mode == Mode::Timed) ? m_deadline : Deadline::max();
        std::weak_ptr<Core> weak_core(m_core);
        std::weak_ptr<Operation> weak_op(m_op);
        return MakeCustomEvent<CoPollEvent>(co, [weak_core, weak_op](short events) {
            auto core = weak_core.lock();
            auto op = weak_op.lock();
            return core && op
                   && ExternalSyncAccess::ChanResolve(
                       *core, op, events == POLL_EVENT_TIMEOUT ? State::TimedOut : State::Cancelled);
        });
    }

    ExternalPublishOutcome
    Publish(Coroutine& co, const std::shared_ptr<CoPollEvent>& event, ExternalResumeInput& out_input) override
    {
        const auto attempt = ExternalSyncAccess::ChanAdmit(*m_core, *m_op, m_op, &co, m_mode, event);
        if (attempt == Attempt::Park)
            return ExternalPublishOutcome::Armed;
        PopulateResult(out_input);
        return ExternalPublishOutcome::Ready;
    }

    void OnDisarm(Coroutine&) noexcept override { CleanupPending(); }

    ExternalWakeStep
    OnWake(Coroutine&, int resume_events, std::optional<CoEventValue>, ExternalResumeInput& out_input) override
    {
        out_input.wake_events = resume_events;
        PopulateResult(out_input);
        return ExternalWakeStep::Deliver;
    }

private:
    std::unique_ptr<TypedExternalWaitResultData<ExternalChannelWriteResult>> TakeResultBox()
    {
        if (m_result_box)
            return std::move(m_result_box);
        return std::make_unique<TypedExternalWaitResultData<ExternalChannelWriteResult>>();
    }

    void PopulateResult(ExternalResumeInput& out_input)
    {
        /* 复用在 ChanAdmit 前预分配的结果载体，保证不可逆提交成功的写入绝不因结果分配失败被误判为失败。 */
        auto box = TakeResultBox();
        const auto state =
            m_stats_recorded ? ExternalSyncAccess::ChanReadState(*m_core, m_op)
                             : ExternalSyncAccess::ChanRecordCompletedSendOrNonMatchedRecv(*m_core, m_op, true, false);
        m_stats_recorded = true;
        box->value.status = ExternalSyncAccess::MapChannelState<TItem, Max>(state, true, false);
        if (state == State::TimedOut)
            out_input.reason = ExternalResumeReason::WaitTimedOut;
        else if (state == State::Cancelled)
            out_input.reason = ExternalResumeReason::WaitCancelled;
        else if (state == State::Completed || state == State::Closed)
            out_input.reason = ExternalResumeReason::WaitCompleted;
        else
            out_input.reason = ExternalResumeReason::WaitFailed;
        out_input.wait_result = ExternalSubmitHooks::MakeWaitResult(std::move(box));
    }

    void CleanupPending() noexcept
    {
        if (m_core && m_op)
            ExternalSyncAccess::ChanResolve(*m_core, m_op, State::Unavailable);
    }

    std::shared_ptr<ChanType> m_chan;
    std::shared_ptr<Core> m_core;
    Mode m_mode;
    Deadline m_deadline;
    std::shared_ptr<Value> m_owned_value;
    Op m_op;
    std::unique_ptr<TypedExternalWaitResultData<ExternalChannelWriteResult>> m_result_box;
    bool m_stats_recorded{false};
};

} // namespace detail

template <class TItem, int Max>
ExternalChannelReadResult<TItem, Max> TryReadExternalChan(std::shared_ptr<sync::Chan<TItem, Max>> chan)
{
    ExternalChannelReadResult<TItem, Max> result;
    if (!chan) {
        result.status = ExternalChannelStatus::Failed;
        return result;
    }
    using Traits = detail::ExternalSyncAccess::ChanTraits<TItem, Max>;
    auto core = detail::ExternalSyncAccess::ChanCore(*chan);
    auto owned_value = std::make_shared<typename Traits::Value>();
    auto op = Traits::MakeOp(false, *owned_value, Deadline::max(), nullptr, false);
    auto* co = detail::CurrentExternalCoroutine();
    detail::ExternalSyncAccess::ChanAdmit(*core, *op, op, co, Traits::Mode::Immediate, {});
    const auto state = detail::ExternalSyncAccess::ChanRecordCompletedSendOrNonMatchedRecv(*core, op, false, true);
    if (state == Traits::State::Matched) {
        result.status = ExternalChannelStatus::Ok;
        result.delivery.emplace(std::move(core), std::move(owned_value), std::move(op));
    } else {
        result.status = detail::ExternalSyncAccess::MapChannelState<TItem, Max>(state, false, true);
    }
    return result;
}

template <class TItem, int Max>
ExternalChannelWriteResult TryWriteExternalChan(std::shared_ptr<sync::Chan<TItem, Max>> chan, TItem item)
{
    ExternalChannelWriteResult result;
    if (!chan) {
        result.status = ExternalChannelStatus::Failed;
        return result;
    }
    using Traits = detail::ExternalSyncAccess::ChanTraits<TItem, Max>;
    auto core = detail::ExternalSyncAccess::ChanCore(*chan);
    auto owned_value = std::make_shared<typename Traits::Value>(std::make_unique<TItem>(std::move(item)));
    auto op = Traits::MakeOp(true, *owned_value, Deadline::max());
    auto* co = detail::CurrentExternalCoroutine();
    detail::ExternalSyncAccess::ChanAdmit(*core, *op, op, co, Traits::Mode::Immediate, {});
    const auto state = detail::ExternalSyncAccess::ChanRecordCompletedSendOrNonMatchedRecv(*core, op, true, true);
    result.status = detail::ExternalSyncAccess::MapChannelState<TItem, Max>(state, true, true);
    return result;
}

template <class TItem, int Max> ExternalWaitRequest ExternalWaitChanRead(std::shared_ptr<sync::Chan<TItem, Max>> chan)
{
    using Traits = detail::ExternalSyncAccess::ChanTraits<TItem, Max>;
    return detail::ExternalSubmitHooks::MakeWaitRequest(
        std::make_unique<detail::ExternalChanReadWaitOp<TItem, Max>>(
            std::move(chan), Traits::Mode::Blocking, Deadline::max()));
}

template <class TItem, int Max>
ExternalWaitRequest ExternalWaitChanTryRead(std::shared_ptr<sync::Chan<TItem, Max>> chan, int timeout_ms)
{
    using Traits = detail::ExternalSyncAccess::ChanTraits<TItem, Max>;
    const auto deadline =
        timeout_ms > 0 ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms) : Deadline::max();
    return detail::ExternalSubmitHooks::MakeWaitRequest(
        std::make_unique<detail::ExternalChanReadWaitOp<TItem, Max>>(std::move(chan), Traits::Mode::Timed, deadline));
}

template <class TItem, int Max>
ExternalWaitRequest ExternalWaitChanWrite(std::shared_ptr<sync::Chan<TItem, Max>> chan, TItem item)
{
    using Traits = detail::ExternalSyncAccess::ChanTraits<TItem, Max>;
    return detail::ExternalSubmitHooks::MakeWaitRequest(
        std::make_unique<detail::ExternalChanWriteWaitOp<TItem, Max>>(
            std::move(chan), std::move(item), Traits::Mode::Blocking, Deadline::max()));
}

template <class TItem, int Max>
ExternalWaitRequest ExternalWaitChanTryWrite(std::shared_ptr<sync::Chan<TItem, Max>> chan, TItem item, int timeout_ms)
{
    using Traits = detail::ExternalSyncAccess::ChanTraits<TItem, Max>;
    const auto deadline =
        timeout_ms > 0 ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms) : Deadline::max();
    return detail::ExternalSubmitHooks::MakeWaitRequest(
        std::make_unique<detail::ExternalChanWriteWaitOp<TItem, Max>>(
            std::move(chan), std::move(item), Traits::Mode::Timed, deadline));
}

/* -------------------- 4. CoSelect 外部多路选择 -------------------- */

/**
 * @brief 单次外部多路选择的结果。
 *
 * status == Selected 时 index 为原始注册下标：
 * - closed == true 表示选中了已关闭通道（不交付残值，has_value == false）；
 * - has_value == true 表示读分支取得了值，delivery 中持有 ExternalChannelDelivery<T, Max>，
 *   调用方负责转换后 Confirm() 或 Fail()；未确认即析构自动 Fail()。
 */
struct ExternalSelectResult {
    ExternalSelectStatus status{ExternalSelectStatus::Failed};
    int index{-1};
    bool closed{false};
    bool has_value{false};
    ExternalWaitResult delivery;
};

namespace detail {

template <> struct ExternalWaitResultTypeTag<ExternalSelectResult> {
    static const void* Tag() noexcept { return ExternalSelectResultTypeTag(); }
};

struct ExternalSelectBranch {
    virtual ~ExternalSelectBranch() = default;
    virtual bool Valid() const noexcept = 0;
    virtual bool Probe(Coroutine* co, bool immediate) = 0;
    virtual bool PairWithReceipt(Coroutine* co, const std::shared_ptr<CoPollEvent>& wait) = 0;
    virtual void PrepareToPublish() = 0;
    virtual void Publish(Coroutine* co, const std::shared_ptr<CoPollEvent>& wait) = 0;
    virtual bool CompleteExternal(bool immediate, ExternalSelectResult& out) = 0;
};

template <class TItem, int Max> class ExternalSelectChanBranch final : public ExternalSelectBranch {
    using ChanType = sync::Chan<TItem, Max>;
    using Traits = ExternalSyncAccess::ChanTraits<TItem, Max>;
    using Core = typename Traits::Core;
    using Attempt = typename Traits::Attempt;
    using Mode = typename Traits::Mode;
    using State = typename Traits::State;
    using Value = typename Traits::Value;
    using Op = typename Traits::Op;
    using Queue = typename Traits::Queue;

public:
    ExternalSelectChanBranch(
        std::shared_ptr<ChanType> chan,
        const std::shared_ptr<sync::SelectChoice>& choice,
        int index,
        std::optional<TItem> write_val)
        : m_chan(std::move(chan))
        , m_core(m_chan ? ExternalSyncAccess::ChanCore(*m_chan) : nullptr)
        , m_is_write(write_val.has_value())
        , m_write_source(std::move(write_val))
        , m_owned_value(std::make_shared<Value>())
    {
        if (m_core) {
            m_op = Traits::MakeOp(m_is_write, *m_owned_value, sync::SelectChoice::Clock::time_point::max());
            m_op->choice = choice;
            m_op->index = index;
            if (!m_is_write)
                m_delivery_box = std::make_unique<TypedExternalWaitResultData<ExternalChannelDelivery<TItem, Max>>>();
        }
    }

    ~ExternalSelectChanBranch() override
    {
        if (!m_core || !m_op || m_delivered)
            return;
        if (!ExternalSyncAccess::ChanResolve(*m_core, m_op, State::Unavailable) && !m_is_write
            && ExternalSyncAccess::ChanReadState(*m_core, m_op) == State::Matched) {
            ExternalSyncAccess::ChanFinish(*m_core, *m_op, State::Failed);
            m_delivered = true;
        }
    }

    bool Valid() const noexcept override { return m_core != nullptr && m_op != nullptr; }

    bool Probe(Coroutine* co, bool immediate) override
    {
        if (!m_core || !m_op)
            return false;
        const auto mode = immediate ? Mode::Immediate : Mode::Blocking;
        auto attempt = ExternalSyncAccess::ChanAdmit(*m_core, *m_op, m_op, co, mode, {});
        if (attempt == Attempt::Prepare) {
            *m_owned_value = std::make_unique<TItem>(*m_write_source);
            attempt = ExternalSyncAccess::ChanAdmit(*m_core, *m_op, m_op, co, mode, {});
        }
        return attempt == Attempt::Arm;
    }

    bool PairWithReceipt(Coroutine* co, const std::shared_ptr<CoPollEvent>& wait) override
    {
        if (!m_core || !m_op)
            return false;
        Queue no_publication;
        return ExternalSyncAccess::ChanAdmit(*m_core, *m_op, m_op, co, Mode::Blocking, wait, &no_publication)
               == Attempt::Park;
    }

    void PrepareToPublish() override
    {
        if (!m_core || !m_op)
            return;
        if (m_is_write && !*m_owned_value && !m_core->IsClosed())
            *m_owned_value = std::make_unique<TItem>(*m_write_source);
        if (m_publication.empty())
            m_publication.push_back(m_op);
    }

    void Publish(Coroutine* co, const std::shared_ptr<CoPollEvent>& wait) override
    {
        if (!m_core || !m_op)
            return;
        ExternalSyncAccess::ChanAdmit(*m_core, *m_op, m_op, co, Mode::Blocking, wait, &m_publication);
    }

    bool CompleteExternal(bool immediate, ExternalSelectResult& out) override
    {
        if (!m_core || !m_op)
            return false;
        const auto state = ExternalSyncAccess::ChanRecordSelected(*m_core, m_op, immediate);
        if (!m_is_write && state == State::Matched) {
            /* 复用分支构造期预分配的交付载体，确保选胜移交后零堆分配且不丢失回执结算责任。 */
            auto box = m_delivery_box
                           ? std::move(m_delivery_box)
                           : std::make_unique<TypedExternalWaitResultData<ExternalChannelDelivery<TItem, Max>>>();
            box->value = ExternalChannelDelivery<TItem, Max>(m_core, m_owned_value, m_op);
            m_delivered = true;
            out.status = ExternalSelectStatus::Selected;
            out.closed = false;
            out.has_value = true;
            out.delivery = ExternalSubmitHooks::MakeWaitResult(std::move(box));
            return true;
        }
        if (state == State::Closed) {
            out.status = ExternalSelectStatus::Selected;
            out.closed = true;
            out.has_value = false;
            return true;
        }
        if (state == State::Completed || (immediate && (state == State::Matched || state == State::Failed))) {
            out.status = ExternalSelectStatus::Selected;
            out.closed = false;
            out.has_value = false;
            return true;
        }
        out.status = ExternalSelectStatus::Failed;
        return false;
    }

private:
    std::shared_ptr<ChanType> m_chan;
    std::shared_ptr<Core> m_core;
    bool m_is_write{false};
    std::optional<TItem> m_write_source;
    /* 声明早于 m_op，确保引用寿命覆盖 m_op。 */
    std::shared_ptr<Value> m_owned_value;
    Op m_op;
    Queue m_publication;
    std::unique_ptr<TypedExternalWaitResultData<ExternalChannelDelivery<TItem, Max>>> m_delivery_box;
    bool m_delivered{false};
};

class ExternalSelectWaitOp final : public ExternalWaitOp {
public:
    using BranchFactory =
        std::function<std::unique_ptr<ExternalSelectBranch>(const std::shared_ptr<sync::SelectChoice>&, int)>;

    ExternalSelectWaitOp(std::vector<BranchFactory> cases, int timeout_ms, bool has_default)
        : m_cases(std::move(cases))
        , m_timeout_ms(timeout_ms)
        , m_has_default(has_default)
        , m_result_box(std::make_unique<TypedExternalWaitResultData<ExternalSelectResult>>())
    {
    }

    ~ExternalSelectWaitOp() override
    {
        DisarmAll();
        if (m_initialized && !m_settled) {
            m_settled = true;
            RecordBaseStat(BaseStatsCounter::SelectFailed);
        }
    }

    ExternalFastOutcome TryFastComplete(Coroutine& co, ExternalResumeInput& out_input) override
    {
        if (!m_initialized) {
            m_initialized = true;
            RecordBaseStat(BaseStatsCounter::Select);
            if (m_cases.empty()) {
                m_settled = true;
                RecordBaseStat(BaseStatsCounter::SelectFailed);
                FillResult(out_input, ExternalSelectStatus::Failed, ExternalResumeReason::WaitFailed);
                return ExternalFastOutcome::Failed;
            }
            if (co.IsCancelRequested()) {
                m_settled = true;
                RecordBaseStat(BaseStatsCounter::SelectCancelled);
                FillResult(out_input, ExternalSelectStatus::Cancelled, ExternalResumeReason::WaitCancelled);
                return ExternalFastOutcome::Completed;
            }

            m_choice = std::make_shared<sync::SelectChoice>();
            m_order.resize(m_cases.size());
            std::iota(m_order.begin(), m_order.end(), 0);
            static thread_local std::mt19937 engine{std::random_device{}()};
            std::shuffle(m_order.begin(), m_order.end(), engine);

            m_branches.reserve(m_cases.size());
            for (size_t i = 0; i < m_cases.size(); ++i)
                m_branches.emplace_back(m_cases[i](m_choice, static_cast<int>(i)));
            m_cases.clear();

            for (const auto& branch : m_branches) {
                if (!branch || !branch->Valid()) {
                    DisarmAll();
                    m_settled = true;
                    RecordBaseStat(BaseStatsCounter::SelectFailed);
                    FillResult(out_input, ExternalSelectStatus::Failed, ExternalResumeReason::WaitFailed);
                    return ExternalFastOutcome::Failed;
                }
            }

            for (size_t pos = 0; pos < m_order.size(); ++pos) {
                auto& branch = m_branches[m_order[pos]];
                if (branch->Probe(&co, m_has_default)) {
                    m_pending_receipt_pos = static_cast<int>(pos);
                    return ExternalFastOutcome::NeedWait;
                }
                if (m_choice->Winner() != sync::SelectChoice::Pending || co.IsCancelRequested())
                    break;
            }

            if (m_choice->Winner() >= 0) {
                SettleWinner(out_input);
                return ExternalFastOutcome::Completed;
            }
            if (m_choice->Winner() == -1 || co.IsCancelRequested()) {
                DisarmAll();
                m_settled = true;
                RecordBaseStat(BaseStatsCounter::SelectCancelled);
                FillResult(out_input, ExternalSelectStatus::Cancelled, ExternalResumeReason::WaitCancelled);
                return ExternalFastOutcome::Completed;
            }
            if (m_has_default) {
                DisarmAll();
                m_settled = true;
                RecordBaseStat(BaseStatsCounter::SelectDefault);
                FillResult(out_input, ExternalSelectStatus::Default, ExternalResumeReason::WaitCompleted);
                return ExternalFastOutcome::Completed;
            }
            if (m_timeout_ms == 0) {
                DisarmAll();
                m_settled = true;
                RecordBaseStat(BaseStatsCounter::SelectTimedOut);
                FillResult(out_input, ExternalSelectStatus::TimedOut, ExternalResumeReason::WaitTimedOut);
                return ExternalFastOutcome::Completed;
            }
        }

        if (co.IsCancelRequested()) {
            DisarmAll();
            if (!m_settled) {
                m_settled = true;
                RecordBaseStat(BaseStatsCounter::SelectCancelled);
            }
            FillResult(out_input, ExternalSelectStatus::Cancelled, ExternalResumeReason::WaitCancelled);
            return ExternalFastOutcome::Completed;
        }

        /* 重入等待阶段（如配对回执对端在 Probe 后消失）先完成全部准备，避免发布中途抛错。 */
        for (const auto index : m_order)
            m_branches[index]->PrepareToPublish();
        m_deadline = m_timeout_ms < 0 ? Deadline::max()
                                      : std::chrono::steady_clock::now() + std::chrono::milliseconds(m_timeout_ms);
        return ExternalFastOutcome::NeedWait;
    }

    std::shared_ptr<CoPollEvent>
    CreateEvent(Coroutine& co, std::chrono::steady_clock::time_point& out_deadline) override
    {
        out_deadline = (m_pending_receipt_pos >= 0) ? Deadline::max() : m_deadline;
        std::weak_ptr<sync::SelectChoice> weak_choice(m_choice);
        return MakeCustomEvent<CoPollEvent>(co, [weak_choice](short) {
            auto active = weak_choice.lock();
            return active && active->Interrupt();
        });
    }

    ExternalPublishOutcome
    Publish(Coroutine& co, const std::shared_ptr<CoPollEvent>& event, ExternalResumeInput& out_input) override
    {
        if (m_pending_receipt_pos >= 0) {
            const size_t start_pos = static_cast<size_t>(m_pending_receipt_pos);
            m_pending_receipt_pos = -1;
            if (m_branches[m_order[start_pos]]->PairWithReceipt(&co, event))
                return ExternalPublishOutcome::Armed;

            for (size_t pos = start_pos + 1; pos < m_order.size(); ++pos) {
                if (m_choice->Winner() != sync::SelectChoice::Pending || co.IsCancelRequested())
                    break;
                auto& branch = m_branches[m_order[pos]];
                if (branch->Probe(&co, m_has_default)) {
                    if (branch->PairWithReceipt(&co, event))
                        return ExternalPublishOutcome::Armed;
                }
            }

            if (m_choice->Winner() >= 0) {
                SettleWinner(out_input);
                return ExternalPublishOutcome::Ready;
            }
            if (m_choice->Winner() == -1) {
                /* 取消/超时中断已通过 on_interrupt 锁存 PENDING，交给 CommitPark 统一结算。 */
                return ExternalPublishOutcome::Armed;
            }
            if (co.IsCancelRequested() || m_has_default || m_timeout_ms == 0) {
                /* 必须由本路径赢得 Interrupt 才能直接返回 Ready；若外部取消已先胜，转 Armed 由 OnWake 结算。 */
                if (!m_choice->Interrupt())
                    return ExternalPublishOutcome::Armed;
                DisarmAll();
                if (co.IsCancelRequested()) {
                    if (!m_settled) {
                        m_settled = true;
                        RecordBaseStat(BaseStatsCounter::SelectCancelled);
                    }
                    FillResult(out_input, ExternalSelectStatus::Cancelled, ExternalResumeReason::WaitCancelled);
                } else if (m_has_default) {
                    if (!m_settled) {
                        m_settled = true;
                        RecordBaseStat(BaseStatsCounter::SelectDefault);
                    }
                    FillResult(out_input, ExternalSelectStatus::Default, ExternalResumeReason::WaitCompleted);
                } else {
                    if (!m_settled) {
                        m_settled = true;
                        RecordBaseStat(BaseStatsCounter::SelectTimedOut);
                    }
                    FillResult(out_input, ExternalSelectStatus::TimedOut, ExternalResumeReason::WaitTimedOut);
                }
                return ExternalPublishOutcome::Ready;
            }

            /* 对端在 Probe→PairWithReceipt 间消失：切回多分支等待（重入以按 m_timeout_ms 装定时源）。 */
            m_rearm_after_probe = true;
            event->Trigger(POLL_EVENT_CUSTOM);
            return ExternalPublishOutcome::Armed;
        }

        m_choice->SetDeadline(m_deadline);
        for (const auto index : m_order) {
            if (m_choice->Winner() != sync::SelectChoice::Pending)
                break;
            m_branches[index]->Publish(&co, event);
        }
        return ExternalPublishOutcome::Armed;
    }

    void OnDisarm(Coroutine&) noexcept override
    {
        DisarmAll();
        if (!m_settled) {
            m_settled = true;
            RecordBaseStat(BaseStatsCounter::SelectFailed);
        }
    }

    ExternalWakeStep
    OnWake(Coroutine& co, int resume_events, std::optional<CoEventValue>, ExternalResumeInput& out_input) override
    {
        out_input.wake_events = resume_events;
        if (m_rearm_after_probe) {
            m_rearm_after_probe = false;
            if (m_choice && m_choice->Winner() == sync::SelectChoice::Pending && !co.IsCancelRequested()
                && !(resume_events & POLL_EVENT_CANCELLED)) {
                return ExternalWakeStep::Rearm;
            }
        }

        const int winner = m_choice ? m_choice->Winner() : -1;
        if (winner >= 0) {
            SettleWinner(out_input);
            return ExternalWakeStep::Deliver;
        }

        DisarmAll();
        if (co.IsCancelRequested() || (resume_events & POLL_EVENT_CANCELLED)) {
            if (!m_settled) {
                m_settled = true;
                RecordBaseStat(BaseStatsCounter::SelectCancelled);
            }
            FillResult(out_input, ExternalSelectStatus::Cancelled, ExternalResumeReason::WaitCancelled);
        } else if (m_timeout_ms > 0 && (resume_events & POLL_EVENT_TIMEOUT)) {
            if (!m_settled) {
                m_settled = true;
                RecordBaseStat(BaseStatsCounter::SelectTimedOut);
            }
            FillResult(out_input, ExternalSelectStatus::TimedOut, ExternalResumeReason::WaitTimedOut);
        } else {
            if (!m_settled) {
                m_settled = true;
                RecordBaseStat(BaseStatsCounter::SelectFailed);
            }
            FillResult(out_input, ExternalSelectStatus::Failed, ExternalResumeReason::WaitFailed);
        }
        return ExternalWakeStep::Deliver;
    }

private:
    std::unique_ptr<TypedExternalWaitResultData<ExternalSelectResult>> TakeResultBox()
    {
        if (m_result_box)
            return std::move(m_result_box);
        return std::make_unique<TypedExternalWaitResultData<ExternalSelectResult>>();
    }

    void SettleWinner(ExternalResumeInput& out_input)
    {
        const int winner = m_choice ? m_choice->Winner() : -1;
        if (winner < 0 || static_cast<size_t>(winner) >= m_branches.size()) {
            DisarmAll();
            if (!m_settled) {
                m_settled = true;
                RecordBaseStat(BaseStatsCounter::SelectFailed);
            }
            FillResult(out_input, ExternalSelectStatus::Failed, ExternalResumeReason::WaitFailed);
            return;
        }
        auto selected = std::move(m_branches[static_cast<size_t>(winner)]);
        /* 立刻撤除全部落败分支订阅并结算异常匹配回执。 */
        m_branches.clear();

        /* 复用在 Probe/Publish 前预分配的结果载体，确保已胜出分支零堆分配完成结果封装。 */
        auto box = TakeResultBox();
        box->value.index = winner;
        const bool ok = selected->CompleteExternal(m_has_default, box->value);
        if (!m_settled) {
            m_settled = true;
            RecordBaseStat(ok ? BaseStatsCounter::SelectCompleted : BaseStatsCounter::SelectFailed);
        }
        out_input.reason = ok ? ExternalResumeReason::WaitCompleted : ExternalResumeReason::WaitFailed;
        out_input.wait_result = ExternalSubmitHooks::MakeWaitResult(std::move(box));
    }

    void FillResult(ExternalResumeInput& out_input, ExternalSelectStatus status, ExternalResumeReason reason)
    {
        auto box = TakeResultBox();
        box->value.status = status;
        out_input.reason = reason;
        out_input.wait_result = ExternalSubmitHooks::MakeWaitResult(std::move(box));
    }

    void DisarmAll() noexcept
    {
        if (m_choice)
            m_choice->Interrupt();
        m_branches.clear();
        m_cases.clear();
    }

    std::vector<BranchFactory> m_cases;
    int m_timeout_ms{-1};
    bool m_has_default{false};
    std::unique_ptr<TypedExternalWaitResultData<ExternalSelectResult>> m_result_box;
    bool m_initialized{false};
    bool m_rearm_after_probe{false};
    bool m_settled{false};
    int m_pending_receipt_pos{-1};
    Deadline m_deadline{Deadline::max()};
    std::shared_ptr<sync::SelectChoice> m_choice;
    std::vector<size_t> m_order;
    std::vector<std::unique_ptr<ExternalSelectBranch>> m_branches;
};

} // namespace detail

/**
 * @brief 单次调用独占的外部多路选择构造器（不可跨协程复用）。
 */
class ExternalSelectBuilder {
public:
    ExternalSelectBuilder() = default;
    ExternalSelectBuilder(ExternalSelectBuilder&&) noexcept = default;
    ExternalSelectBuilder& operator=(ExternalSelectBuilder&&) noexcept = default;
    ExternalSelectBuilder(const ExternalSelectBuilder&) = delete;
    ExternalSelectBuilder& operator=(const ExternalSelectBuilder&) = delete;

    template <class TItem, int Max> ExternalSelectBuilder& CaseRead(std::shared_ptr<sync::Chan<TItem, Max>> ch)
    {
        m_cases.emplace_back([chan = std::move(ch)](const std::shared_ptr<sync::SelectChoice>& choice, int index) {
            return std::make_unique<detail::ExternalSelectChanBranch<TItem, Max>>(
                chan, choice, index, std::optional<TItem>{});
        });
        return *this;
    }

    template <class TItem, int Max>
    ExternalSelectBuilder& CaseWrite(std::shared_ptr<sync::Chan<TItem, Max>> ch, TItem value)
    {
        m_cases.emplace_back([chan = std::move(ch), val = std::move(value)](
                                 const std::shared_ptr<sync::SelectChoice>& choice, int index) mutable {
            return std::make_unique<detail::ExternalSelectChanBranch<TItem, Max>>(
                chan, choice, index, std::optional<TItem>(val));
        });
        return *this;
    }

    ExternalSelectBuilder& CaseTimeout(int ms) noexcept
    {
        m_timeout_ms = ms;
        return *this;
    }

    ExternalSelectBuilder& Default() noexcept
    {
        m_has_default = true;
        return *this;
    }

    ExternalWaitRequest BuildWaitRequest()
    {
        return detail::ExternalSubmitHooks::MakeWaitRequest(
            std::make_unique<detail::ExternalSelectWaitOp>(std::move(m_cases), m_timeout_ms, m_has_default));
    }

private:
    std::vector<detail::ExternalSelectWaitOp::BranchFactory> m_cases;
    int m_timeout_ms{-1};
    bool m_has_default{false};
};

} // namespace bbt::co
