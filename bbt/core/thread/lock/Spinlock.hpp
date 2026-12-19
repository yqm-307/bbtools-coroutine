/**
 * @file Spinlock.hpp
 * @brief 自旋锁实现（IBasicLockable）：POSIX 下用 pthread_spinlock_t，Windows 下用 std::atomic_flag。
 */
#pragma once
#include <bbt/core/thread/lock/ILock.hpp>
#ifndef _WIN32
#include <pthread.h>
#endif

namespace bbt::core::thread {

/**
 * @brief 自旋锁：取不到锁时在用户态空转，只适合极短临界区。
 * 不可递归（同线程重入是未定义行为），持锁期间不能阻塞（IO、等条件变量、让出协程）。POSIX 下 init/destroy
 * 失败只经 Assert 记录，而 Assert 在 NDEBUG 构建里只打印不终止，所以失败后会继续用未初始化的锁。
 */
class Spinlock : public IBasicLockable {
public:
    Spinlock(const Spinlock&) = delete;
    Spinlock& operator=(const Spinlock&) = delete;

    /**
     * @brief 构造并初始化自旋锁；初始化失败只经 Assert 记录。
     */
    Spinlock();

    /**
     * @brief 析构：销毁底层自旋锁；销毁前须确保无线程持有或访问该锁。
     */
    virtual ~Spinlock();

    /**
     * @brief 忙等直到拿到锁；同线程重入是未定义行为。
     */
    virtual void lock() override;

    /**
     * @brief 释放锁；调用线程必须持有该锁。
     */
    virtual void unlock() override;

    /**
     * @brief 单次尝试，不等待：拿到返回 true。
     */
    virtual bool try_lock() override;

private:
#ifndef _WIN32
    /**
     * -1 只是占位初值，构造时由 pthread_spin_init 覆盖
     */
    pthread_spinlock_t m_spin{-1};
#else
    std::atomic_flag m_flag = ATOMIC_FLAG_INIT;
#endif
};

} // namespace bbt::core::thread
