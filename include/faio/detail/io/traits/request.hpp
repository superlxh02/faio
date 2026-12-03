/**
 * @file faio/detail/io/traits/request.hpp
 * @brief 统一请求与协程注册者。
 */
#pragma once
#include <concepts>
#include <type_traits>

namespace faio::io::detail {
/** @brief 注册 I/O 请求的协程等待器。 */
template <class IO, class Request, class Submission>
class IoRegistrantAwaiter;

/**  @brief 只识别真正的 io_registrant_awaiter 实例，防止自指别名误满足约束。 */
template <class T>
struct is_io_registrant_base_t : std::false_type {};

/** @brief 识别 I/O 请求等待器的类型特征。 */
template <class IO, class Request, class Submission>
struct is_io_registrant_base_t<IoRegistrantAwaiter<IO, Request, Submission>> : std::true_type {};

/**  @brief 具体操作等待器共用的精确 CRTP 约束，无运行时开销。 */
template <class T>
concept io_registrant_operation =
    requires { typename std::remove_cvref_t<T>::IoRegistrantBaseType; }
    && is_io_registrant_base_t<typename std::remove_cvref_t<T>::IoRegistrantBaseType>::value
    && std::derived_from<std::remove_cvref_t<T>,
                         typename std::remove_cvref_t<T>::IoRegistrantBaseType>;
}  // namespace faio::io::detail
