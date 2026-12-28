/**
 * @file ExternalContext.hpp
 * @brief 外部协程执行体的公共接入面：返回式执行契约、可选固定 Worker 归属、取消凭证与等待请求。
 *
 * 外部执行体复用核心 Coroutine 调度实体、CFS 队列与单等待位，不申请原生协程栈。
 * 同一 VM 的多个外部协程应共享同一个固定 Worker 归属凭证，并由所属 Worker 串行执行；
 * 外部切片内原语通过显式等待请求交还调度器，不得调用仅限有栈协程的挂起接口。
 */
#pragma once

#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>

#include <bbt/coroutine/detail/Define.hpp>
#include <bbt/coroutine/sync/CoEventValue.hpp>
#include <bbt/coroutine/object/CoRuntimeOnly.hpp>
#include <bbt/coroutine/sync/WaitTypes.hpp>

namespace bbt::co {

namespace detail {
struct ExternalControlBlock;
struct ExternalOneShotState;
struct ExternalWaitOp;
struct ExternalWaitResultData;
struct ExternalOps;
struct ExternalSubmitHooks;
} // namespace detail

/**
 * @brief 外部执行体的调度归属约束。
 */
enum class ExternalPlacement {
    AnyWorker = 0,
    FixedWorker = 1,
};

/**
 * @brief 单次恢复进入外部执行体的原因。
 */
enum class ExternalResumeReason {
    FirstRun = 0,
    Yielded = 1,
    WaitCompleted = 2,
    WaitTimedOut = 3,
    WaitCancelled = 4,
    WaitFailed = 5,
};

/**
 * @brief 外部执行体进入终态并触发 Destroy 时的原因。
 */
enum class ExternalDestroyReason {
    Completed = 0,
    Failed = 1,
    CancelledBeforeRun = 2,
    DomainShutdown = 3,
};

/**
 * @brief 固定 Worker 归属凭证的申请与释放状态。
 */
enum class ExternalWorkerPinStatus {
    Ok = 0,
    NotInitialized = 1,
    InvalidTarget = 2,
    TargetRetiring = 3,
    StaleToken = 4,
    ResourceExhausted = 5,
};

/**
 * @brief 最近一次缩容受限的细分原因（不改变既有 ProcesserResizeResult 枚举值）。
 */
enum class ExternalShrinkRestriction {
    None = 0,
    DriverBound = 1,
    ExternalPin = 2,
    SelfRetire = 3,
    RetireLimit = 4,
};

/**
 * @brief 带代次的固定 Worker 归属凭证。
 *
 * 由 AcquireExternalWorkerPin 在与退役互斥的线性化点取得，持有至外部域清理完毕后经
 * ReleaseExternalWorkerPin 释放；过期或旧代凭证不得解除新代绑定。
 */
struct ExternalWorkerPinToken {
    detail::ProcesserId worker_id{BBT_COROUTINE_INVALID_PROCESSER_ID};
    uint64_t generation{0};

    bool Valid() const noexcept { return worker_id != BBT_COROUTINE_INVALID_PROCESSER_ID && generation != 0; }
};

/**
 * @brief 申请指定已登记活动 Worker 的外部归属凭证。
 * 失败时不修改 out_token。
 */
ExternalWorkerPinStatus
AcquireExternalWorkerPin(detail::ProcesserId target, ExternalWorkerPinToken& out_token) noexcept;

/**
 * @brief 按精确同代凭证释放外部归属；若仍有已接纳的固定任务在途，则先封口新提交，
 * 直至最后一个固定任务在所属 Worker 结算后才恢复该 Worker 的缩容资格。
 */
ExternalWorkerPinStatus ReleaseExternalWorkerPin(const ExternalWorkerPinToken& token) noexcept;

/**
 * @brief 查询指定 Worker 当前生效的外部归属计数（含已释放但仍在排空在途任务的归属）。
 */
size_t GetExternalWorkerPinCount(detail::ProcesserId target) noexcept;

/**
 * @brief 查询最近一次缩容尝试记录的受限原因（区分驱动绑定与外部归属绑定）。
 */
ExternalShrinkRestriction GetLastShrinkRestriction() noexcept;

/**
 * @brief 查询当前线程是否处于外部执行体切片（ExternalCoroutine）执行域。
 */
bool IsInExternalCoroutineContext() noexcept;

/**
 * @brief 查询当前线程是否为调度器 Worker 线程（含原生协程、外部执行体切片与 Worker 驱动回调）。
 * 同步等待目标 Worker 完成的宿主入口不得在此类线程上调用，否则会形成自等待死锁。
 */
bool IsOnSchedulerWorkerThread() noexcept;

/**
 * @brief 外部任务的弱引用取消凭证，不延寿任务状态或 VM。
 */
class ExternalCancelToken {
public:
    ExternalCancelToken() noexcept = default;

    bool Valid() const noexcept { return m_id != BBT_COROUTINE_INVALID_COROUTINE_ID; }

    detail::CoroutineId Id() const noexcept { return m_id; }

    /**
     * @brief 协作式请求取消；活跃时置位并在锁外中断当前等待，终态后返回 false。
     */
    bool RequestCancel() const noexcept;

    bool IsCancelRequested() const noexcept;
    bool IsTerminal() const noexcept;

private:
    friend struct detail::ExternalSubmitHooks;

    ExternalCancelToken(detail::CoroutineId id, std::weak_ptr<detail::ExternalControlBlock> cb) noexcept
        : m_id(id)
        , m_cb(std::move(cb))
    {
    }

    detail::CoroutineId m_id{BBT_COROUTINE_INVALID_COROUTINE_ID};
    std::weak_ptr<detail::ExternalControlBlock> m_cb;
};

/**
 * @brief 单轮一次性外部唤醒凭证，绑定单次等待轮次。
 *
 * 线程安全、可在通知线程安全析构、不保活 VM 或任务对象；轮次结束、取消或超时后
 * 迟到通知返回非零并自行释放数据，不会唤醒下一轮等待。
 */
class ExternalOneShotHandle {
public:
    ExternalOneShotHandle() noexcept = default;

    bool Valid() const noexcept { return !m_state.expired(); }

    int Notify() const noexcept;
    int Notify(CoEventValue value) const noexcept;

private:
    friend class ExternalWait;

    explicit ExternalOneShotHandle(std::weak_ptr<detail::ExternalOneShotState> state) noexcept
        : m_state(std::move(state))
    {
    }

    std::weak_ptr<detail::ExternalOneShotState> m_state;
};

/**
 * @brief 一次等待返回给外部执行体的类型化结果载体。
 *
 * 生命周期仅覆盖本次 Resume 调用，由运行时在交还控制权时拥有；
 * 如携带通道交付对象，调用方应在 Resume 内移走或就地完成确认/拒绝。
 */
class ExternalWaitResult {
public:
    ExternalWaitResult() noexcept;
    ~ExternalWaitResult();
    ExternalWaitResult(ExternalWaitResult&&) noexcept;
    ExternalWaitResult& operator=(ExternalWaitResult&&) noexcept;
    ExternalWaitResult(const ExternalWaitResult&) = delete;
    ExternalWaitResult& operator=(const ExternalWaitResult&) = delete;

    bool HasData() const noexcept { return m_data != nullptr; }

    template <class T> T* TryGet() noexcept;

    template <class T> const T* TryGet() const noexcept;

private:
    friend struct detail::ExternalWaitResultData;
    friend struct detail::ExternalSubmitHooks;
    explicit ExternalWaitResult(std::unique_ptr<detail::ExternalWaitResultData> data) noexcept;

    std::unique_ptr<detail::ExternalWaitResultData> m_data;
};

/**
 * @brief 只能移交一次的外部等待请求，仅由库提供的类型化原语入口构造。
 *
 * 未交由运行时消费即析构时只释放已准备的值，不发起 I/O、不入资源队列、不触碰调度器。
 */
class ExternalWaitRequest {
public:
    ExternalWaitRequest() noexcept;
    ~ExternalWaitRequest();
    ExternalWaitRequest(ExternalWaitRequest&&) noexcept;
    ExternalWaitRequest& operator=(ExternalWaitRequest&&) noexcept;
    ExternalWaitRequest(const ExternalWaitRequest&) = delete;
    ExternalWaitRequest& operator=(const ExternalWaitRequest&) = delete;

    bool Valid() const noexcept { return m_op != nullptr; }

private:
    friend class ExternalWait;
    friend struct detail::ExternalSubmitHooks;
    explicit ExternalWaitRequest(std::unique_ptr<detail::ExternalWaitOp> op) noexcept;

    std::unique_ptr<detail::ExternalWaitOp> m_op;
};

/**
 * @brief 基础外部等待请求工厂（定时睡眠与单次唤醒）。
 * 四类共享同步原语的外部等待入口由各自头文件或配套接口提供，同样产出 ExternalWaitRequest。
 */
class ExternalWait {
public:
    /**
     * @brief 定时睡眠至绝对单调期限；自然到点返回 WaitCompleted，取消返回 WaitCancelled。
     */
    static ExternalWaitRequest SleepUntil(Deadline deadline);

    /**
     * @brief 相对定时睡眠（ms <= 0 在快路以 WaitCompleted 结束，除非已预取消）。
     */
    static ExternalWaitRequest SleepFor(std::chrono::milliseconds duration);

    /**
     * @brief 创建绑定单轮等待的一次性唤醒请求与外部通知凭证。
     * 超过 deadline 返回 WaitTimedOut，取消返回 WaitCancelled，通知返回 WaitCompleted（可带载荷）。
     */
    static ExternalWaitRequest OneShot(ExternalOneShotHandle& out_handle, Deadline deadline = Deadline::max());
};

/**
 * @brief 外部执行体单次 Resume 返回的动作。
 */
class ExternalAction {
public:
    enum class Kind {
        Ready = 0,
        Wait = 1,
        Complete = 2,
        Fail = 3,
    };

    static ExternalAction Ready() noexcept
    {
        ExternalAction action;
        action.m_kind = Kind::Ready;
        return action;
    }

    static ExternalAction Wait(ExternalWaitRequest request) noexcept
    {
        ExternalAction action;
        action.m_kind = Kind::Wait;
        action.m_wait = std::move(request);
        return action;
    }

    static ExternalAction Complete() noexcept
    {
        ExternalAction action;
        action.m_kind = Kind::Complete;
        return action;
    }

    static ExternalAction Fail(std::string message = {}, std::exception_ptr ex = nullptr) noexcept
    {
        ExternalAction action;
        action.m_kind = Kind::Fail;
        action.m_error_message = std::move(message);
        action.m_error_exception = std::move(ex);
        return action;
    }

    Kind GetKind() const noexcept { return m_kind; }

    ExternalWaitRequest& WaitRequest() noexcept { return m_wait; }

    const std::string& ErrorMessage() const noexcept { return m_error_message; }

    std::exception_ptr ErrorException() const noexcept { return m_error_exception; }

private:
    Kind m_kind{Kind::Complete};
    ExternalWaitRequest m_wait;
    std::string m_error_message;
    std::exception_ptr m_error_exception;
};

/**
 * @brief 运行时传入外部执行体 Resume 的只读调度与唤醒信息。
 */
struct ExternalResumeInput {
    detail::CoroutineId id{BBT_COROUTINE_INVALID_COROUTINE_ID};
    detail::ProcesserId worker_id{BBT_COROUTINE_INVALID_PROCESSER_ID};
    ExternalResumeReason reason{ExternalResumeReason::FirstRun};
    bool cancel_requested{false};
    int wake_events{0};
    std::optional<CoEventValue> payload;
    int error_code{0};
    std::exception_ptr error_exception;
    mutable ExternalWaitResult wait_result;
};

/**
 * @brief 外部任务结算后的可观察终态信息（在所属执行域、运行时锁外通知）。
 */
struct ExternalCompletionInfo {
    detail::CoroutineId id{BBT_COROUTINE_INVALID_COROUTINE_ID};
    detail::ProcesserId worker_id{BBT_COROUTINE_INVALID_PROCESSER_ID};
    ExternalDestroyReason destroy_reason{ExternalDestroyReason::Completed};
    std::string error_message;
    std::exception_ptr error_exception;
    std::exception_ptr cleanup_exception;
};

/**
 * @brief 外部任务提交选项。
 */
struct ExternalTaskOptions {
    ExternalPlacement placement{ExternalPlacement::AnyWorker};
    ExternalWorkerPinToken worker_pin{};
    const char* desc{nullptr};
    std::function<void(const ExternalCompletionInfo&)> on_complete{};
};

/**
 * @brief 外部任务提交结果。
 */
struct ExternalSubmitResult {
    bool ok{false};
    detail::CoroutineId id{BBT_COROUTINE_INVALID_COROUTINE_ID};
    ExternalCancelToken cancel_token{};
    std::string error{};
};

namespace detail {

struct ExternalOps {
    bool (*init_on_worker)(void* state, std::exception_ptr& out_err) noexcept;
    ExternalAction (*resume)(void* state, const ExternalResumeInput& input);
    void (*destroy)(void* state, ExternalDestroyReason reason, std::exception_ptr& out_cleanup_err) noexcept;
    void (*destroy_unstarted)(void* state) noexcept;
    void (*delete_storage)(void* state) noexcept;
};

struct ExternalSubmitHooks {
    static ExternalSubmitResult
    Submit(const ExternalTaskOptions& options, void* state, const ExternalOps* ops) noexcept;
    static ExternalWorkerPinStatus AcquirePin(ProcesserId target, ExternalWorkerPinToken& out_token) noexcept;
    static ExternalWorkerPinStatus ReleasePin(const ExternalWorkerPinToken& token) noexcept;

    static ExternalWaitRequest MakeWaitRequest(std::unique_ptr<ExternalWaitOp> op) noexcept;
    static std::unique_ptr<ExternalWaitOp> ExtractWaitOp(ExternalWaitRequest& request) noexcept;
    static ExternalWaitResult MakeWaitResult(std::unique_ptr<ExternalWaitResultData> data) noexcept;
    static ExternalCancelToken MakeCancelToken(CoroutineId id, std::weak_ptr<ExternalControlBlock> cb) noexcept;
};

template <class TContext> struct DirectExternalContextAdapter {
    TContext ctx;

    template <class U>
    explicit DirectExternalContextAdapter(U&& c)
        : ctx(std::forward<U>(c))
    {
    }

    static const ExternalOps* Ops() noexcept
    {
        static constexpr ExternalOps kOps{
            /*init_on_worker=*/nullptr,
            /*resume=*/
            [](void* raw, const ExternalResumeInput& input) -> ExternalAction {
                return static_cast<DirectExternalContextAdapter*>(raw)->ctx.Resume(input);
            },
            /*destroy=*/
            [](void* raw, ExternalDestroyReason reason, std::exception_ptr& out_cleanup_err) noexcept {
                try {
                    static_cast<DirectExternalContextAdapter*>(raw)->ctx.Destroy(reason);
                } catch (...) {
                    out_cleanup_err = std::current_exception();
                }
            },
            /*destroy_unstarted=*/
            [](void* raw) noexcept {
                try {
                    static_cast<DirectExternalContextAdapter*>(raw)->ctx.Destroy(
                        ExternalDestroyReason::CancelledBeforeRun);
                } catch (...) {
                }
            },
            /*delete_storage=*/
            [](void* raw) noexcept { delete static_cast<DirectExternalContextAdapter*>(raw); },
        };
        return &kOps;
    }
};

template <class TFactory, class TContext> struct LazyExternalContextAdapter {
    TFactory factory;
    std::optional<TContext> ctx;

    template <class U>
    explicit LazyExternalContextAdapter(U&& f)
        : factory(std::forward<U>(f))
    {
    }

    static const ExternalOps* Ops() noexcept
    {
        static constexpr ExternalOps kOps{
            /*init_on_worker=*/
            [](void* raw, std::exception_ptr& out_err) noexcept -> bool {
                auto* self = static_cast<LazyExternalContextAdapter*>(raw);
                try {
                    self->ctx.emplace(self->factory());
                    return true;
                } catch (...) {
                    out_err = std::current_exception();
                    return false;
                }
            },
            /*resume=*/
            [](void* raw, const ExternalResumeInput& input) -> ExternalAction {
                auto* self = static_cast<LazyExternalContextAdapter*>(raw);
                return self->ctx->Resume(input);
            },
            /*destroy=*/
            [](void* raw, ExternalDestroyReason reason, std::exception_ptr& out_cleanup_err) noexcept {
                auto* self = static_cast<LazyExternalContextAdapter*>(raw);
                if (!self->ctx.has_value())
                    return;
                try {
                    self->ctx->Destroy(reason);
                } catch (...) {
                    out_cleanup_err = std::current_exception();
                }
            },
            /*destroy_unstarted=*/
            [](void*) noexcept {
                // 未在 owner worker 上构造过 VM/子上下文，不调用 Destroy。
            },
            /*delete_storage=*/
            [](void* raw) noexcept { delete static_cast<LazyExternalContextAdapter*>(raw); },
        };
        return &kOps;
    }
};

struct ExternalWaitResultData {
    virtual ~ExternalWaitResultData() = default;
    virtual const void* TypeTag() const noexcept = 0;
    virtual void* RawValue() noexcept = 0;
    virtual const void* RawValue() const noexcept = 0;
};

/**
 * @brief ExternalWaitResult 的类型标签分发点。
 *
 * 库内固定非模板结果类型（ExternalMutexLease、ExternalChannelWriteResult、ExternalSelectResult）
 * 通过导出 DSO 符号提供跨动态库稳定标签；消费方头模板结果类型（如 ExternalChannelDelivery<T, Max>）
 * 跨 DSO 使用时要求调用方与构造方具备一致的符号可见性或位于同一动态库模块内。
 */
template <class T> struct ExternalWaitResultTypeTag {
    static const void* Tag() noexcept
    {
        static const char kTag = 0;
        return &kTag;
    }
};

template <class T> struct TypedExternalWaitResultData final : ExternalWaitResultData {
    T value;

    template <class... Args>
    explicit TypedExternalWaitResultData(Args&&... args)
        : value(std::forward<Args>(args)...)
    {
    }

    static const void* Tag() noexcept { return ExternalWaitResultTypeTag<T>::Tag(); }

    const void* TypeTag() const noexcept override { return Tag(); }

    void* RawValue() noexcept override { return std::addressof(value); }

    const void* RawValue() const noexcept override { return std::addressof(value); }
};

} // namespace detail

template <class T> T* ExternalWaitResult::TryGet() noexcept
{
    if (!m_data || m_data->TypeTag() != detail::TypedExternalWaitResultData<T>::Tag())
        return nullptr;
    return static_cast<T*>(m_data->RawValue());
}

template <class T> const T* ExternalWaitResult::TryGet() const noexcept
{
    if (!m_data || m_data->TypeTag() != detail::TypedExternalWaitResultData<T>::Tag())
        return nullptr;
    return static_cast<const T*>(m_data->RawValue());
}

/**
 * @brief 提交已构造的可移动外部执行体对象。
 * 拒绝携带可见 CoRuntimeOnly 类型；提交失败时在调用线程原地销毁 context。
 */
template <class TContext>
ExternalSubmitResult SubmitExternalTask(const ExternalTaskOptions& options, TContext&& context)
{
    using Decayed = std::decay_t<TContext>;
    static_assert(!HasCoDomainRestriction_v<Decayed>, "External tasks cannot carry Co-only types");
    static_assert(
        std::is_same_v<
            decltype(std::declval<Decayed&>().Resume(std::declval<const ExternalResumeInput&>())),
            ExternalAction>,
        "External context must provide ExternalAction Resume(const ExternalResumeInput&)");
    static_assert(
        std::is_void_v<decltype(std::declval<Decayed&>().Destroy(std::declval<ExternalDestroyReason>()))>,
        "External context must provide void Destroy(ExternalDestroyReason)");

    using Adapter = detail::DirectExternalContextAdapter<Decayed>;
    auto* storage = new Adapter(std::forward<TContext>(context));
    return detail::ExternalSubmitHooks::Submit(options, storage, Adapter::Ops());
}

/**
 * @brief 提交跨线程构造配方：仅在目标 Worker 首次执行时构造外部执行体（如 VM 与子线程）。
 *
 * 提交失败时在调用线程销毁配方，不构造也不调用 Destroy；接纳后若首跑前被取消，
 * 在所属 Worker 上结算一次且不构造未创建的 VM；构造期抛异常由调用方逆序清理部分初始化，
 * 运行时记录 Failed 终态。
 */
template <class TFactory>
ExternalSubmitResult SubmitExternalTaskFactory(const ExternalTaskOptions& options, TFactory&& factory)
{
    using DecayedFactory = std::decay_t<TFactory>;
    using TContext = std::decay_t<decltype(std::declval<DecayedFactory&>()())>;
    static_assert(!HasCoDomainRestriction_v<DecayedFactory>, "External task factory cannot carry Co-only types");
    static_assert(!HasCoDomainRestriction_v<TContext>, "External task context cannot carry Co-only types");
    static_assert(
        std::is_same_v<
            decltype(std::declval<TContext&>().Resume(std::declval<const ExternalResumeInput&>())),
            ExternalAction>,
        "External context must provide ExternalAction Resume(const ExternalResumeInput&)");
    static_assert(
        std::is_void_v<decltype(std::declval<TContext&>().Destroy(std::declval<ExternalDestroyReason>()))>,
        "External context must provide void Destroy(ExternalDestroyReason)");

    using Adapter = detail::LazyExternalContextAdapter<DecayedFactory, TContext>;
    auto* storage = new Adapter(std::forward<TFactory>(factory));
    return detail::ExternalSubmitHooks::Submit(options, storage, Adapter::Ops());
}

} // namespace bbt::co
