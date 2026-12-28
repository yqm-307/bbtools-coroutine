/**
 * Coroutine.hpp 的模板实现；Event 由实例化方提供完整定义，调度头不引入 poller 后端。
 */
#pragma once
#include <utility>
#include <bbt/coroutine/detail/Coroutine.hpp>

namespace bbt::co::detail {

template <class Event> std::shared_ptr<Event> Coroutine::_CreateCustomWait(std::function<bool(short)> on_interrupt)
{
    if (_HasAwait())
        return nullptr;
    auto event = std::make_shared<Event>(
        GetId(),
        [this](const auto& ev, int flags, int key) { OnCoPollEvent(*ev, flags, key); },
        std::move(on_interrupt));
    event->InitCustomEvent(0, nullptr);
    return event;
}

template <class Event, class Publish>
bool Coroutine::_WaitForOperation(
    std::chrono::steady_clock::time_point deadline, std::function<bool(short)> on_interrupt, Publish&& publish)
{
    const auto event = _CreateCustomWait<Event>(std::move(on_interrupt));
    if (!event)
        return false;

    /**
     * 发布只在本调用的原生协程栈上执行；事件不保存这个借用闭包。
     */
    return _ParkOperation(event, deadline, [&publish, &event] { return publish(event); });
}

} // namespace bbt::co::detail
