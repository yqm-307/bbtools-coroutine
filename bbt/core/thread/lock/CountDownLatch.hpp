/**
 * @file CountDownLatch.hpp
 * @brief 倒计数闩锁：计数降到 0 时唤醒全部等待者。
 */
#pragma once
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <boost/noncopyable.hpp>

namespace bbt::core::thread {

/**
 * @brief 倒计数闩锁。Down() 递减计数，减到 <= 0 时 notify_all 唤醒全部等待者。
 * 计数与唤醒同在一把互斥锁内完成，不会丢唤醒。Wait 阻塞调用线程的 OS 线程，在协程里调用会卡住整个
 * worker，不要用它等只由本 worker 推进的事件。
 */
class CountDownLatch : public boost::noncopyable {
public:
    /**
     * @brief 以初始计数 @p cot 构造；@p cot <= 0 时 Wait 立即返回。
     */
    CountDownLatch(int cot);

    /**
     * 须等所有 Wait/Down 返回后再析构，析构不唤醒在途等待者
     */
    ~CountDownLatch();

    /**
     * @brief 阻塞直到计数 <= 0。
     */
    void Wait();

    /**
     * @brief 等待计数归零或超时（@p timeout 毫秒，单调时钟）。
     * @return 0 表示计数已 <= 0；-1 表示超时。
     */
    int WaitTimeout(int timeout);

    /**
     * @brief 计数减一；减到 0 时唤醒全部等待者。
     * 已 <= 0 时幂等无操作（不会回绕为正数），之后 Wait 立即返回。
     */
    void Down();

    /**
     * @brief 直接复位计数，不加锁、不广播。
     * 只能在没有并发 Wait/WaitTimeout/Down 时调用：等待期间调用会让复查的等待者看到新的正计数而重新睡下，
     * 且收不到这次唤醒。
     */
    void Reset(int n);

private:
    /**
     * 剩余计数；Down 在锁内递减，Reset 例外，所以用 atomic
     */
    std::atomic_int m_count;

    /**
     * 保护计数与条件变量的"检查-等待"/"改计数-唤醒"配对
     */
    std::mutex m_lock;

    /**
     * 计数归零时唤醒全部等待者
     */
    std::condition_variable m_cv;
};

} // namespace bbt::core::thread
