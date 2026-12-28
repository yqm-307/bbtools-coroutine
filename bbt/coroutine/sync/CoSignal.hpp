/**
 * @file CoSignal.hpp
 * @brief 唤醒所有等待者且保持就绪的一次性协程广播信号。
 */
#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <bbt/coroutine/sync/WaitTypes.hpp>

namespace bbt::co::detail {
struct ExternalSyncAccess;
} // namespace bbt::co::detail

namespace bbt::co::sync {

/**
 * @brief 初始未通知，首次通知后保持就绪，等待不会消耗信号；不拥有业务操作或资源。
 * 调用方须保持对象存活到所有 Wait 和 Notify 调用返回。
 */
class CoSignal {
public:
    using SPtr = std::shared_ptr<CoSignal>;

    /**
     * @brief 创建一次性广播信号。
     */
    static SPtr Create();

#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    CoSignal() noexcept
        : m_diag_flag(0)
    {
    }

#endif
    /**
     * @brief 通知所有已登记的等待者，后续等待也能观察到通知。
     * 可从原生线程调用；不等待协程执行。重复通知无副作用，也不等待正在进行的广播。
     */
    void Notify() noexcept;

    /**
     * @brief 仅受管协程可调用；信号胜出返回 Completed。
     * 已取消或已过期的入口按 WaitOptions 返回，不建立等待。
     */
    WaitStatus Wait(const WaitOptions& options = {});

private:
    friend struct detail::ExternalSyncAccess;
    struct Registration;

    bool _Subscribe(const std::shared_ptr<Registration>& entry) noexcept;
    void _Unsubscribe(Registration& entry) noexcept;

    std::atomic<bool> m_notified{false};
#ifdef BBT_COROUTINE_ENABLE_DIAGNOSTICS
    std::uint8_t m_diag_flag : 1;
#endif
    std::mutex m_mutex;
    std::shared_ptr<Registration> m_first;
};

} // namespace bbt::co::sync
