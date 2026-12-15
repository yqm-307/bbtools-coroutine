#include <bbt/coroutine/syntax/Async.hpp>

#define BOOST_TEST_DYN_LINK
#define BOOST_TEST_MAIN
#include <boost/test/included/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

#include <bbt/coroutine/coroutine.hpp>

namespace {

template <class T> bbt_co_async T Identity(T value)
{
    return value;
}

bbt_co_async std::pair<int, int> MakePair(int value);

bbt_co_async std::pair<int, int> MakePair(int value)
{
    return {value, value + 1};
}

template <class T> bbt_co_async std::pair<T, T> TemplatePair(T value)
{
    return {value, value};
}

struct Reader {
    template <class T> bbt_co_async T Read(T value) const { return value; }
};

template <class T> bbt_co_async T& Borrow(T& value)
{
    return value;
}

bbt_co_async void Mark(int& calls)
{
    ++calls;
}

bbt_co_async int CountCall(int value, int& calls)
{
    ++calls;
    return value;
}

bbt_co_async int Suspend(int value, int& stages)
{
    ++stages;
    bbtco_yield;
    ++stages;
    bbt_co_await bbtco_sleep(1);
    ++stages;
    return bbt_co_await Identity(value);
}

bbt_co_async std::string SuspendString(std::string value, int& stages)
{
    ++stages;
    bbtco_yield;
    ++stages;
    bbt_co_await bbtco_sleep(1);
    ++stages;
    return value;
}

bbt_co_async int Sequence(int value, int& steps)
{
    const auto first = bbt_co_await CountCall(value, steps);
    const auto second = bbt_co_await CountCall(first + steps, steps);
    return second + 1;
}

bbt_co_async int Early(bool fail, int& awaited)
{
    if (fail) {
        return -1;
    }
    ++awaited;
    return bbt_co_await Identity(7);
}

bbt_co_async std::string AppendAfterSleep(std::string value, int& stages)
{
    std::string local = std::move(value);
    const std::string suffix = bbt_co_await SuspendString(" suffix", stages);
    local += suffix;
    return local;
}

bbt_co_async std::unique_ptr<int> MakeUnique(int value, int& created)
{
    auto owned = bbt_co_await Identity(std::make_unique<int>(value));
    ++created;
    return owned;
}

bbt_co_async int Conditional(bool choose_high, int high, int low)
{
    return choose_high ? high : low;
}

bbt_co_async int CommaExpression(int value, int& steps)
{
    return (++steps, value + 1);
}

bbt_co_async int Fail()
{
    throw std::runtime_error("async failure");
}

struct TakeOwnership {
    int& calls;

    int operator()(std::unique_ptr<int>&& value) &&
    {
        ++calls;
        auto owned = std::move(value);
        return owned ? *owned : -1;
    }
};

struct ReturnRvalueRef {
    int&& operator()() &&;
};

template <class T, class = void> struct CanBorrow : std::false_type {};

template <class T> struct CanBorrow<T, std::void_t<decltype(Borrow(std::declval<T>()))>> : std::true_type {};

template <class T, class = void> struct CanRun : std::false_type {};

template <class T> struct CanRun<T, std::void_t<decltype(bbt_co_await std::declval<T>().Run())>> : std::true_type {};

template <class T, class = void> struct CanFire : std::false_type {};

template <class T> struct CanFire<T, std::void_t<decltype(bbt_co_fire std::declval<T>())>> : std::true_type {};

template <class, class F, class... Args> struct CanBind : std::false_type {};

template <class F, class... Args>
struct CanBind<std::void_t<decltype(bbt_co_bind(std::declval<F>(), std::declval<Args>()...))>, F, Args...>
    : std::true_type {};

using IntTask = decltype(bbt_co_bind(std::declval<TakeOwnership>(), std::declval<std::unique_ptr<int>>()));
using MoveTask = decltype(bbt_co_bind(&Identity<std::unique_ptr<int>>, std::declval<std::unique_ptr<int>>()));
using RefTask = decltype(bbt_co_bind(&Borrow<int>, std::declval<std::reference_wrapper<int>>()));
using ConstRefTask = decltype(bbt_co_bind(&Borrow<const int>, std::declval<std::reference_wrapper<const int>>()));
using VoidTask = decltype(bbt_co_bind(&Mark, std::declval<std::reference_wrapper<int>>()));

/**
 * 顺序调用保留原生类型和表达式类别；await 不再解包或消费结果。
 */
static_assert(std::is_same_v<decltype(Identity(1)), int>);
static_assert(std::is_same_v<decltype(bbt_co_await std::declval<int>()), int&&>);
static_assert(std::is_same_v<decltype(bbt_co_await std::declval<int&>()), int&>);
static_assert(std::is_same_v<decltype(bbt_co_await Identity(std::make_unique<int>(1))), std::unique_ptr<int>>);
static_assert(std::is_same_v<decltype(bbt_co_await Borrow(std::declval<int&>())), int&>);
static_assert(std::is_same_v<decltype(bbt_co_await Borrow(std::declval<const int&>())), const int&>);
static_assert(std::is_same_v<decltype(bbt_co_await Mark(std::declval<int&>())), void>);
static_assert(!CanBorrow<int&&>::value);

/**
 * 仅惰性操作要求显式消费；值、引用、void 均由 Run 直接返回。
 */
static_assert(!std::is_convertible_v<IntTask, int>);
static_assert(std::is_same_v<decltype(bbt_co_await std::declval<IntTask&>()), IntTask&>);
static_assert(!CanRun<IntTask&>::value);
static_assert(CanRun<IntTask&&>::value);
static_assert(!CanFire<int>::value);
static_assert(!CanFire<IntTask&>::value);
static_assert(CanFire<IntTask&&>::value);
static_assert(std::is_same_v<decltype(bbt_co_await std::declval<IntTask&&>().Run()), int>);
static_assert(std::is_same_v<decltype(bbt_co_await std::declval<MoveTask&&>().Run()), std::unique_ptr<int>>);
static_assert(std::is_same_v<decltype(bbt_co_await std::declval<RefTask&&>().Run()), int&>);
static_assert(std::is_same_v<decltype(bbt_co_await std::declval<ConstRefTask&&>().Run()), const int&>);
static_assert(std::is_same_v<decltype(bbt_co_await std::declval<VoidTask&&>().Run()), void>);
static_assert(!CanBind<void, decltype(&Borrow<int>), int&&>::value);
static_assert(!CanBind<void, decltype(&Borrow<int>), double&>::value);
static_assert(!CanBind<void, ReturnRvalueRef>::value);
static_assert(!std::is_copy_constructible_v<MoveTask>);
static_assert(std::is_move_constructible_v<MoveTask>);
static_assert(!CanBind<void, TakeOwnership, std::unique_ptr<int>&>::value, "move-only lvalue argument cannot be saved");
static_assert(CanBind<void, TakeOwnership, std::unique_ptr<int>>::value, "move-only rvalue argument remains bindable");

void StartScheduler()
{
    if (!g_scheduler->IsInitialized()) {
        g_bbt_coroutine_config->m_cfg_static_thread_num = 2;
        g_scheduler->Start();
    }
}

/**
 * worker 只记录具名事实，由测试线程断言，避免在 worker 内依赖 Boost.Test 的线程模型。
 */
struct SyntaxFacts {
    int sequence = 0;
    int sequence_steps = 0;
    int conditional = 0;
    int comma = 0;
    int comma_steps = 0;
    int early_failed = 0;
    int early_awaited = -1;
    int early_normal = 0;
    int normal_awaited = -1;
    std::string string_result;
    int string_stages = 0;
    int unique_value = 0;
    int unique_created = 0;
    bool propagated = false;
    int pair_first = 0;
    int pair_second = 0;
    int generic_first = 0;
    int generic_second = 0;
    int pointer_value = 0;
    int nested = 0;
    int member = 0;
    int lambda_value = 0;
    int borrowed_value = 0;
    bool borrow_aliased = false;
    bool const_borrow_aliased = false;
    int bound_borrowed_value = 0;
    bool bound_borrow_aliased = false;
    bool bound_const_borrow_aliased = false;
    int calls = 0;
    int bound_void_calls = 0;
    int args = 0;
    int counted = 0;
    bool ownership_transferred = false;
    int moved_value = 0;
    bool snapshot_deferred = false;
    int snapshot_value = 0;
    int snapshot_calls = 0;
    bool repeated_consumption_rejected = false;
    bool suspend_deferred = false;
    int suspend_stages = 0;
    int resumed = 0;
    bool bound_propagated = false;
    bool throwing_operation_consumed = false;
    int retry_value = 0;
    int retry_calls = 0;
    unsigned coroutine_id = 0;
    bool coroutine_id_stable = false;
};

} // namespace

BOOST_AUTO_TEST_CASE(await_does_not_guard_native_arguments_or_body)
{
    BOOST_REQUIRE_EQUAL(bbt::coroutine::GetLocalCoroutineId(), 0u);
    int args = 0;
    int calls = 0;
    const int result = bbt_co_await CountCall(++args, calls);
    BOOST_CHECK_EQUAL(result, 1);
    BOOST_CHECK_EQUAL(args, 1);
    BOOST_CHECK_EQUAL(calls, 1);

    int steps = 0;
    BOOST_CHECK_EQUAL(Sequence(1, steps), 3);
    BOOST_CHECK_EQUAL(steps, 2);
}

BOOST_AUTO_TEST_CASE(values_templates_and_suspend_in_real_coroutine)
{
    StartScheduler();

    /**
     * 即使运行时已启动，原生线程也不能执行惰性操作；拒绝后同一操作仍须可用。
     */
    BOOST_REQUIRE_EQUAL(bbt::coroutine::GetLocalCoroutineId(), 0u);
    auto retry_calls = std::make_shared<int>(0);
    int bind_args = 0;
    auto retry_op = bbt_co_await bbt_co_bind(
        [retry_calls](int value) {
            ++*retry_calls;
            return value;
        },
        ++bind_args);
    BOOST_CHECK_EQUAL(bind_args, 1);
    BOOST_CHECK_EQUAL(*retry_calls, 0);
    BOOST_CHECK_THROW((void)(bbt_co_await std::move(retry_op).Run()), std::logic_error);
    BOOST_CHECK_EQUAL(*retry_calls, 0);
    auto retry = std::make_shared<decltype(retry_op)>(std::move(retry_op));
    auto done = std::make_shared<std::promise<SyntaxFacts>>();
    auto future = done->get_future();

    g_scheduler->RegistCoroutineTask(128 * 1024, [done, retry, retry_calls]() {
        try {
            SyntaxFacts facts;
            const auto id = bbt::coroutine::GetLocalCoroutineId();
            int sequence_steps = 0;
            facts.sequence = Sequence(3, sequence_steps);
            facts.sequence_steps = sequence_steps;
            facts.conditional = bbt_co_await Conditional(false, 30, -30);
            facts.comma = bbt_co_await CommaExpression(20, facts.comma_steps);
            int early_awaited = 0;
            facts.early_failed = bbt_co_await Early(true, early_awaited);
            facts.early_awaited = early_awaited;
            int normal_awaited = 0;
            facts.early_normal = bbt_co_await Early(false, normal_awaited);
            facts.normal_awaited = normal_awaited;
            facts.string_result = AppendAfterSleep("request", facts.string_stages);
            auto unique_owner = MakeUnique(13, facts.unique_created);
            facts.unique_value = unique_owner ? *unique_owner : -1;
            try {
                (void)Fail();
            } catch (const std::runtime_error& error) {
                facts.propagated = std::string(error.what()) == "async failure";
            }

            auto pair = bbt_co_await MakePair(3);
            facts.pair_first = pair.first;
            facts.pair_second = pair.second;
            auto generic = bbt_co_await TemplatePair<int>(4);
            facts.generic_first = generic.first;
            facts.generic_second = generic.second;
            auto ptr = bbt_co_await Identity(std::make_unique<int>(5));
            facts.pointer_value = ptr ? *ptr : -1;
            const auto nested_source = bbt_co_await Identity(6);
            facts.nested = bbt_co_await Identity(nested_source);
            facts.member = bbt_co_await Reader{}.Read<int>(7);
            auto lambda = bbt_co_bind([owned = std::make_unique<int>(8)] { return *owned; });
            facts.lambda_value = bbt_co_await std::move(lambda).Run();
            int value = 9;
            int& ref = bbt_co_await Borrow(value);
            ref = 10;
            const int& const_ref = bbt_co_await Borrow(std::as_const(value));
            facts.borrowed_value = value;
            facts.borrow_aliased = &ref == &value;
            facts.const_borrow_aliased = &const_ref == &value;
            auto bound_borrow = bbt_co_bind(&Borrow<int>, std::ref(value));
            int& bound_ref = bbt_co_await std::move(bound_borrow).Run();
            bound_ref = 11;
            auto bound_const_borrow = bbt_co_bind(&Borrow<const int>, std::cref(value));
            const int& bound_const_ref = bbt_co_await std::move(bound_const_borrow).Run();
            facts.bound_borrowed_value = value;
            facts.bound_borrow_aliased = &bound_ref == &value;
            facts.bound_const_borrow_aliased = &bound_const_ref == &value;

            int calls = 0;
            bbt_co_await Mark(calls);
            int bound_void_calls = 0;
            auto bound_mark = bbt_co_bind(&Mark, std::ref(bound_void_calls));
            bbt_co_await std::move(bound_mark).Run();
            facts.bound_void_calls = bound_void_calls;
            int args = 0;
            facts.counted = bbt_co_await CountCall(++args, calls);
            facts.args = args;
            int snapshot_source = 21;
            int snapshot_calls = 0;
            auto snapshot = bbt_co_bind(&CountCall, snapshot_source, std::ref(snapshot_calls));
            snapshot_source = 22;
            facts.snapshot_deferred = snapshot_calls == 0;
            facts.snapshot_value = bbt_co_await std::move(snapshot).Run();
            facts.snapshot_calls = snapshot_calls;
            auto owned_arg = std::make_unique<int>(12);
            auto one_shot = bbt_co_bind(TakeOwnership{calls}, std::move(owned_arg));
            facts.ownership_transferred = !owned_arg;
            facts.moved_value = bbt_co_await std::move(one_shot).Run();
            try {
                (void)(bbt_co_await std::move(one_shot).Run());
            } catch (const std::logic_error& error) {
                facts.repeated_consumption_rejected = std::string(error.what()) == "async operation already consumed";
            }
            facts.calls = calls;
            int suspend_stages = 0;
            auto suspended = bbt_co_bind(&Suspend, 11, std::ref(suspend_stages));
            facts.suspend_deferred = suspend_stages == 0;
            facts.resumed = bbt_co_await std::move(suspended).Run();
            facts.suspend_stages = suspend_stages;
            auto bound_fail = bbt_co_bind(&Fail);
            try {
                (void)(bbt_co_await std::move(bound_fail).Run());
            } catch (const std::runtime_error& error) {
                facts.bound_propagated = std::string(error.what()) == "async failure";
            }
            try {
                (void)(bbt_co_await std::move(bound_fail).Run());
            } catch (const std::logic_error& error) {
                facts.throwing_operation_consumed = std::string(error.what()) == "async operation already consumed";
            } catch (const std::runtime_error&) {
                facts.throwing_operation_consumed = false;
            }
            facts.retry_value = bbt_co_await std::move(*retry).Run();
            facts.retry_calls = *retry_calls;
            facts.coroutine_id = id;
            facts.coroutine_id_stable = bbt::coroutine::GetLocalCoroutineId() == id;
            done->set_value(std::move(facts));
        } catch (...) {
            done->set_exception(std::current_exception());
        }
    });

    BOOST_REQUIRE(future.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    const SyntaxFacts facts = future.get();

    BOOST_CHECK_EQUAL(facts.sequence, 5);
    BOOST_CHECK_EQUAL(facts.sequence_steps, 2);
    BOOST_CHECK_EQUAL(facts.conditional, -30);
    BOOST_CHECK_EQUAL(facts.comma, 21);
    BOOST_CHECK_EQUAL(facts.comma_steps, 1);
    BOOST_CHECK_EQUAL(facts.early_failed, -1);
    BOOST_CHECK_EQUAL(facts.early_awaited, 0);
    BOOST_CHECK_EQUAL(facts.early_normal, 7);
    BOOST_CHECK_EQUAL(facts.normal_awaited, 1);
    BOOST_CHECK_EQUAL(facts.string_result, "request suffix");
    BOOST_CHECK_EQUAL(facts.string_stages, 3);
    BOOST_CHECK_EQUAL(facts.unique_value, 13);
    BOOST_CHECK_EQUAL(facts.unique_created, 1);
    BOOST_CHECK(facts.propagated);
    BOOST_CHECK_EQUAL(facts.pair_first, 3);
    BOOST_CHECK_EQUAL(facts.pair_second, 4);
    BOOST_CHECK_EQUAL(facts.generic_first, 4);
    BOOST_CHECK_EQUAL(facts.generic_second, 4);
    BOOST_CHECK_EQUAL(facts.pointer_value, 5);
    BOOST_CHECK_EQUAL(facts.nested, 6);
    BOOST_CHECK_EQUAL(facts.member, 7);
    BOOST_CHECK_EQUAL(facts.lambda_value, 8);
    BOOST_CHECK_EQUAL(facts.borrowed_value, 10);
    BOOST_CHECK(facts.borrow_aliased);
    BOOST_CHECK(facts.const_borrow_aliased);
    BOOST_CHECK_EQUAL(facts.bound_borrowed_value, 11);
    BOOST_CHECK(facts.bound_borrow_aliased);
    BOOST_CHECK(facts.bound_const_borrow_aliased);
    BOOST_CHECK_EQUAL(facts.calls, 3);
    BOOST_CHECK_EQUAL(facts.bound_void_calls, 1);
    BOOST_CHECK_EQUAL(facts.args, 1);
    BOOST_CHECK_EQUAL(facts.counted, 1);
    BOOST_CHECK(facts.ownership_transferred);
    BOOST_CHECK_EQUAL(facts.moved_value, 12);
    BOOST_CHECK(facts.snapshot_deferred);
    BOOST_CHECK_EQUAL(facts.snapshot_value, 21);
    BOOST_CHECK_EQUAL(facts.snapshot_calls, 1);
    BOOST_CHECK(facts.repeated_consumption_rejected);
    BOOST_CHECK(facts.suspend_deferred);
    BOOST_CHECK_EQUAL(facts.suspend_stages, 3);
    BOOST_CHECK_EQUAL(facts.resumed, 11);
    BOOST_CHECK(facts.bound_propagated);
    BOOST_CHECK(facts.throwing_operation_consumed);
    BOOST_CHECK_EQUAL(facts.retry_value, 1);
    BOOST_CHECK_EQUAL(facts.retry_calls, 1);
    BOOST_CHECK_NE(facts.coroutine_id, 0u);
    BOOST_CHECK(facts.coroutine_id_stable);
}

BOOST_AUTO_TEST_CASE(fire_runs_after_submission_without_await)
{
    StartScheduler();
    auto finished = std::make_shared<std::promise<bool>>();
    auto future = finished->get_future();
    auto calls = std::make_shared<std::atomic_int>(0);

    bbtco [finished, calls]() {
        const auto parent_id = bbt::coroutine::GetLocalCoroutineId();
        auto task = bbt_co_bind([finished, calls, parent_id] {
            const auto child_id = bbt::coroutine::GetLocalCoroutineId();
            const int count = calls->fetch_add(1, std::memory_order_acq_rel) + 1;
            if (count == 1) {
                finished->set_value(child_id != 0u && child_id != parent_id);
            }
        });
        bbt_co_fire std::move(task);
    };

    BOOST_REQUIRE(future.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    BOOST_CHECK(future.get());
    BOOST_CHECK_EQUAL(calls->load(), 1);
}
