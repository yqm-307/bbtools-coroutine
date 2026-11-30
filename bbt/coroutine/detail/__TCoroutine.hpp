/**
 * Coroutine.hpp 的模板实现；Event 由实例化方提供完整定义，调度头不引入 poller 后端。
 */
#pragma once
#include <utility>
#include <bbt/coroutine/detail/Coroutine.hpp>

namespace bbt::coroutine::detail {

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
    return event && _ParkOperation(event, deadline, [&] { return publish(event); });
}

} // namespace bbt::coroutine::detail
