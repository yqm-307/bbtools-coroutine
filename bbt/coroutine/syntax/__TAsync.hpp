/**
 * @file __TAsync.hpp
 * @brief Async.hpp 的参数绑定与操作消费实现。
 */
#pragma once

#include <tuple>

#include <bbt/coroutine/object/CoRuntimeOnly.hpp>
#include <bbt/coroutine/syntax/Async.hpp>

namespace bbt::coroutine::detail {

template <class T, bool CrossDomainSafe> bbt_co_async T AsyncOperation<T, CrossDomainSafe>::Run() &&
{
    RequireCoroutineContext();
    if (!m_body) {
        throw std::logic_error("async operation already consumed");
    }
    auto body = std::move(m_body);
    return body->Run();
}

template <class F, class... Args, class Result, class>
AsyncOperation<Result, IsCrossDomainSafe_v<std::decay_t<F>, std::decay_t<Args>..., Result>>
BindAsyncOperation(F&& callable, Args&&... args)
{
    constexpr bool kSafe = IsCrossDomainSafe_v<std::decay_t<F>, std::decay_t<Args>..., Result>;
    return AsyncOperation<Result, kSafe>(
        [fn = std::decay_t<F>(std::forward<F>(callable)),
         saved = std::tuple<std::decay_t<Args>...>(std::forward<Args>(args)...)]() mutable -> Result {
            return std::apply(std::move(fn), std::move(saved));
        });
}

} // namespace bbt::coroutine::detail
