/**
 * @file Attribute.hpp
 * @brief 编译器属性宏封装：按编译器能力探测（不依赖包含顺序），其他平台/MSVC 映射到标准 C++ 属性或空展开。
 */
#pragma once

#if defined(__GNUC__) || defined(__clang__)

/**
 * 函数注解
 *
 * 需要加载函数声明的末尾
 */

/**
 * @brief 调用点忽略返回值时产生 `-Wunused-result` 告警，不是编译错误
 */
#if __has_attribute(warn_unused_result)
#define BBTATTR_FUNC_WARN_UNUSERESULT __attribute__((warn_unused_result))
#else
#define BBTATTR_FUNC_WARN_UNUSERESULT
#endif

/**
 * @brief 冷函数提示，编译器据此把函数排到冷代码区；`-O0` 下基本无效
 */
#if __has_attribute(cold)
#define BBTATTR_FUNC_COLD __attribute__((cold))
#else
#define BBTATTR_FUNC_COLD
#endif

/**
 * @brief 热函数提示，让编译器更积极地内联与布局；标错不会有错，也没有收益
 */
#if __has_attribute(hot)
#define BBTATTR_FUNC_HOT __attribute__((hot))
#else
#define BBTATTR_FUNC_HOT
#endif

/**
 * @brief 标记弃用并附说明文字；调用点产生 `-Wdeprecated-declarations`，只有 `-Werror` 才编译失败
 */
#if __has_attribute(deprecated)
#define BBTATTR_FUNC_DEPRECATEDMSG(msg) __attribute__((deprecated(msg)))
#define BBTATTR_FUNC_DEPRECATED __attribute__((deprecated))
#else
#define BBTATTR_FUNC_DEPRECATEDMSG(msg) [[deprecated(msg)]]
#define BBTATTR_FUNC_DEPRECATED [[deprecated]]
#endif

/**
 * @brief 构造函数弃用告警；只是编译期警告，不是访问控制，隐式调用（拷贝、转换）照样编译
 */
#define BBTATTR_FUNC_CTOR_HIDDEN                                                                                       \
    BBTATTR_FUNC_DEPRECATEDMSG("this constructor is hidden and must not be called directly")

/**
 * 通用注解
 */

/**
 * @brief 标记有意不使用的变量/参数/函数，压掉 `-Wunused-*` 告警
 */
#if __has_attribute(unused)
#define BBTATTR_COMM_UNUSED __attribute__((unused))
#else
#define BBTATTR_COMM_UNUSED [[maybe_unused]]
#endif

#else

#define BBTATTR_FUNC_WARN_UNUSERESULT
#define BBTATTR_FUNC_COLD
#define BBTATTR_FUNC_HOT
#define BBTATTR_FUNC_DEPRECATEDMSG(msg) [[deprecated(msg)]]
#define BBTATTR_FUNC_DEPRECATED [[deprecated]]
#define BBTATTR_FUNC_CTOR_HIDDEN                                                                                       \
    BBTATTR_FUNC_DEPRECATEDMSG("this constructor is hidden and must not be called directly")
#define BBTATTR_COMM_UNUSED [[maybe_unused]]

#endif

/**
 * 待补充的 GCC 属性（内存访问范围、fd 参数、nonnull 之类）等有实际调用点再加：
 * 先出现需要约束的函数，再引入对应宏；否则只会多一批没人用的封装。
 */
