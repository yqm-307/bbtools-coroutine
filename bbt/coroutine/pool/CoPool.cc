/**
 * @file CoPool.cc
 * @brief 固定数量协程池：任务提交、异常隔离与取消式停机。
 */
#include <bbt/coroutine/pool/Work.hpp>
#include <bbt/coroutine/pool/CoPool.hpp>
#include <bbt/coroutine/coroutine.hpp>
#include <bbt/coroutine/sync/CoWaiter.hpp>
#include <bbt/coroutine/detail/Coroutine.hpp>
#include <bbt/coroutine/detail/GlobalConfig.hpp>
#include <bbt/coroutine/detail/Hook.hpp>
#include <bbt/coroutine/detail/LocalThread.hpp>
#include <bbt/coroutine/detail/Stack.hpp>
#include <bbt/coroutine/detail/StackPool.hpp>
#include <bbt/coroutine/syntax/SyntaxMacro.hpp>
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
#include <bbt/coroutine/diagnostic/detail/DiagHooks.hpp>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <thread>
#include <utility>

namespace bbt::coroutine::pool {

namespace {
using ClassKey = std::pair<size_t, bool>;

constexpr int kShutdownPollMs = 1;
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS

/**
 * 两种队列都随任务移交时戳，不依赖 Work 的地址或 worker 的 TLS。
 */
struct QueuedWork final : Work {
    using Work::Work;
    QueuedWork() = default;

    explicit QueuedWork(Work&& work) noexcept
        : Work(std::move(work))
    {
    }

    void StampEnqueue() noexcept
    {
        const auto gen = diagnostics::detail::ActiveGeneration();
        if (bbt_unlikely(gen != 0)) {
            static std::atomic_uint64_t next_task_id{1};
            const auto id = next_task_id.fetch_add(1, std::memory_order_relaxed);
            if (diagnostics::detail::TryAdmitSample(id, gen)) {
                enqueue_generation = gen;
                task_id = id;
                enqueue_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
            }
        }
    }

    std::uint64_t enqueue_generation{0};
    std::uint64_t enqueue_ns{0};
    std::uint64_t task_id{0};
};

/**
 * 活动记录归本次任务栈帧所有，不随复用的 worker 保留。
 */
struct ScopedPoolTaskDiagnostic {
    diagnostics::detail::WaitToken token;

    ~ScopedPoolTaskDiagnostic()
    {
        if (token.valid())
            diagnostics::detail::RecordPoolTaskEnd(token);
    }
};
#else
using QueuedWork = Work;
#endif
} // namespace

/**
 * 一个持久唤醒信号：sequence 记录每次入队/关闭，waiters 只保存当前挂起的 worker。
 */
struct CoPool::WaitSignal {
    /**
     * 读取与此信号对应的 worker 和任务队列的计数，不取得等待队列锁。
     */
    CoPoolClassStats ReadStats(uint64_t workers_total) const noexcept
    {
        CoPoolClassStats stats;
        stats.workers_total = workers_total;
        stats.workers_active = workers_total - exited_workers.load(std::memory_order_relaxed);
        stats.running = running.load(std::memory_order_relaxed);
        stats.submitted_total = submitted.load(std::memory_order_relaxed);
        stats.completed_total = completed.load(std::memory_order_relaxed);
        stats.rejected_full_total = rejected_full.load(std::memory_order_relaxed);
        stats.rejected_closed_total = rejected_closed.load(std::memory_order_relaxed);
        stats.cancelled_on_drain_total = cancelled_on_drain.load(std::memory_order_relaxed);
        stats.unhandled_exception_total = unhandled_exceptions.load(std::memory_order_relaxed);
        return stats;
    }

    std::mutex mutex;
    std::deque<sync::CoWaiter::SPtr> waiters;
    std::atomic_uint64_t sequence{0};
    std::unique_ptr<moodycamel::ConcurrentQueue<QueuedWork>> default_queue;
    std::atomic_uint64_t exited_workers{0};
    std::atomic_uint64_t running{0};
    std::atomic_uint64_t submitted{0};
    std::atomic_uint64_t completed{0};
    std::atomic_uint64_t rejected_full{0};
    std::atomic_uint64_t rejected_closed{0};
    std::atomic_uint64_t cancelled_on_drain{0};
    std::atomic_uint64_t unhandled_exceptions{0};
};

/**
 * 一个尺寸类的运行态：路由键、固定 worker 数、有界队列与它自己的等待原语。
 */
struct CoPool::ClassState {
    StackRequest request{0, false};
    ClassKey key{0, false};
    size_t worker_num{0};
    size_t capacity{0};
    std::mutex mutex;
    std::deque<Work*> queue;
    std::unique_ptr<WaitSignal> signal;
};

std::shared_ptr<CoPool> CoPool::Create(int max_co)
{
    return std::make_shared<CoPool>(max_co);
}

std::shared_ptr<CoPool> CoPool::Create(const CoPoolOptions& options)
{
    return std::make_shared<CoPool>(options);
}

CoPool::CoPool(int max)
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    : m_diag_flag(0)
    , m_max_co_num(max)
#else
    : m_max_co_num(max)
#endif
    , m_work_signal(std::make_unique<WaitSignal>())
{
    Assert(m_max_co_num > 0);
    m_work_signal->default_queue = std::make_unique<moodycamel::ConcurrentQueue<QueuedWork>>();
    _Start();
}

CoPool::CoPool(const CoPoolOptions& options)
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    : m_diag_flag(0)
    , m_work_signal(std::make_unique<WaitSignal>())
#else
    : m_work_signal(std::make_unique<WaitSignal>())
#endif
{
    _StartRouted(options);
}

CoPool::~CoPool()
{
    try {
        Release();
    } catch (...) {
        /**
         * Release 失败时 worker 仍可能持有 this；继续析构会把它们变成悬空访问。
         * 析构不能向外抛出，只能终止进程保留内存安全。
         */
        std::terminate();
    }
}

int CoPool::Submit(const CoPoolWorkCallback& workfunc)
{

    /**
     * 尺寸路由池没有默认尺寸：不替调用方挑一个类，直接拒绝。
     */
    if (!m_classes.empty()) {
        m_rejected_no_class.fetch_add(1, std::memory_order_relaxed);
        return -1;
    }

    if (!_EnqueueDefault(Work(workfunc)))
        return -1;

    _NotifyOne(*m_work_signal);
    return 0;
}

int CoPool::Submit(CoPoolWorkCallback&& workfunc)
{
    if (!m_classes.empty()) {
        m_rejected_no_class.fetch_add(1, std::memory_order_relaxed);
        return -1;
    }

    if (!_EnqueueDefault(Work(std::move(workfunc))))
        return -1;

    _NotifyOne(*m_work_signal);
    return 0;
}

CoPoolSubmitStatus CoPool::Submit(StackRequest request, const CoPoolWorkCallback& workfunc)
{
    auto* state = _FindClass(request);
    if (state == nullptr) {
        m_rejected_no_class.fetch_add(1, std::memory_order_relaxed);
        return CoPoolSubmitStatus::NoExactClass;
    }

    Work* work = nullptr;
    try {
        work = new (std::nothrow) QueuedWork(workfunc);
    } catch (...) {
        return CoPoolSubmitStatus::AllocationFailed;
    }
    if (work == nullptr)
        return CoPoolSubmitStatus::AllocationFailed;

    const auto status = _Enqueue(*state, work);
    if (status != CoPoolSubmitStatus::Accepted)
        delete work;
    return status;
}

CoPoolSubmitStatus CoPool::Submit(StackRequest request, CoPoolWorkCallback&& workfunc)
{
    auto* state = _FindClass(request);
    if (state == nullptr) {
        m_rejected_no_class.fetch_add(1, std::memory_order_relaxed);
        return CoPoolSubmitStatus::NoExactClass;
    }

    Work* work = nullptr;
    try {
        work = new (std::nothrow) QueuedWork(std::move(workfunc));
    } catch (...) {
        return CoPoolSubmitStatus::AllocationFailed;
    }
    if (work == nullptr)
        return CoPoolSubmitStatus::AllocationFailed;

    const auto status = _Enqueue(*state, work);
    if (status != CoPoolSubmitStatus::Accepted)
        delete work;
    return status;
}

std::future<void> CoPool::SubmitWithFuture(const CoPoolWorkCallback& workfunc)
{

    /**
     * 尺寸路由池没有默认尺寸：future 提交同样必须显式带栈规格。
     */
    if (!m_classes.empty()) {
        m_rejected_no_class.fetch_add(1, std::memory_order_relaxed);
        return {};
    }

    /**
     * 未执行的任务随 Work 析构兑现 broken_promise，失败分支不必 set_exception。
     */
    auto promise = std::make_shared<std::promise<void>>();
    auto future = promise->get_future();

    if (!_EnqueueDefault(Work(workfunc, std::move(promise))))
        return {};

    _NotifyOne(*m_work_signal);
    return future;
}

std::future<void> CoPool::SubmitWithFuture(CoPoolWorkCallback&& workfunc)
{
    if (!m_classes.empty()) {
        m_rejected_no_class.fetch_add(1, std::memory_order_relaxed);
        return {};
    }

    auto promise = std::make_shared<std::promise<void>>();
    auto future = promise->get_future();

    if (!_EnqueueDefault(Work(std::move(workfunc), std::move(promise))))
        return {};

    _NotifyOne(*m_work_signal);
    return future;
}

void CoPool::SetExceptionCallback(std::function<void(std::exception_ptr)> callback)
{

    /**
     * 回调在 worker 协程里、任务异常之后执行；这里只换引用，交付侧在锁外拷贝一份再调用。
     */
    std::lock_guard<std::mutex> lock(m_exception_cb_mtx);
    m_exception_callback = std::move(callback);
}

uint64_t CoPool::GetUnhandledExceptionCount() const noexcept
{
    return m_unhandled_exception_count.load(std::memory_order_relaxed);
}

CoPoolStats CoPool::GetStats() const noexcept
{
    CoPoolStats stats;
    stats.routed_mode = !m_classes.empty();
    stats.closed = !m_is_running.load(std::memory_order_acquire);
    stats.rejected_no_class_total = m_rejected_no_class.load(std::memory_order_relaxed);
    stats.unhandled_exception_total = m_unhandled_exception_count.load(std::memory_order_relaxed);

    const auto accumulate = [&](const CoPoolClassStats& entry) {
        stats.workers_total += entry.workers_total;
        stats.workers_active += entry.workers_active;
        stats.running += entry.running;
        stats.queued += entry.queued;
        stats.queue_capacity +=
            std::min(entry.queue_capacity, std::numeric_limits<uint64_t>::max() - stats.queue_capacity);
        stats.submitted_total += entry.submitted_total;
        stats.completed_total += entry.completed_total;
        stats.rejected_full_total += entry.rejected_full_total;
        stats.rejected_closed_total += entry.rejected_closed_total;
        stats.cancelled_on_drain_total += entry.cancelled_on_drain_total;
    };
    if (!stats.routed_mode) {
        auto entry = m_work_signal->ReadStats(m_created_workers.load(std::memory_order_relaxed));
        entry.queued = m_work_signal->default_queue->size_approx();
        accumulate(entry);
        return stats;
    }

    try {
        stats.classes.reserve(m_classes.size());
    } catch (...) {

        /**
         * 仍从各类采样，保留池级统计。
         */
    }
    const bool include_classes = stats.classes.capacity() >= m_classes.size();
    for (const auto& state : m_classes) {
        CoPoolClassStats entry;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            entry = state->signal->ReadStats(state->worker_num);
            entry.queued = state->queue.size();
        }
        entry.request = state->request;
        entry.queue_capacity = state->capacity;
        accumulate(entry);
        if (include_classes)
            stats.classes.push_back(entry);
    }
    return stats;
}

void CoPool::_RecordUnhandledException(WaitSignal& signal) noexcept
{
    signal.unhandled_exceptions.fetch_add(1, std::memory_order_relaxed);
    m_unhandled_exception_count.fetch_add(1, std::memory_order_relaxed);
}

void CoPool::_HandleWorkException(Work* work, const std::exception_ptr& eptr, WaitSignal& signal) noexcept
{

    /**
     * 1. future 路径优先：异常随任务交付调用方，不参与池级策略
     */
    if (work->HasPromise()) {
        work->SetException(eptr);
        return;
    }

    /**
     * 2. 回调路径：交付异常；回调自身异常同样隔离（仅计数）
     */
    std::function<void(std::exception_ptr)> callback{nullptr};
    {
        std::lock_guard<std::mutex> lock(m_exception_cb_mtx);
        callback = m_exception_callback;
    }

    if (callback != nullptr) {
        try {
            callback(eptr);
        } catch (...) {
            _RecordUnhandledException(signal);
        }
        return;
    }

    /**
     * 3. 忽略路径：记录
     */
    _RecordUnhandledException(signal);
}

void CoPool::_HandleWorkerException(const std::exception_ptr& eptr, WaitSignal& signal) noexcept
{
    /**
     * Wait/condition infrastructure failure invalidates the fixed-worker guarantee.
     * Stop admission first so no caller can enqueue work after the failure is visible.
     */
    _Seal();
    _RecordUnhandledException(signal);

    /**
     * This path is noexcept and deliberately does not invoke the user callback: callback
     * delivery is a task-exception contract, while a failed wakeup primitive must only
     * make the pool fail closed and observable through submission/release state.
     */
    (void)eptr;
    try {
        if (m_work_signal != nullptr)
            _NotifyAll(*m_work_signal);
    } catch (...) {
    }
    for (const auto& state : m_classes) {
        try {
            if (state->signal != nullptr)
                _NotifyAll(*state->signal);
        } catch (...) {
        }
    }
}

void CoPool::_RunWork(Work* work, WaitSignal& signal) noexcept
{
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    ScopedPoolTaskDiagnostic diag_task{};
    const auto& queued = *static_cast<const QueuedWork*>(work);
    const auto expected_gen = queued.enqueue_generation;
    if (bbt_unlikely(expected_gen != 0) && diagnostics::detail::ActiveGeneration() == expected_gen) {
        diag_task.token = diagnostics::detail::RecordPoolTaskBegin(
            expected_gen,
            reinterpret_cast<std::uintptr_t>(this),
            queued.task_id,
            GetLocalCoroutineId(),
            queued.enqueue_ns);
    }
#endif

    /**
     * 异常隔离：worker 协程吞掉任务异常并记录/交付，保证池持续工作，
     * 且本协程不因异常逃逸而终结（否则退出账目永远凑不齐，Release 挂起）。
     */
    signal.running.fetch_add(1, std::memory_order_relaxed);
    try {
        work->Invoke();
        work->SetFinished();
    } catch (...) {
        _HandleWorkException(work, std::current_exception(), signal);
    }
    signal.completed.fetch_add(1, std::memory_order_relaxed);
    signal.running.fetch_sub(1, std::memory_order_relaxed);
}

void CoPool::Release()
{
    if (_IsInPoolWorker())
        throw std::logic_error("CoPool::Release cannot wait for its own worker");

    _Seal();
    _WaitWorkersExit();
    _DrainQueues();
}

void CoPool::_Seal() noexcept
{
    std::lock_guard<std::mutex> lock(m_work_queue_mutex);
    m_is_running.store(false, std::memory_order_release);
}

void CoPool::_WaitWorkersExit()
{

    /**
     * Co 域必须让出而不是阻塞线程：池可能运行在唯一的 Processer 上，
     * 原生等待会让被等的 worker 永远得不到执行。
     */
    const bool in_co = (GetLocalCoroutineId() != 0);
    while (m_exited_workers.load(std::memory_order_acquire) < m_created_workers.load(std::memory_order_acquire)) {
        if (m_work_signal != nullptr)
            _NotifyAll(*m_work_signal);
        for (const auto& state : m_classes)
            _NotifyAll(*state->signal);

        if (in_co) {
            /**
             * 取消态的 bbtco_sleep 会直接返回，不会让出当前 Processer；构造回滚
             * 必须暂时采用无条件让出，否则单 Processer 下 worker 永远得不到运行。
             */
            if (g_bbt_tls_coroutine_co != nullptr && g_bbt_tls_coroutine_co->IsCancelRequested())
                g_bbt_tls_coroutine_co->YieldAndPushGCoQueue();
            else
                bbtco_sleep(kShutdownPollMs);
        } else
            std::this_thread::sleep_for(std::chrono::milliseconds(kShutdownPollMs));
    }
}

void CoPool::_DrainQueues() noexcept
{
    /**
     * _Seal 已与默认入队串行化，不会再有新任务；释放 Work 可能析构用户捕获，不能持队列锁。
     */
    if (auto& queue = m_work_signal->default_queue) {
        for (;;) {
            QueuedWork work;
            if (!queue->try_dequeue(work))
                break;
            m_work_signal->cancelled_on_drain.fetch_add(1, std::memory_order_relaxed);
        }
    }

    for (auto& state : m_classes) {
        for (;;) {
            Work* work = nullptr;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->queue.empty())
                    break;
                work = state->queue.front();
                state->queue.pop_front();
                state->signal->cancelled_on_drain.fetch_add(1, std::memory_order_relaxed);
            }
            delete work;
        }
    }
}

bool CoPool::_IsInPoolWorker() const
{
    const auto id = GetLocalCoroutineId();
    if (id == 0)
        return false;

    std::lock_guard<std::mutex> lock(m_worker_ids_mutex);
    return std::find(m_worker_ids.begin(), m_worker_ids.end(), id) != m_worker_ids.end();
}

void CoPool::_RecordWorkerId()
{
    const auto id = GetLocalCoroutineId();
    if (id == 0)
        return;

    std::lock_guard<std::mutex> lock(m_worker_ids_mutex);
    m_worker_ids.push_back(id);
}

CoPool::ClassState* CoPool::_FindClass(StackRequest request) const
{
    if (!request.usable_bytes)
        return nullptr;

    size_t usable = 0;
    try {
        usable = detail::Stack::NormalizeSize(request.usable_bytes);
    } catch (...) {

        /**
         * 尺寸溢出/对齐失败没有匹配类，按显式拒绝处理
         */
        return nullptr;
    }

    const ClassKey key{usable, request.protect};
    for (const auto& state : m_classes)
        if (state->key == key)
            return state.get();
    return nullptr;
}

bool CoPool::_EnqueueDefault(Work&& work)
{
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS

    /**
     * 若投递失败，锁须先于任务析构释放，因为析构可能运行用户捕获对象的代码。
     */
    QueuedWork queued(std::move(work));
#else
    auto& queued = work;
#endif
    std::lock_guard<std::mutex> lock(m_work_queue_mutex);
    if (!m_is_running.load(std::memory_order_acquire)) {
        m_work_signal->rejected_closed.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    queued.StampEnqueue();
#endif
    if (!m_work_signal->default_queue->enqueue(std::move(queued)))
        return false;
    m_work_signal->submitted.fetch_add(1, std::memory_order_relaxed);
    return true;
}

CoPoolSubmitStatus CoPool::_Enqueue(ClassState& state, Work* work)
{
    {
        std::lock_guard<std::mutex> lock(state.mutex);

        /**
         * 与 Release 的排空在同一把类锁下判定：封口之后到达的提交不会被
         * 漏在队列里，封口之前入队的任务一定被排空。
         */
        if (!m_is_running.load(std::memory_order_acquire)) {
            state.signal->rejected_closed.fetch_add(1, std::memory_order_relaxed);
            return CoPoolSubmitStatus::Released;
        }
        if (state.queue.size() >= state.capacity) {
            state.signal->rejected_full.fetch_add(1, std::memory_order_relaxed);
            return CoPoolSubmitStatus::QueueFull;
        }
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
        static_cast<QueuedWork*>(work)->StampEnqueue();
#endif
        try {
            state.queue.push_back(work);
        } catch (...) {
            return CoPoolSubmitStatus::AllocationFailed;
        }
        state.signal->submitted.fetch_add(1, std::memory_order_relaxed);
    }

    _NotifyOne(*state.signal);
    return CoPoolSubmitStatus::Accepted;
}

void CoPool::_Start()
{
    const StackRequest request{
        g_bbt_coroutine_config->RuntimeSnapshot().stack_size, g_bbt_coroutine_config->RuntimeSnapshot().stack_protect};
    m_worker_ids.reserve(static_cast<size_t>(m_max_co_num));
    try {

        /**
         * 启动工作协程
         */
        for (int i = 0; i < m_max_co_num; ++i)
            _StartWorker(request, nullptr, "work co");

    } catch (...) {
        _AbortStart();
        throw;
    }
}

void CoPool::_StartWorker(StackRequest request, ClassState* state, const char* desc)
{

    /**
     * 先记账再登记：worker 可能在登记返回后立刻开始/结束，exited 不能超过 created。
     */
    ++m_created_workers;
    try {
        auto body = [this, state]() {
            auto& signal = state ? *state->signal : *m_work_signal;
            try {
                _RecordWorkerId();
                if (state != nullptr)
                    _WorkCoRoute(*state);
                else
                    _WorkCo();
            } catch (...) {
                _HandleWorkerException(std::current_exception(), signal);
            }
            signal.exited_workers.fetch_add(1, std::memory_order_relaxed);
            m_exited_workers.fetch_add(1, std::memory_order_acq_rel);
        };
        g_scheduler->RegistCoroutineTask(request, body, {}, desc);
    } catch (...) {
        --m_created_workers;
        throw;
    }
}

void CoPool::_StartRouted(const CoPoolOptions& options)
{
    if (options.classes.empty())
        throw std::invalid_argument("CoPool: at least one stack class is required");

    std::vector<std::unique_ptr<ClassState>> classes;
    classes.reserve(options.classes.size());
    size_t total_workers = 0;
    for (const auto& config : options.classes) {
        if (!config.worker_num)
            throw std::invalid_argument("CoPool: class worker count must be positive");
        if (!config.queue_capacity)
            throw std::invalid_argument("CoPool: class queue capacity must be positive");

        /**
         * 0 字节在这里就抛 invalid_argument；规范化后再判重，避免 12 KiB 与 12 KiB+1 同桶。
         */
        const size_t usable = detail::Stack::NormalizeSize(config.request.usable_bytes);
        const ClassKey key{usable, config.request.protect};
        for (const auto& other : classes)
            if (other->key == key)
                throw std::invalid_argument("CoPool: duplicate stack class");

        if (total_workers > std::numeric_limits<size_t>::max() - config.worker_num)
            throw std::length_error("CoPool: worker count overflow");
        total_workers += config.worker_num;

        auto state = std::make_unique<ClassState>();
        state->request = StackRequest{usable, config.request.protect};
        state->key = key;
        state->worker_num = config.worker_num;
        state->capacity = config.queue_capacity;
        state->signal = std::make_unique<WaitSignal>();
        classes.push_back(std::move(state));
    }

    /**
     * 创建前容量校验：worker 栈要在当前 StackPool 策略里真正可接纳，
     * 不通过就不留半个池。查询是只读快照，真实分配仍可能失败，失败走下面的回滚。
     */
    for (const auto& state : classes)
        if (!g_bbt_stackpoll->CanAdmit(state->request, state->worker_num))
            throw std::runtime_error("CoPool: class workers exceed the stack budget");

    if (total_workers == std::numeric_limits<size_t>::max())
        throw std::length_error("CoPool: worker count overflow");
    m_worker_ids.reserve(total_workers);
    m_classes = std::move(classes);

    try {
        for (const auto& state : m_classes)
            for (size_t i = 0; i != state->worker_num; ++i)
                _StartWorker(state->request, state.get(), "copool worker");

    } catch (...) {
        _AbortStart();
        throw;
    }
}

void CoPool::_AbortStart() noexcept
{

    /**
     * 已登记的 worker 看到封口后会立即退出并归还栈；等到它们真实离开，
     * 调用方的析构（shared_ptr 未交付）才不会撕掉在跑协程引用的成员。
     */
    _Seal();
    _WaitWorkersExit();
}

void CoPool::_WaitForWork(WaitSignal& signal, uint64_t observed_sequence)
{
    auto waiter = sync::CoWaiter::Create();
    waiter->WaitWithCallback([this, &signal, waiter, observed_sequence]() {
        bool notify = false;
        {
            std::lock_guard<std::mutex> lock(signal.mutex);
            signal.waiters.push_back(waiter);
            if (!m_is_running.load(std::memory_order_acquire)
                || signal.sequence.load(std::memory_order_acquire) != observed_sequence) {
                signal.waiters.pop_back();
                notify = true;
            }
        }
        if (notify)
            waiter->Notify();
        return true;
    });
}

void CoPool::_NotifyOne(WaitSignal& signal) noexcept
{
    sync::CoWaiter::SPtr waiter;
    {
        std::lock_guard<std::mutex> lock(signal.mutex);
        signal.sequence.fetch_add(1, std::memory_order_release);
        if (!signal.waiters.empty()) {
            waiter = signal.waiters.front();
            signal.waiters.pop_front();
        }
    }

    while (waiter != nullptr) {
        try {
            if (waiter->Notify() == 0)
                return;
        } catch (...) {
        }
        std::lock_guard<std::mutex> lock(signal.mutex);
        if (signal.waiters.empty())
            return;
        waiter = signal.waiters.front();
        signal.waiters.pop_front();
    }
}

void CoPool::_NotifyAll(WaitSignal& signal) noexcept
{
    std::deque<sync::CoWaiter::SPtr> waiters;
    {
        std::lock_guard<std::mutex> lock(signal.mutex);
        signal.sequence.fetch_add(1, std::memory_order_release);
        waiters.swap(signal.waiters);
    }
    for (const auto& waiter : waiters) {
        try {
            waiter->Notify();
        } catch (...) {
        }
    }
}

void CoPool::_WorkCo()
{
    while (m_is_running.load(std::memory_order_acquire)) {
        const auto observed_sequence = m_work_signal->sequence.load(std::memory_order_acquire);
        QueuedWork work;
        if (!m_work_signal->default_queue->try_dequeue(work)) {
            _WaitForWork(*m_work_signal, observed_sequence);
            continue;
        }

        _RunWork(&work, *m_work_signal);
    }
}

void CoPool::_WorkCoRoute(ClassState& state)
{
    while (m_is_running.load(std::memory_order_acquire)) {
        const auto observed_sequence = state.signal->sequence.load(std::memory_order_acquire);
        Work* work = nullptr;
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            if (!state.queue.empty()) {
                work = state.queue.front();
                state.queue.pop_front();
            }
        }

        if (work == nullptr) {
            _WaitForWork(*state.signal, observed_sequence);
            continue;
        }

        _RunWork(work, *state.signal);
        delete work;
    }
}

} // namespace bbt::coroutine::pool
