#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <bbt/core/clock/Clock.hpp>
#include <bbt/coroutine/detail/Coroutine.hpp>
#include <bbt/coroutine/detail/ExternalContextDetail.hpp>
#include <bbt/coroutine/detail/StackPool.hpp>
#include <bbt/coroutine/detail/Scheduler.hpp>
#include <bbt/coroutine/detail/Processer.hpp>
#include <bbt/coroutine/detail/CoPollEvent.hpp>
#include <bbt/coroutine/detail/CoPoller.hpp>
#include <bbt/coroutine/detail/LocalThread.hpp>
#include <bbt/pollevent/Event.hpp>
#include <bbt/coroutine/detail/Profiler.hpp>
#include <bbt/coroutine/utils/DebugPrint.hpp>
#include <bbt/coroutine/detail/debug/DebugMgr.hpp>
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
#include <bbt/coroutine/diagnostic/detail/SyncWaitDiagnostics.hpp>
#endif

namespace bbt::co::detail {

typedef bbt::pollevent::EventOpt EventOpt;

namespace {

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
std::uint64_t DiagNowNs() noexcept
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
#endif

/**
 * 完成回调交付的是 Trigger 锁存的原始掩码：fd 位为底层 EventOpt 口径
 * （READABLE=0x02/WRITEABLE=0x04，与 PollEventType 同名位值互换），
 * TIMEOUT 两枚举同为 0x01；runtime 自有位原样透传（CUSTOM 为 0x08，
 * CANCELLED/CLOSED 为 bit8 及以上）。恢复路径在此唯一
 * 归一化为 PollEventType，供唤醒原因掩码消费者统一比较。
 */
int NormalizeTriggerEvent(short trigger_events)
{
    int ret = 0;
    if (trigger_events & EventOpt::READABLE)
        ret |= POLL_EVENT_READABLE;
    if (trigger_events & EventOpt::WRITEABLE)
        ret |= POLL_EVENT_WRITEABLE;
    if (trigger_events & EventOpt::TIMEOUT)
        ret |= POLL_EVENT_TIMEOUT;

    ret |= trigger_events & (POLL_EVENT_CUSTOM | POLL_EVENT_CANCELLED | POLL_EVENT_CLOSED);
    return ret;
}

} // namespace

/**
 * 单测故障注入标志（定义，声明见 Coroutine.hpp）
 */
std::atomic_bool Coroutine::s_test_fail_await_regist{false};

CoroutineId Coroutine::_GenCoroutineId()
{
    static std::atomic_uint64_t _generate_id{BBT_COROUTINE_INVALID_COROUTINE_ID};
    return (++_generate_id);
}

Coroutine::Ptr
Coroutine::Create(size_t stack_size, const CoroutineCallback& co_func, bool need_protect, const char* desc)
{
    return Create(g_bbt_stackpoll->Acquire({stack_size, need_protect}), co_func, desc);
}

Coroutine::Ptr Coroutine::Create(StackLease stack, const CoroutineCallback& co_func, const char* desc)
{
    std::unique_ptr<Coroutine> co(new Coroutine(std::move(stack), co_func));
    if (desc != nullptr && desc[0] != '\0')

        /**
         * bbtco_desc 落库
         */
        co->m_desc = desc;
    return co.release();
}

Coroutine::Coroutine(size_t stack_size, const CoroutineCallback& co_func, bool need_protect)
    : Coroutine(g_bbt_stackpoll->Acquire({stack_size, need_protect}), co_func)
{
}

Coroutine::Coroutine(StackLease stack, const CoroutineCallback& co_func)
    : m_id(_GenCoroutineId())
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    , m_diag_flag(0)
#endif
    , m_is_external(false)
{
    ::new (std::addressof(m_storage.native)) Context(std::move(stack), [=]() {
        try {
            co_func();
            m_yield_disposition = CoroutineYieldDisposition::FINAL;
            m_run_status = CoroutineStatus::CO_FINAL;
        } catch (...) {

            /**
             * 无 Processer TLS 时 Context 捕不到当前协程；失败必须进入终态。
             */
            OnException();
            throw;
        }
    });
    m_run_status = CoroutineStatus::CO_RUNNABLE;
#ifdef BBT_COROUTINE_PROFILE
    g_bbt_profiler->OnEvent_CreateCoroutine();
#endif
}

Coroutine::Coroutine(ExternalTag, ExternalExecutionSlot slot, std::string&& desc) noexcept
    : m_id(_GenCoroutineId())
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    , m_diag_flag(0)
#endif
    , m_is_external(true)
    , m_desc(std::move(desc))
{
    ::new (std::addressof(m_storage.external)) ExternalExecutionSlot(slot);
    if (slot.runtime != nullptr && slot.runtime->placement == ExternalPlacement::FixedWorker)
        m_cfs.SetPinned(true);
    m_run_status = CoroutineStatus::CO_RUNNABLE;
#ifdef BBT_COROUTINE_PROFILE
    g_bbt_profiler->OnEvent_CreateCoroutine();
#endif
}

Coroutine::Ptr Coroutine::CreateExternal(ExternalExecutionSlot slot, const char* desc)
{
    /**
     * 先在接管 slot 所有权前完成描述字符串分配，保证 new Coroutine 成功后无任何可能抛出的步骤，
     * 避免异常展开导致 Coroutine 析构与调用方回滚双释放 slot.state/runtime。
     */
    std::string desc_str;
    if (desc != nullptr && desc[0] != '\0')
        desc_str.assign(desc);
    return new Coroutine(ExternalTag{}, slot, std::move(desc_str));
}

bool Coroutine::IsFixedWorker() const noexcept
{
    return m_is_external && m_storage.external.runtime != nullptr
           && m_storage.external.runtime->placement == ExternalPlacement::FixedWorker;
}

ProcesserId Coroutine::FixedWorkerId() const noexcept
{
    if (!IsFixedWorker())
        return BBT_COROUTINE_INVALID_PROCESSER_ID;
    return m_storage.external.runtime->fixed_worker_id;
}

Coroutine::~Coroutine()
{
    if (m_is_external) {
        auto& ext = m_storage.external;
        if (ext.runtime != nullptr) {
            auto* rt = ext.runtime;
            if (rt->active_timer)
                g_bbt_poller->DeferDestroyEvent(std::move(rt->active_timer));
            rt->active_wait_op.reset();
            if (rt->control_block) {
                std::lock_guard<std::mutex> lock(rt->control_block->mutex);
                rt->control_block->terminal = true;
                rt->control_block->co = nullptr;
            }
            if (rt->admitted && !rt->destroyed && ext.ops != nullptr && ext.state != nullptr) {
                ScopedExecutionDomain domain(ExecutionDomain::ExternalCoroutine, this);
                if (rt->context_constructed) {
                    ext.ops->destroy(ext.state, rt->destroy_reason, rt->cleanup_exception);
                } else if (ext.ops->destroy_unstarted != nullptr) {
                    ext.ops->destroy_unstarted(ext.state);
                }
                rt->destroyed = true;
            }
            if (ext.ops != nullptr && ext.state != nullptr) {
                if (rt->admitted) {
                    ScopedExecutionDomain domain(ExecutionDomain::ExternalCoroutine, this);
                    ext.ops->delete_storage(ext.state);
                } else {
                    ext.ops->delete_storage(ext.state);
                }
                ext.state = nullptr;
            }
            if (rt->admitted && rt->placement == ExternalPlacement::FixedWorker)
                ExternalPinUntrackTask(rt->fixed_worker_id, rt->pin_generation);
            delete rt;
            ext.runtime = nullptr;
        } else if (ext.ops != nullptr && ext.state != nullptr) {
            ext.ops->delete_storage(ext.state);
            ext.state = nullptr;
        }
        ext.~ExternalExecutionSlot();
    } else {
        m_storage.native.~Context();
    }

    if (m_stats_scheduler != nullptr) {
        if (m_base_parked)
            m_stats_scheduler->m_base_blocked_coroutines.fetch_sub(1, std::memory_order_relaxed);
        m_stats_scheduler->m_base_live_coroutines.fetch_sub(1, std::memory_order_relaxed);
    }

    /**
     * Assert(m_bind_processer_id != BBT_COROUTINE_INVALID_PROCESSER_ID);
     */
#ifdef BBT_COROUTINE_STRINGENT_DEBUG

    /**
     * 销毁是所有驱动方式的共同出口。直接 Create/Resume/delete
     * 的终态让出不经过 CommitYield，m_co_map 里可能仍挂着本协程的
     * 借用登记——对象一销毁即成悬空指针，必须在此按 id 幂等清账。
     * 受管路径的配对核销仍由 CommitYield FINAL 完成，本调用只兜底。
     */
    g_bbt_dbgmgr->OnEvent_DestroyCo(m_id);
#endif
#ifdef BBT_COROUTINE_PROFILE
    g_bbt_profiler->OnEvent_DestoryCoroutine();
#endif
}

void Coroutine::Resume()
{
    Assert(m_run_status == CoroutineStatus::CO_RUNNABLE || m_run_status == CoroutineStatus::CO_SUSPEND);
    m_run_status = CoroutineStatus::CO_RUNNING;
#ifdef BBT_COROUTINE_STRINGENT_DEBUG

    /**
     * Coroutine 为裸指针借用对象（Create 返回 Ptr、不归 shared_ptr
     * 所有），无 enable_shared_from_this；诊断表只登记借用的 this，
     * 与 DebugMgr 的 Coroutine* 签名及实际所有权一致。
     */
    g_bbt_dbgmgr->OnEvent_ResumeCo(this);
#endif

    /**
     * 日志装配不分配：本函数在 worker 原生栈执行，装配若抛 bad_alloc 会逃出 Resume
     * 直达 Processer 调度循环，不在协程侧任何 catch 可达域内。栈缓冲 snprintf 保持
     * 同一日志语义，同时消掉这个逃逸点。
     */
#ifdef BBT_COROUTINE_DEBUG_PRINT
    char resume_log[64];
    std::snprintf(
        resume_log, sizeof(resume_log), "[Coroutine::Resume] co=%llu", static_cast<unsigned long long>(GetId()));
    g_bbt_dbgp_full(resume_log);
#endif
    ScopedExecutionDomain domain(ExecutionDomain::NativeCoroutine);
    m_storage.native.Resume();
}

void Coroutine::Yield()
{
    Assert(!m_is_external);
    Assert(m_run_status == CoroutineStatus::CO_RUNNING);
    m_yield_disposition = CoroutineYieldDisposition::MANUAL;
    m_run_status = CoroutineStatus::CO_SUSPEND;
#ifdef BBT_COROUTINE_STRINGENT_DEBUG
    g_bbt_dbgmgr->OnEvent_YieldCo(this);
#endif
#ifdef BBT_COROUTINE_DEBUG_PRINT
    char yield_log[64];
    std::snprintf(yield_log, sizeof(yield_log), "[Coroutine::Yield] co=%llu", static_cast<unsigned long long>(GetId()));
    g_bbt_dbgp_full(yield_log);
#endif
    m_storage.native.Yield();
}

void Coroutine::_YieldArmedEvent()
{
    Assert(!m_is_external);
    Assert(m_run_status == CoroutineStatus::CO_RUNNING && m_await_event != nullptr);
    /**
     * 已登记的事件仍只能锁存通知；只有切回 worker 后 CommitPark 才允许发布恢复。
     */
    m_yield_disposition = CoroutineYieldDisposition::EVENT_WAIT;
    m_run_status = CoroutineStatus::CO_SUSPEND;
#ifdef BBT_COROUTINE_STRINGENT_DEBUG
    g_bbt_dbgmgr->OnEvent_YieldCo(this);
#endif
    m_storage.native.Yield();
}

int Coroutine::YieldWithCallback(const CoroutineOnYieldCallback& cb)
{

    /**
     * 确保协程挂起后，才可以触发事件
     */
    Assert(m_run_status == CoroutineStatus::CO_RUNNING);

    /**
     * 日志装配不分配——snprintf 进栈缓冲，OOM 无处抛出。armed 注入的首个真实分配因此落在
     * Context::YieldWithCallback 的 m_onyield_callback 存储上，由下方统一 catch 回滚。
     */
#ifdef BBT_COROUTINE_DEBUG_PRINT
    char yieldcb_log[80];
    std::snprintf(
        yieldcb_log,
        sizeof(yieldcb_log),
        "[Coroutine::YieldWithCallback] co=%llu",
        static_cast<unsigned long long>(GetId()));
    g_bbt_dbgp_full(yieldcb_log);
#endif

    /**
     * callback 装配链上可分配的失败点为本层入参拷贝与
     * Context::YieldWithCallback 内同一 `m_onyield_callback = cb` 存储赋值。
     * 任一抛出时协程仍在 CO_RUNNING、尚未让出；归还 await 事件（INITED
     * 事件由 shared_ptr 析构回收）后原样上抛。不做「先干跑一遍存储」的
     * 预演：多一次拷贝不证明下一次成功，反而多执行一次 callable 拷贝/析构
     * 副作用；唯一存储点的真实失败由 Context 侧收口（空槽 + NO_CHECK），
     * 下方 catch 统一完成 await/运行态回滚。
     */
    m_yield_disposition = _HasAwait() ? CoroutineYieldDisposition::EVENT_WAIT : CoroutineYieldDisposition::MANUAL;
    m_run_status = CoroutineStatus::CO_SUSPEND;
#ifdef BBT_COROUTINE_STRINGENT_DEBUG
    g_bbt_dbgmgr->OnEvent_YieldCo(this);
#endif

    /**
     * YieldWithCallback 内唯一存储点失败（target 非 SBO 复制遇上 OOM）时
     * 协程尚未让出但已标 CO_SUSPEND——按 CHECK_FAILED 相同口径回滚
     * CO_RUNNING 并清 await 后重抛。
     */
    int ret = 0;
    try {
        ret = m_storage.native.YieldWithCallback(cb);
    } catch (...) {
        _SetAwaitEvent(nullptr);
        m_yield_disposition = CoroutineYieldDisposition::MANUAL;
        m_run_status = CoroutineStatus::CO_RUNNING;
#ifdef BBT_COROUTINE_STRINGENT_DEBUG
        g_bbt_dbgmgr->OnEvent_ResumeCo(this);
#endif
        throw;
    }

    /**
     * 挂起回调失败（CHECK_FAILED）时协程被立刻重入、并未真正挂起，
     * 必须把运行态还原为 CO_RUNNING——否则 m_run_status 残留 CO_SUSPEND，
     * 本协程仍在运行却对外谎报挂起，下一次 Yield* 的 CO_RUNNING 断言会
     * 误触发（单测中表现为 SIGABRT）。仅失败路径补偿，正常唤醒路径的
     * 状态推进不变。
     */
    if (bbt_unlikely(ret != 0)) {
        m_yield_disposition = CoroutineYieldDisposition::MANUAL;
        m_run_status = CoroutineStatus::CO_RUNNING;
#ifdef BBT_COROUTINE_STRINGENT_DEBUG

        /**
         * CHECK_FAILED 重入走 Context::_Resume 直达协程，不经过
         * Coroutine::Resume，m_co_map 不会产生新的 Resume 记账；但协程
         * 恢复运行后下一次 Yield* 仍会走 OnEvent_YieldCo 核销——此处按
         * 「重入即一次运行区间起点」补登记，保持 resume/yield 严格配对。
         */
        g_bbt_dbgmgr->OnEvent_ResumeCo(this);
#endif
    }
    return ret;
}

void Coroutine::YieldAndPushGCoQueue()
{
    Assert(m_run_status == CoroutineStatus::CO_RUNNING);

    /**
     * 置 READY 后让出，入队交给 Processer：CommitYield 读到 READY 才决定本地入队还是
     * 归还 global。这里不自己 push，否则同一协程会出现两条入队路径。
     */
    m_yield_disposition = CoroutineYieldDisposition::READY;
    m_run_status = CoroutineStatus::CO_SUSPEND;
#ifdef BBT_COROUTINE_STRINGENT_DEBUG
    g_bbt_dbgmgr->OnEvent_YieldCo(this);
#endif
#ifdef BBT_COROUTINE_DEBUG_PRINT
    char yieldpush_log[80];
    std::snprintf(
        yieldpush_log,
        sizeof(yieldpush_log),
        "[Coroutine::YieldAndPushGCoQueue] co=%llu",
        static_cast<unsigned long long>(GetId()));
    g_bbt_dbgp_full(yieldpush_log);
#endif
    m_storage.native.Yield();
}

CoroutineId Coroutine::GetId() const noexcept
{
    return m_id;
}

CoroutineStatus Coroutine::GetStatus() const noexcept
{
    return m_run_status;
}

void Coroutine::OnException(std::exception_ptr eptr) noexcept
{
    m_exception = std::move(eptr);
    m_yield_disposition = CoroutineYieldDisposition::FINAL;
    m_run_status = CoroutineStatus::CO_FINAL;
    if (auto ev = _AwaitEvent()) {
        ev->UnRegist();
        _SetAwaitEvent(nullptr);
    }
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    _EndDiagPollWait();
#endif
}

void Coroutine::RequestCancel() noexcept
{
    m_cancel_requested.store(true, std::memory_order_release);

    /**
     * 取消唤醒使用独立取消位，不再借用超时位——恢复侧可凭
     * 唤醒掩码直接区分「被取消」与「真超时」。
     */
    if (auto ev = _AwaitEvent())
        ev->Interrupt(POLL_EVENT_CANCELLED);
}

bool Coroutine::IsCancelRequested() const noexcept
{
    return m_cancel_requested.load(std::memory_order_acquire);
}

std::shared_ptr<CoPollEvent> Coroutine::_AwaitEvent() const
{
    std::lock_guard<std::mutex> lk(m_await_mu);
    return m_await_event;
}

void Coroutine::_SetAwaitEvent(std::shared_ptr<CoPollEvent> ev)
{
    std::lock_guard<std::mutex> lk(m_await_mu);
    m_await_event = std::move(ev);
}

bool Coroutine::_HasAwait() const
{
    return m_await_event != nullptr;
}

std::exception_ptr Coroutine::GetException() const noexcept
{
    return m_exception;
}

int Coroutine::YieldUntilTimeout(int ms)
{
    if (IsCancelRequested())
        return 1;

    Assert(!_HasAwait());
    _SetAwaitEvent(CoPollEvent::Create(GetId(), [this](const auto& ev, int event, int custom_key) {
        OnCoPollEvent(*ev, event, custom_key);
    }));

    if (_AwaitEvent()->InitFdEvent(-1, EventOpt::TIMEOUT, ms) != 0) {
        _SetAwaitEvent(nullptr);
        return -1;
    }

    return YieldWithCallback([this]() { return _RegistAwaitEvent(); });
}

std::shared_ptr<CoPollEvent> Coroutine::RegistCustom(int key)
{
    if (_HasAwait())
        return nullptr;

    auto ev = CoPollEvent::Create(
        GetId(), [this](const auto& ev, int event, int custom_key) { OnCoPollEvent(*ev, event, custom_key); });
    _SetAwaitEvent(ev);

    if (ev->InitCustomEvent(key, nullptr) != 0) {
        _SetAwaitEvent(nullptr);
        return nullptr;
    }

    return ev;
}

std::shared_ptr<CoPollEvent> Coroutine::RegistCustom(int key, int timeout_ms)
{
    if (_HasAwait())
        return nullptr;

    auto ev = CoPollEvent::Create(
        GetId(), [this](const auto& ev, int event, int custom_key) { OnCoPollEvent(*ev, event, custom_key); });
    _SetAwaitEvent(ev);

    if (ev->InitCustomEvent(key, nullptr) != 0) {
        _SetAwaitEvent(nullptr);
        return nullptr;
    }

    if (ev->InitFdEvent(-1, EventOpt::TIMEOUT, timeout_ms) != 0) {
        _SetAwaitEvent(nullptr);
        return nullptr;
    }

    return ev;
}

namespace {

enum class NativeOperationWait { Ready, Armed, Failed };

} // namespace

/**
 * 计时器只经 Interrupt 请求原语仲裁，不占等待槽、不另行投递。
 * 即使 StartListen 失败或抛出，已创建的 timer 也由调用方交回 poller。
 */
bool ArmOperationDeadline(
    const std::shared_ptr<CoPollEvent>& event,
    std::chrono::steady_clock::time_point deadline,
    std::shared_ptr<bbt::pollevent::Event>& timer)
{
    const auto remaining =
        std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
    if (remaining <= 0) {
        event->Interrupt(POLL_EVENT_TIMEOUT);
        return true;
    }

    timer = g_bbt_poller->CreateEvent(
        -1, EventOpt::TIMEOUT, [weak = std::weak_ptr<CoPollEvent>(event)](int, short, bbt::pollevent::EventId) {
            if (auto wait = weak.lock())
                wait->Interrupt(POLL_EVENT_TIMEOUT);
        });
    return timer && timer->StartListen(remaining) == 0;
}

bool Coroutine::_ParkOperation(
    const std::shared_ptr<CoPollEvent>& event,
    std::chrono::steady_clock::time_point deadline,
    const std::function<bool()>& publish)
{
    _SetAwaitEvent(event);
    if (!_RegistAwaitEvent())
        return false;

    std::shared_ptr<bbt::pollevent::Event> timer;
    const auto clear_wait = [&]() {
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
        _EndDiagPollWait();
#endif
        _SetAwaitEvent(nullptr);
        m_parked_us = 0;
    };
    const auto finish_without_park = [&]() {
        /**
         * 原生 publish 返回 false 时由原语同步消费结果，即使它已锁存通知也无须恢复。
         */
        event->UnRegist();
        clear_wait();
    };
    const auto revoke_after_timer_failure = [&]() {
        /**
         * 已登记的纯 custom 事件尚未 CommitPark：撤销失败说明首胜已 PENDING，
         * 还没有 publish 可消费它，必须保留等待位并交给 CommitPark。
         */
        if (event->UnRegist() != 0)
            return false;
        clear_wait();
        return true;
    };
    const auto retire_timer = [&]() {
        if (timer)
            g_bbt_poller->DeferDestroyEvent(std::move(timer));
    };

    auto wait = NativeOperationWait::Failed;
    bool timer_ready = true;
    if (deadline != std::chrono::steady_clock::time_point::max()) {
        try {
            timer_ready = ArmOperationDeadline(event, deadline, timer);
        } catch (...) {
            if (revoke_after_timer_failure()) {
                retire_timer();
                throw;
            }
            timer_ready = false;
            wait = NativeOperationWait::Armed;
        }
        if (!timer_ready && wait != NativeOperationWait::Armed && !revoke_after_timer_failure())
            wait = NativeOperationWait::Armed;
    }
    if (timer_ready) {
        try {
            wait = publish() ? NativeOperationWait::Armed : NativeOperationWait::Ready;
        } catch (...) {
            finish_without_park();
            retire_timer();
            throw;
        }
    }

    /**
     * 必须退出 catch 后再让出：恢复可能迁移线程，不能跨切栈持有活跃异常处理。
     */
    if (wait == NativeOperationWait::Armed)
        _YieldArmedEvent();
    else if (wait == NativeOperationWait::Ready)
        finish_without_park();
    retire_timer();
    return wait != NativeOperationWait::Failed;
}

int Coroutine::YieldUntilFdReadable(bbt::pollevent::evutil_socket_t fd)
{
    if (IsCancelRequested())
        return 1;
    Assert(!_HasAwait());
    auto ev = CoPollEvent::Create(
        GetId(), [this](const auto& ev, int event, int custom_key) { OnCoPollEvent(*ev, event, custom_key); });
    _SetAwaitEvent(ev);

    if (ev->InitFdEvent(fd, EventOpt::READABLE | EventOpt::FINALIZE, 0) != 0) {
        _SetAwaitEvent(nullptr);
        return -1;
    }

    return YieldWithCallback([this]() { return _RegistAwaitEvent(); });
}

int Coroutine::YieldUntilFdReadable(bbt::pollevent::evutil_socket_t fd, int timeout_ms)
{
    if (IsCancelRequested())
        return 1;
    Assert(!_HasAwait());

    auto ev = CoPollEvent::Create(
        GetId(), [this](const auto& ev, int event, int custom_key) { OnCoPollEvent(*ev, event, custom_key); });
    _SetAwaitEvent(ev);

    if (ev->InitFdEvent(fd, EventOpt::READABLE | EventOpt::TIMEOUT | EventOpt::FINALIZE, timeout_ms) != 0) {
        _SetAwaitEvent(nullptr);
        return -1;
    }

    return YieldWithCallback([this]() { return _RegistAwaitEvent(); });
}

int Coroutine::YieldUntilFdWriteable(bbt::pollevent::evutil_socket_t fd)
{
    if (IsCancelRequested())
        return 1;
    Assert(!_HasAwait());
    auto ev = CoPollEvent::Create(
        GetId(), [this](const auto& ev, int event, int custom_key) { OnCoPollEvent(*ev, event, custom_key); });
    _SetAwaitEvent(ev);

    if (ev->InitFdEvent(fd, EventOpt::WRITEABLE | EventOpt::FINALIZE, 0) != 0) {
        _SetAwaitEvent(nullptr);
        return -1;
    }

    return YieldWithCallback([this]() { return _RegistAwaitEvent(); });
}

int Coroutine::YieldUntilFdWriteable(bbt::pollevent::evutil_socket_t fd, int timeout_ms)
{
    if (IsCancelRequested())
        return 1;
    Assert(!_HasAwait());
    auto ev = CoPollEvent::Create(
        GetId(), [this](const auto& ev, int event, int custom_key) { OnCoPollEvent(*ev, event, custom_key); });
    _SetAwaitEvent(ev);

    if (ev->InitFdEvent(fd, EventOpt::WRITEABLE | EventOpt::TIMEOUT | EventOpt::FINALIZE, timeout_ms) != 0) {
        _SetAwaitEvent(nullptr);
        return -1;
    }

    return YieldWithCallback([this]() { return _RegistAwaitEvent(); });
}

int Coroutine::YieldUntilFdEx(bbt::pollevent::evutil_socket_t fd, short events, int timeout_ms)
{
    if (IsCancelRequested())
        return 1;
    Assert(!_HasAwait());
    auto ev = CoPollEvent::Create(
        GetId(), [this](const auto& ev, int event, int custom_key) { OnCoPollEvent(*ev, event, custom_key); });
    _SetAwaitEvent(ev);

    /**
     * 绝对不可以反复触发
     */
    if (ev->InitFdEvent(fd, events & ~pollevent::EventOpt::PERSIST, timeout_ms) != 0) {
        _SetAwaitEvent(nullptr);
        return -1;
    }

    return YieldWithCallback([this]() { return _RegistAwaitEvent(); });
}

void Coroutine::_TestFailNextAwaitRegist() noexcept
{
    s_test_fail_await_regist.store(true, std::memory_order_release);
}

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
void Coroutine::_StampDiagEnqueue() noexcept
{
    const auto expected_gen = diagnostics::detail::ActiveGeneration();
    if (bbt_unlikely(expected_gen != 0) && (m_diag_enqueue_ns == 0 || m_diag_enqueue_gen != expected_gen)
        && diagnostics::detail::TryAdmitSample(GetId(), expected_gen)) {
        m_diag_enqueue_gen = expected_gen;
        m_diag_enqueue_ns = DiagNowNs();
        m_diag_wake_ns = 0;
    }
}

void Coroutine::_EndDiagPollWait() noexcept
{
    if (m_diag_poll_wait_token.valid()) {
        diagnostics::detail::RecordWaitEnd(m_diag_poll_wait_token, false);
        m_diag_poll_wait_token = {};
    }
}
#endif

bool Coroutine::_RegistAwaitEvent()
{

    /**
     * CommitPark 前，取消或通知只能锁存结果，不能清空等待槽。
     */
    auto* await_event = m_await_event.get();

    /**
     * 单测故障注入：置位时先取消本次 await 事件，让下方 Regist() 走
     * 真实失败分支（CANCELLED 态 CAS 失败），等价于生产上事件在挂起回调
     * 执行前已被反注册的时序；一次性消费，不影响后续等待。
     */
    if (await_event != nullptr && s_test_fail_await_regist.exchange(false, std::memory_order_acq_rel)) {
        await_event->UnRegist();
    }

    /**
     * RequestCancel 可能发生在入口检查之后、事件挂上之前。
     * 注册前再看一眼：经原语仲裁后锁存取消位，由 CommitPark 消费。
     */
    if (await_event != nullptr && IsCancelRequested())
        await_event->Interrupt(POLL_EVENT_CANCELLED);

    if (await_event != nullptr && await_event->Regist() == 0) {

        /**
         * 现场时戳：parked 起点；唤醒时清零
         */
        m_parked_us = bbt::core::clock::gettime_mono<bbt::core::clock::microseconds>();
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS

        /**
         * custom 事件即使带 fd 或定时器，也是同步原语的等待，不再按 poll 重复登记。
         */
        if (bbt_unlikely(diagnostics::detail::ActiveGeneration() != 0) && await_event->HasPollerSource()
            && !(await_event->GetEvent() & POLL_EVENT_CUSTOM)) {
            const auto worker = Processer::TryGetLocalProcesser();
            const auto kind = await_event->GetFd() >= 0 ? diagnostics::WaitResourceKind::PollFd
                                                        : diagnostics::WaitResourceKind::PollTimer;
            const auto timeout = await_event->GetTimeout();
            const auto timeout_ns = timeout > 0 ? static_cast<std::uint64_t>(timeout) * 1'000'000ULL : 0;
            m_diag_poll_wait_token = diagnostics::detail::RecordWaitBegin(
                GetId(),
                worker ? static_cast<std::int32_t>(worker->GetId()) : -1,
                kind,
                0,
                0,
                diagnostics::HolderKind::None,
                0,
                0,
                timeout_ns,
                await_event->GetWaitEpoch(),
                true,
                true);
        }
#endif
        return true;
    }

    _SetAwaitEvent(nullptr);
    m_yield_disposition = CoroutineYieldDisposition::MANUAL;
    return false;
}

int Coroutine::GetWaitInfo(CoroutineWaitInfo& out) const noexcept
{

    /**
     * 仅协程自身线程调用安全（同 Processer，无并发写者）；见头文件注释。
     * m_parked_us == 0 表示不在等待（唤醒时清零），此时没有可导出的现场。
     */
    if (m_parked_us == 0 || m_await_event == nullptr)
        return -1;

    out.m_wait_event = m_await_event->GetEvent();
    out.m_fd = (out.m_wait_event & (PollEventType::POLL_EVENT_READABLE | PollEventType::POLL_EVENT_WRITEABLE))
                   ? m_await_event->GetFd()
                   : -1;
    out.m_timeout_ms = m_await_event->GetTimeout() > 0 ? m_await_event->GetTimeout() : 0;
    out.m_waited_us = bbt::core::clock::gettime_mono<bbt::core::clock::microseconds>() - m_parked_us;
    return 0;
}

CoroutineYieldDisposition Coroutine::CommitYield(ProcesserId processer_id)
{
    if (m_run_status == CoroutineStatus::CO_FINAL) {
        m_yield_disposition = CoroutineYieldDisposition::FINAL;
#ifdef BBT_COROUTINE_STRINGENT_DEBUG

        /**
         * FINAL 的最后一次让出发生在 Context::_CoroutineMain 尾部，
         * 走 Context::Yield → _Yield 直达调度线程，不经过 Coroutine::Yield
         * ——m_co_map 里本协程的 Resume 记账没有对应核销点。此处是 Processer
         * 在协程终态上下文退出后、delete 之前的唯一收口位置（含正常与异常
         * 两条 FINAL 路径），按「终态让出」核销，维持配对不变式。
         */
        g_bbt_dbgmgr->OnEvent_YieldCo(this);
#endif
        return CoroutineYieldDisposition::FINAL;
    }

    const auto disposition = m_yield_disposition;
    if (disposition == CoroutineYieldDisposition::EVENT_WAIT) {
        /**
         * CommitPark 前外部触发只能锁存原因；发布后完成方即可清槽，
         * 所以必须先在本地持有事件，且提交后不再读槽。
         */
        m_wait_processer_id = processer_id;
        const auto event = m_await_event;
        Assert(event != nullptr);

        /**
         * 注册与放弃等待的回滚发生在 CommitYield 之前。必须在 CommitPark 发布前记账，
         * 因为它既可能同步消费早到的唤醒，也可能把协程交给另一个 worker。
         */
        if (m_stats_scheduler != nullptr) {
            m_base_parked = true;
            m_stats_scheduler->m_base_blocked_coroutines.fetch_add(1, std::memory_order_relaxed);
        }
        event->CommitPark();
    }

    return disposition;
}

CoroutinePriority Coroutine::_WaitResumePriority(int event) noexcept
{
    CoroutinePriority priority = CO_PRIORITY_NORMAL;

    /**
     * MLFQ: 运行时长超过时间片 → 降级以让出 CPU 给其他协程
     *
     * 1ms
     */
    constexpr uint64_t kMlfqTimeSliceUs = 1000;
    if (m_last_run_us > kMlfqTimeSliceUs) {
        if (m_mlfq_demotions < 3)
            m_mlfq_demotions++;
        priority = CO_PRIORITY_LOW;
    } else if (m_mlfq_demotions > 0) {

        /**
         * 运行时间收敛 → 逐步恢复优先级
         */
        m_mlfq_demotions--;
    }

    /**
     * 超时和取消覆盖 MLFQ，恢复清理不必等待普通工作。
     */
    if (event & (POLL_EVENT_TIMEOUT | POLL_EVENT_CANCELLED))
        return CO_PRIORITY_CRITICAL;
    return priority;
}

void Coroutine::OnCoPollEvent(const CoPollEvent& ev, int event, int custom_key)
{
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS

    /**
     * 首胜方在重新入队前收尾；等待栈退出时看到凭证已摘取，不会重复结算。
     */
    if (auto* wait = m_diag_active_sync_wait.exchange(nullptr, std::memory_order_acq_rel))
        diagnostics::detail::RecordWaitEnd(wait->m_token, false);

    const auto expected_gen = diagnostics::detail::ActiveGeneration();
    const auto wake_ns =
        bbt_unlikely(expected_gen != 0) && diagnostics::detail::TryAdmitSample(GetId(), expected_gen) ? DiagNowNs() : 0;
    _EndDiagPollWait();
#endif

    /**
     * 唤醒原因掩码统一归一化为 PollEventType 保存：fd 位从回调交付的
     * EventOpt 口径换名（READABLE/WRITEABLE 位值互换），runtime 高位
     * 原样保留；GetLastResumeEvent / FdWaitEpochValid / Wait 决议都只
     * 读这份归一化掩码，不与原始 EventOpt 混比。
     */
    const int resume_event = NormalizeTriggerEvent(static_cast<short>(event));
    const auto priority = _WaitResumePriority(resume_event);
    m_last_resume_event = resume_event;

    if (bbt_unlikely(m_is_external) && m_storage.external.runtime != nullptr) {
        if (ev.GetNotifyValue().HasValue())
            m_storage.external.runtime->last_wake_payload = ev.GetNotifyValue();
        else
            m_storage.external.runtime->last_wake_payload.reset();
    }

    /**
     * await_event 即将被消费清空，先把本次等待的 fd 与登记时采样的
     * 代际捕获下来——恢复后的 syscall 重试边界据此识别 close+reuse，
     * 覆盖「正常事件已就绪但尚未恢复」的调度间隙（此时 waiter 已被摘除，
     * 仅 epoch 仍能证明 fd 是否已换代）。
     */
    m_last_wait_fd = ev.GetFd();
    m_last_wait_epoch = ev.GetWaitEpoch();

    /**
     * 唤醒即清等待现场
     */
    m_parked_us = 0;

    /**
     * 日志装配不分配：本函数经 _Complete 的 callback 在 Processer 原生栈
     * 执行，to_string 拼接的 bad_alloc 会中断唤醒回调（_SetAwaitEvent 与
     * 入队被跳过）致协程悬挂。栈缓冲 snprintf 同型消除该逃逸点。
     */
#ifdef BBT_COROUTINE_DEBUG_PRINT
    char trigger_log[160];
    std::snprintf(
        trigger_log,
        sizeof(trigger_log),
        "[CoEvent:Trigger] co=%llu trigger_event=%d id=%llu customkey=%d",
        static_cast<unsigned long long>(GetId()),
        static_cast<int>(event),
        static_cast<unsigned long long>(ev.GetId()),
        custom_key);
    g_bbt_dbgp_full(trigger_log);
#endif
    _SetAwaitEvent(nullptr);
    m_yield_disposition = CoroutineYieldDisposition::MANUAL;

    /**
     * 底层 Event 必须先析构，否则同一 FD 的下一次等待会在 ASIO 重复注册。
     */
    if (ev.HasPollerSource())
        g_bbt_poller->FlushDeferredEvents();
    if (m_base_parked) {
        m_base_parked = false;
        m_stats_scheduler->m_base_blocked_coroutines.fetch_sub(1, std::memory_order_relaxed);
    }
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS

    /**
     * 唤醒可能直接投递到全局队列，须在交出协程前记录就绪起点。
     */
    _StampDiagEnqueue();
    m_diag_wake_ns = m_diag_enqueue_gen == expected_gen ? wake_ns : 0;
#endif
    g_scheduler->OnActiveCoroutine(priority, this, m_wait_processer_id);
}

int Coroutine::GetLastResumeEvent() const noexcept
{
    return m_last_resume_event;
}

bool Coroutine::FdWaitEpochValid(bbt::pollevent::evutil_socket_t fd) const noexcept
{

    /**
     * 本次等待以 POLL_EVENT_CLOSED 结束，或 fd 代际在挂起期间被
     * BeginFdClose 推进，都说明 fd 数字可能已复用为新对象——重试 syscall
     * 会作用在错误对象上。等不到的 fd 事件（m_last_wait_fd<0 或 fd 不
     * 匹配）视为无代际信息，放行由原生 EBADF 兜底。
     */
    if (m_last_resume_event & POLL_EVENT_CLOSED)
        return false;
    if (m_last_wait_fd < 0 || m_last_wait_fd != fd)
        return true;
    return CoPollEvent::FdEpoch(fd) == m_last_wait_epoch;
}

size_t Coroutine::GetStackSize() const noexcept
{
    return m_is_external ? 0 : m_storage.native.GetStackSize();
}

int CoSleepMs(int ms)
{
    if (IsInExternalExecutionDomain())
        return -1;
    AssertWithInfo(g_bbt_tls_coroutine_co != nullptr, "must be in coroutine context");
    if (ms <= 0)
        return -1;

    return g_bbt_tls_coroutine_co->YieldUntilTimeout(ms);
}

} // namespace bbt::co::detail
