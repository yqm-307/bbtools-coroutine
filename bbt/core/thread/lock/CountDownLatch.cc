#include <bbt/core/thread/lock/CountDownLatch.hpp>
#include <chrono>

namespace bbt::core::thread {

CountDownLatch::CountDownLatch(int cot)
    : m_count(cot)
{
}

CountDownLatch::~CountDownLatch()
{
    /**
     * 析构时仍有线程在 Wait 属调用方违约。
     */
}

void CountDownLatch::Wait()
{
    std::unique_lock<std::mutex> lock(m_lock);
    /**
     * predicate 循环：防止 spurious wakeup 后在 m_count > 0 时提前返回。
     */
    m_cv.wait(lock, [this] { return m_count <= 0; });
}

int CountDownLatch::WaitTimeout(int timeout)
{
    std::unique_lock<std::mutex> lock(m_lock);
    if (m_count <= 0)
        return 0;
    if (timeout <= 0)
        return -1;
    /**
     * 使用 std::condition_variable::wait_for（单调时钟）规避系统墙钟跳变与 POSIX EINTR 重试复杂度。
     */
    const bool ready = m_cv.wait_for(lock, std::chrono::milliseconds(timeout), [this] { return m_count <= 0; });
    return ready ? 0 : -1;
}

void CountDownLatch::Down()
{
    /**
     * 与 Wait 同一把锁：否则唤醒可能落在等待者进入 wait 之前，通知丢失后永久挂起。
     * 已 <= 0 时不再递减，防止 INT_MIN 下界回绕成正数导致重新阻塞。
     */
    std::lock_guard<std::mutex> lock(m_lock);
    if (m_count <= 0)
        return;
    --m_count;
    if (m_count <= 0)
        m_cv.notify_all();
}

void CountDownLatch::Reset(int n)
{
    /**
     * 不持锁：只能在没有并发 Wait/WaitTimeout/Down 时调用（典型用法是上一轮等待全部返回后复用）。
     */
    m_count = n;
}

} // namespace bbt::core::thread
