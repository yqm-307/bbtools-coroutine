/**
 * @file ExternalContextDetail.hpp
 * @brief 外部执行体与核心运行时之间的内部接缝：等待操作基类、执行域 TLS 与固定 Worker 归属表。
 * 仅供库内实现与四类共享原语包含，不作为公共稳定 ABI 暴露。
 */
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include <bbt/coroutine/ExternalContext.hpp>
#include <bbt/pollevent/Event.hpp>

namespace bbt::co::detail {

class Coroutine;
class CoPollEvent;

enum class ExecutionDomain : uint8_t {
    NativeHost = 0,
    NativeCoroutine = 1,
    ExternalCoroutine = 2,
};

/**
 * @brief 线程局部执行域守卫，区分原生宿主、有栈协程与外部执行体切片；退出和异常时恢复。
 */
class ScopedExecutionDomain final {
public:
    ScopedExecutionDomain(ExecutionDomain domain, Coroutine* external_co = nullptr) noexcept;
    ~ScopedExecutionDomain() noexcept;

    ScopedExecutionDomain(const ScopedExecutionDomain&) = delete;
    ScopedExecutionDomain& operator=(const ScopedExecutionDomain&) = delete;

private:
    ExecutionDomain m_prev_domain;
    Coroutine* m_prev_external_co;
    bool m_saved_enable_use_co{false};
    bool m_restore_enable_use_co{false};
};

ExecutionDomain CurrentExecutionDomain() noexcept;
bool IsInExternalExecutionDomain() noexcept;
Coroutine* CurrentExternalCoroutine() noexcept;

/**
 * @brief 复用原生 _ParkOperation 的独立定时源准备逻辑（只经 Interrupt 仲裁，不占等待位）。
 */
bool ArmOperationDeadline(
    const std::shared_ptr<CoPollEvent>& event,
    std::chrono::steady_clock::time_point deadline,
    std::shared_ptr<bbt::pollevent::Event>& timer);

/**
 * @brief 外部任务的弱引用控制块：终态先清 co 并置 terminal 再释放 Coroutine。
 */
struct ExternalControlBlock {
    std::mutex mutex;
    Coroutine* co{nullptr};
    CoroutineId id{BBT_COROUTINE_INVALID_COROUTINE_ID};
    bool terminal{false};
    std::atomic_bool cancel_requested{false};
};

/**
 * @brief 单轮一次性外部唤醒共享状态，确保早到/并发通知、取消与超时首胜线性化。
 */
struct ExternalOneShotState {
    std::mutex mutex;
    std::weak_ptr<CoPollEvent> event;
    bool armed{false};
    bool resolved{false};
    bool notified{false};
    std::optional<CoEventValue> payload;
};

enum class ExternalFastOutcome {
    NeedWait = 0,
    Completed = 1,
    Failed = 2,
};

enum class ExternalPublishOutcome {
    Armed = 0,
    Ready = 1,
    Failed = 2,
};

enum class ExternalWakeStep {
    Deliver = 0,
    Rearm = 1,
};

/**
 * @brief 内部多轮外部等待操作基类。
 *
 * 每轮等待独占一个 CoPollEvent 等待位；未进入等待就销毁时只释放已准备值，
 * 不发起 I/O 或触碰共享队列。
 */
struct ExternalWaitOp {
    virtual ~ExternalWaitOp() = default;

    /**
     * @brief 快路检查（预取消、过期、已就绪）；若直接决出结果则填充 out_input 并返回 Completed/Failed。
     */
    virtual ExternalFastOutcome TryFastComplete(Coroutine& co, ExternalResumeInput& out_input) = 0;

    /**
     * @brief 构造本轮待登记的 CoPollEvent（允许子类如 CoSignal::Registration）与绝对期限。
     */
    virtual std::shared_ptr<CoPollEvent>
    CreateEvent(Coroutine& co, std::chrono::steady_clock::time_point& out_deadline) = 0;

    /**
     * @brief 在事件已登记且定时源准备完成后发布到原语。
     * 返回 Armed 表示必须交给 CommitPark；Ready/Failed 表示同步决出结果并已写入 out_input
     * （运行时仍须先确认 event->UnRegist()==0 才能直接 READY，否则转 Armed 消费 PENDING 首胜）。
     */
    virtual ExternalPublishOutcome
    Publish(Coroutine& co, const std::shared_ptr<CoPollEvent>& event, ExternalResumeInput& out_input) = 0;

    /**
     * @brief 定时准备失败或发布前撤登记时的原语侧清理（可选）。
     */
    virtual void OnDisarm(Coroutine&) noexcept {}

    /**
     * @brief 收到事件恢复时先推进原语状态；未完成可返回 Rearm 以在不唤醒脚本的前提下发起下一轮。
     */
    virtual ExternalWakeStep OnWake(
        Coroutine& co, int resume_events, std::optional<CoEventValue> wake_payload, ExternalResumeInput& out_input) = 0;

protected:
    template <class Event = CoPollEvent>
    static std::shared_ptr<Event> MakeCustomEvent(Coroutine& co, std::function<bool(short)> on_interrupt = {});
};

/**
 * @brief 外部任务专有运行时数据，仅外部任务堆上持有，不常驻每条原生 Coroutine。
 */
struct ExternalRuntimeData {
    std::shared_ptr<ExternalControlBlock> control_block;
    ExternalPlacement placement{ExternalPlacement::AnyWorker};
    ProcesserId fixed_worker_id{BBT_COROUTINE_INVALID_PROCESSER_ID};
    uint64_t pin_generation{0};
    bool admitted{false};
    bool started{false};
    bool context_constructed{false};
    bool destroyed{false};
    bool has_pending_input{false};
    ExternalResumeInput pending_input;
    std::unique_ptr<ExternalWaitOp> active_wait_op;
    std::shared_ptr<bbt::pollevent::Event> active_timer;
    std::optional<CoEventValue> last_wake_payload;
    ExternalDestroyReason destroy_reason{ExternalDestroyReason::Completed};
    std::string error_message;
    std::exception_ptr error_exception;
    std::exception_ptr cleanup_exception;
    std::function<void(const ExternalCompletionInfo&)> on_complete;
};

/**
 * @brief 固定 Worker 归属注册表（仅供 Scheduler 与 ExternalContext 在 m_lifecycle_mutex 下访问）。
 */
bool ExternalPinHasWorkerPinnedLocked(ProcesserId worker_id) noexcept;
bool ExternalPinValidateAndTrackTaskLocked(const ExternalWorkerPinToken& token) noexcept;
void ExternalPinUntrackTask(ProcesserId worker_id, uint64_t generation) noexcept;
void ExternalPinSetLastShrinkRestriction(ExternalShrinkRestriction reason) noexcept;

} // namespace bbt::co::detail

#include <bbt/coroutine/detail/Coroutine.hpp>

namespace bbt::co::detail {

template <class Event>
inline std::shared_ptr<Event> ExternalWaitOp::MakeCustomEvent(Coroutine& co, std::function<bool(short)> on_interrupt)
{
    auto event = co._CreateCustomWait<Event>(std::move(on_interrupt));
    return event;
}

} // namespace bbt::co::detail
