#pragma once
#include <bbt/coroutine/detail/Define.hpp>

namespace bbt::co::detail {

/**
 * @brief 每线程一份的协程调度许可；实例由 thread_local 持有到线程退出。
 *  线程可以调度协程，不代表此刻正在执行受管协程。
 */
class LocalThread {
public:
    typedef std::unique_ptr<LocalThread> UPtr;
    ~LocalThread() noexcept;

    /**
     * @brief 取当前线程的实例，没有则创建；返回的 UPtr& 由线程持有，调用方不接管、不移动。
     */
    static UPtr& GetTLSInst();

    /**
     * 只读查询不得为原生线程分配 TLS 辅助对象；没建过实例就返回 nullptr。
     */
    static LocalThread* TryGetTLSInst() noexcept;

    /**
     * @brief 取当前线程的 Processer；没有协程调度许可时为空。
     *  开启后转调 Processer::GetLocalProcesser()，本地没有时会惰性建一个未登记到运行时的实例。
     */
    std::shared_ptr<Processer> GetProcesser();

    /**
     * @brief 标记当前线程可以运行协程；只由该线程自己在进入 worker 调度循环前调用（写的是本线程 TLS）。
     */
    void SetEnableUseCo(bool enabled);

    /**
     * @brief 当前线程是否有协程调度许可；判断调用点是否在受管协程中应使用 IsInCoroutineContext()。
     */
    bool EnableUseCo();

private:
    /**
     * 同线程读写；volatile 是既有声明，不承担跨线程同步语义
     */
    volatile bool m_coroutineSchedulingEnabled{false};
};

/**
 * @brief 只读查询当前线程是否正处于外部执行体切片内；用于执行域隔离与原生挂起接口拒绝。
 */
bool IsInExternalExecutionDomain() noexcept;

} // namespace bbt::co::detail