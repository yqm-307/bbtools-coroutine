#include <bbt/coroutine/detail/LocalThread.hpp>
#include <bbt/coroutine/detail/Processer.hpp>

namespace bbt::co::detail {

namespace {

/**
 * 平凡 TLS 观察槽不注册析构器；冷查询不触发 UPtr 的线程退出登记/分配。
 */
thread_local LocalThread* g_local_thread{nullptr};
} // namespace

LocalThread::~LocalThread() noexcept
{

    /**
     * 线程退出时 _tls 析构：把快速查询槽归零，否则 TryGetTLSInst() 会返回
     * 已释放的实例。g_local_thread 是平凡类型，没有析构顺序问题。
     */
    if (g_local_thread == this)
        g_local_thread = nullptr;
}

#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
LocalThread::UPtr& LocalThread::GetTLSInst()
{

    /**
     * 将新建实例发布到 g_local_thread，供 TryGetTLSInst() 只读查询。
     * 有实例并不代表已取得协程调度许可。
     */
    static thread_local UPtr _tls;
    if (_tls == nullptr)
        _tls = UPtr(new LocalThread);

    g_local_thread = _tls.get();
    return _tls;
}

#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
LocalThread* LocalThread::TryGetTLSInst() noexcept
{
    return g_local_thread;
}

std::shared_ptr<Processer> LocalThread::GetProcesser()
{
    if (m_coroutineSchedulingEnabled)
        return Processer::GetLocalProcesser();

    return nullptr;
}

void LocalThread::SetEnableUseCo(bool enabled)
{
    m_coroutineSchedulingEnabled = enabled;
}

bool LocalThread::EnableUseCo()
{
    return m_coroutineSchedulingEnabled;
}

} // namespace bbt::co::detail