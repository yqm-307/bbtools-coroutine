/**
 * @file CoSignal.hpp
 * @brief 可与其它等待源组合的一次性协程广播信号。
 */
#pragma once
#include <atomic>
#include <memory>
#include <mutex>
#include <bbt/coroutine/sync/WaitTypes.hpp>

namespace bbt::coroutine::sync {

/**
 * @brief 初始未置位，Set 后保持就绪，不消耗信号；不拥有业务操作或资源。
 * 调用方须保持对象存活到所有 Wait、WaitWithSignal 和 Set 调用返回。
 */
class CoSignal {
public:
    /**
     * @brief 发布信号并触发已登记等待。可从原生线程调用；不等待协程执行。
     * 重复调用无副作用，也不等待另一个正在广播的 Set。
     */
    void Set() noexcept;

    /**
     * @brief 查询是否已置位，不表示等待者已经恢复。
     */
    bool IsSet() const noexcept;

    /**
     * @brief 仅受管协程可调用；信号胜出返回 Completed。
     * 已取消或已过期的入口按 WaitOptions 返回，不建立等待。
     */
    WaitStatus Wait(const WaitOptions& options = {});

private:
    friend class CoWaiter;

    struct Registration {
        void (*trigger)(Registration&);
        std::shared_ptr<Registration>* prev{nullptr};
        std::shared_ptr<Registration> next;
    };

    template <class Event> struct WaitEntry;

    bool _Subscribe(const std::shared_ptr<Registration>& entry) noexcept;
    void _Unsubscribe(Registration& entry) noexcept;

    std::atomic<bool> m_isSet{false};
    std::mutex m_mutex;
    std::shared_ptr<Registration> m_first;
};

} // namespace bbt::coroutine::sync
