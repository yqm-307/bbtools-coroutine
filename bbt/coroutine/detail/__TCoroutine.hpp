/**
 * Coroutine.hpp 的模板实现。节点类型由实际创建它的编译单元提供。
 */
#pragma once
#include <utility>
#include <bbt/coroutine/detail/Coroutine.hpp>

namespace bbt::coroutine::detail {

template <class Node> std::shared_ptr<Node> Coroutine::_CreateWaitNode(std::function<bool(short)> on_interrupt)
{
    if (_HasAwait())
        return nullptr;
    return std::make_shared<Node>(GetId(), [this](short event) { OnWaitNode(event); }, std::move(on_interrupt));
}

template <class Node, class Publish>
bool Coroutine::_WaitForOperation(
    std::chrono::steady_clock::time_point deadline, std::function<bool(short)> on_interrupt, Publish&& publish)
{
    const auto node = _CreateWaitNode<Node>(std::move(on_interrupt));
    return node && _ParkWaitNode(node, deadline, [&] { return publish(node); });
}

} // namespace bbt::coroutine::detail
