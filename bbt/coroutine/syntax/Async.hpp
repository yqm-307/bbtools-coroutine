/**
 * @file Async.hpp
 * @brief `bbt_co_async` / `bbt_co_bind` / `bbt_co_await` / `bbt_co_fire` 的异步操作契约。
 *
 * 顺序 async 函数使用普通 C++ 调用和返回；只有 `bbt_co_bind` 保存操作而不执行。
 */
#pragma once

#include <functional>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <bbt/coroutine/detail/Scheduler.hpp>
#include <bbt/coroutine/object/CoRuntimeOnly.hpp>

/**
 * @brief 标记可能挂起的函数：`bbt_co_async int Fetch()`。
 *
 * 只为 Clang 检查提供注解，不改变函数类型或运行时行为。函数调用时立即执行，使用原生 `return`。
 */
#if defined(__clang__)
#define bbt_co_async [[clang::annotate("bbt.may_suspend")]]
#else
#define bbt_co_async
#endif

/**
 * @brief 标记可能挂起的调用：`bbt_co_await Fetch()`。
 *
 * 展开为空，按普通 C++ 规则求值，不检查协程上下文。已保存的操作须显式调用 `Run()`。
 */
#define bbt_co_await

namespace bbt::coroutine::detail {

struct UnrestrictedAsyncOperation {};

/**
 * @brief 延迟执行一个 async 操作。
 *
 * 操作体是 move-only 的类型擦除对象，须由 `Run()` 或 `bbt_co_fire` 消费。
 * 绑定的类型带有 Co-only 限制时，只能在当前受管协程中消费。
 */
template <class T, bool CrossDomainSafe = true>
class [[nodiscard]] AsyncOperation : std::conditional_t<CrossDomainSafe, UnrestrictedAsyncOperation, CoRuntimeOnly> {
    static_assert(!std::is_rvalue_reference_v<T>, "async supports values and lvalue references, not rvalue references");

    struct Body {
        virtual ~Body() = default;
        virtual T Run() = 0;
    };

    template <class F> struct BodyImpl final : Body {
        explicit BodyImpl(F body)
            : m_body(std::move(body))
        {
        }

        T Run() override { return m_body(); }

        F m_body;
    };

public:
    template <class F, std::enable_if_t<std::is_same_v<std::invoke_result_t<F&>, T>, int> = 0>
    explicit AsyncOperation(F&& body)
        : m_body(std::make_unique<BodyImpl<std::decay_t<F>>>(std::forward<F>(body)))
    {
        static_assert(
            !CrossDomainSafe || IsCrossDomainSafe_v<std::decay_t<F>, T>,
            "cross-domain AsyncOperation cannot wrap a CoRuntimeOnly callable or result");
    }

    AsyncOperation(const AsyncOperation&) = delete;
    AsyncOperation& operator=(const AsyncOperation&) = delete;
    AsyncOperation(AsyncOperation&&) noexcept = default;
    AsyncOperation& operator=(AsyncOperation&&) noexcept = default;

    /**
     * @brief 在当前受管协程中消费操作并直接返回结果：`bbt_co_await std::move(task).Run()`。
     *
     * 受管协程外抛 `std::logic_error` 并保留操作；已经消费的操作也会抛 `std::logic_error`。
     * 一旦进入操作体，即使操作体抛出异常，操作也已消费。
     */
    bbt_co_async T Run() &&;

private:
    std::unique_ptr<Body> m_body;
};

template <
    class F,
    class... Args,
    class Result = std::invoke_result_t<std::decay_t<F>, std::decay_t<Args>...>,
    class = std::enable_if_t<
        !std::is_rvalue_reference_v<Result> && std::is_constructible_v<std::decay_t<F>, F&&>
        && (std::is_constructible_v<std::decay_t<Args>, Args&&> && ...)
        && std::is_move_constructible_v<std::decay_t<F>> && (std::is_move_constructible_v<std::decay_t<Args>> && ...)>>
AsyncOperation<Result, IsCrossDomainSafe_v<std::decay_t<F>, std::decay_t<Args>..., Result>>
BindAsyncOperation(F&& callable, Args&&... args);

/**
 * @brief 提交 async 操作到 detached 协程，不等待最终结果。
 */
class FireHelper {
public:
    template <class T, bool CrossDomainSafe> void operator->*(AsyncOperation<T, CrossDomainSafe>&& operation) const
    {
        static_assert(
            CrossDomainSafe, "bbt_co_fire cannot submit a Co-only operation; use Run() in the current coroutine");
        auto shared_operation = std::make_shared<AsyncOperation<T, CrossDomainSafe>>(std::move(operation));
        if (!g_scheduler || !g_scheduler->IsInitialized()) {
            throw std::runtime_error("bbt_co_fire requires an initialized scheduler");
        }
        bool submitted = false;
        g_scheduler->RegistCoroutineTask(
            [shared_operation]() { (void)bbt_co_await std::move(*shared_operation).Run(); }, submitted);
        if (!submitted) {
            throw std::runtime_error("bbt_co_fire submission failed");
        }
    }
};

} // namespace bbt::coroutine::detail

#include <bbt/coroutine/syntax/__TAsync.hpp>

/**
 * @brief 绑定可调用对象和实参，推导 async 结果，不立即执行：`bbt_co_bind(callable, args...)`。
 *
 * 绑定时按值保存可移动的对象（左值拷贝、右值移动），消费时以右值调用。`std::ref` / `std::cref`、
 * 指针、视图和 lambda 引用捕获仍只借用；引用结果不能指向操作自身持有的数据。
 */
#define bbt_co_bind ::bbt::coroutine::detail::BindAsyncOperation

/**
 * 启动 detached async 操作，不等待完成结果。
 */
#define bbt_co_fire ::bbt::coroutine::detail::FireHelper{}->*
