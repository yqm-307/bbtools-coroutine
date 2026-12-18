/**
 * @file CoRuntimeOnly.hpp
 * @brief Co-only 类型标记、执行域注解和跨域提交的类型检查。
 */
#pragma once

#include <array>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

#if defined(__clang__)
#define BBT_CO_DOMAIN_CLASS_ATTR [[clang::annotate("bbt.domain.co_only")]]
#define bbt_co_domain_only [[clang::annotate("bbt.domain.co_only")]]
#define bbt_co_native_only [[clang::annotate("bbt.domain.native_only")]]
#else
#define BBT_CO_DOMAIN_CLASS_ATTR
#define bbt_co_domain_only
#define bbt_co_native_only
#endif

namespace bbt::coroutine {

/**
 * @brief 无副作用查询当前是否在受管协程中；不创建 Processer、不启动运行时。
 */
bool IsInCoroutineContext();

/**
 * @brief 仅限受管协程；在受管协程外调用时抛 `std::logic_error`。
 */
void RequireCoroutineContext();

/**
 * @brief 标记整个派生类型仅限受管协程，包括构造、析构和非挂起查询。
 *
 * 标记不注入运行时检查，不能替代动态入口已有的 `RequireCoroutineContext()`。
 */
class BBT_CO_DOMAIN_CLASS_ATTR CoRuntimeOnly {
public:
    /**
     * @brief 同自由函数 `IsInCoroutineContext()`。
     */
    static bool IsInCoroutineContext() { return bbt::coroutine::IsInCoroutineContext(); }

    /**
     * @brief 同自由函数 `RequireCoroutineContext()`。
     */
    static void RequireCoroutineContext() { bbt::coroutine::RequireCoroutineContext(); }
};

/**
 * @brief 判断类型是否为 CoRuntimeOnly 或其派生类型，忽略 cv 和引用。
 */
template <class T>
struct IsCoRuntimeOnly
    : std::bool_constant<std::is_base_of_v<CoRuntimeOnly, std::remove_cv_t<std::remove_reference_t<T>>>> {};

template <class T> inline constexpr bool IsCoRuntimeOnly_v = IsCoRuntimeOnly<T>::value;

template <class T> struct HasCoDomainRestriction;

namespace detail {

template <class T> using CoDomainValueType = typename T::value_type;
template <class T> using CoDomainKeyType = typename T::key_type;
template <class T> using CoDomainMappedType = typename T::mapped_type;

template <class T, class... Visited> inline constexpr bool IsCoDomainVisited_v = (std::is_same_v<T, Visited> || ...);

template <class T, class... Visited> struct CoDomainRestriction;

template <class T, class... Visited> struct CoDomainRestrictionCore;

template <class T, template <class> class Element, class Enable, class... Visited>
struct CoDomainElementRestriction : std::false_type {};

template <class T, template <class> class Element, class... Visited>
struct CoDomainElementRestriction<T, Element, std::void_t<Element<T>>, Visited...>
    : CoDomainRestriction<Element<T>, Visited..., T> {};

/**
 * 不完整类型（例如不透明指针的目标）不能用 is_base_of 检查；此层只拒绝可见的限制。
 */
template <class T, class Enable, class... Visited> struct CoDomainTypeRestriction : std::false_type {};

template <class T, class... Visited>
struct CoDomainTypeRestriction<T, std::void_t<decltype(sizeof(T))>, Visited...>
    : std::disjunction<
          IsCoRuntimeOnly<T>,
          CoDomainElementRestriction<T, CoDomainValueType, void, Visited...>,
          CoDomainElementRestriction<T, CoDomainKeyType, void, Visited...>,
          CoDomainElementRestriction<T, CoDomainMappedType, void, Visited...>> {};

template <class T, class... Visited> struct CoDomainRestrictionCore : CoDomainTypeRestriction<T, void, Visited...> {};

template <class T, class... Visited>
struct CoDomainRestrictionCore<T*, Visited...> : CoDomainRestriction<T, Visited..., T*> {};

template <class T, class... Visited>
struct CoDomainRestrictionCore<T[], Visited...> : CoDomainRestriction<T, Visited..., T[]> {};

template <class T, std::size_t N, class... Visited>
struct CoDomainRestrictionCore<T[N], Visited...> : CoDomainRestriction<T, Visited..., T[N]> {};

template <class T, class... Visited>
struct CoDomainRestrictionCore<std::reference_wrapper<T>, Visited...>
    : CoDomainRestriction<T, Visited..., std::reference_wrapper<T>> {};

template <class T, class D, class... Visited>
struct CoDomainRestrictionCore<std::unique_ptr<T, D>, Visited...>
    : CoDomainRestriction<T, Visited..., std::unique_ptr<T, D>> {};

template <class T, class... Visited>
struct CoDomainRestrictionCore<std::shared_ptr<T>, Visited...>
    : CoDomainRestriction<T, Visited..., std::shared_ptr<T>> {};

template <class T, class... Visited>
struct CoDomainRestrictionCore<std::weak_ptr<T>, Visited...> : CoDomainRestriction<T, Visited..., std::weak_ptr<T>> {};

template <class T, class... Visited>
struct CoDomainRestrictionCore<std::optional<T>, Visited...> : CoDomainRestriction<T, Visited..., std::optional<T>> {};

template <class T, std::size_t N, class... Visited>
struct CoDomainRestrictionCore<std::array<T, N>, Visited...> : CoDomainRestriction<T, Visited..., std::array<T, N>> {};

template <class A, class B, class... Visited>
struct CoDomainRestrictionCore<std::pair<A, B>, Visited...> : std::disjunction<
                                                                  CoDomainRestriction<A, Visited..., std::pair<A, B>>,
                                                                  CoDomainRestriction<B, Visited..., std::pair<A, B>>> {
};

template <class... Ts, class... Visited>
struct CoDomainRestrictionCore<std::tuple<Ts...>, Visited...>
    : std::disjunction<CoDomainRestriction<Ts, Visited..., std::tuple<Ts...>>...> {};

template <class... Ts, class... Visited>
struct CoDomainRestrictionCore<std::variant<Ts...>, Visited...>
    : std::disjunction<CoDomainRestriction<Ts, Visited..., std::variant<Ts...>>...> {};

template <bool Visited, class T, class... VisitedTypes>
struct CoDomainRestrictionSelect : CoDomainRestrictionCore<T, VisitedTypes...> {};

template <class T, class... VisitedTypes>
struct CoDomainRestrictionSelect<true, T, VisitedTypes...> : std::false_type {};

template <class T, class... Visited>
struct CoDomainRestriction : CoDomainRestrictionSelect<
                                 IsCoDomainVisited_v<std::remove_cv_t<std::remove_reference_t<T>>, Visited...>,
                                 std::remove_cv_t<std::remove_reference_t<T>>,
                                 Visited...> {};

} // namespace detail

/**
 * @brief 检查可见的 Co-only 类型或包装；不检查闭包字段及类型擦除后的目标。
 */
template <class T> struct HasCoDomainRestriction : detail::CoDomainRestriction<T> {};

template <class T> inline constexpr bool HasCoDomainRestriction_v = HasCoDomainRestriction<T>::value;

template <class... Ts> inline constexpr bool IsCrossDomainSafe_v = (!HasCoDomainRestriction_v<Ts> && ...);

} // namespace bbt::coroutine
