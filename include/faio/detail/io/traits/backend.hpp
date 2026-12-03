/**
 * @file faio/detail/io/traits/backend.hpp
 * @brief 后端封装与提交协议。
 */
#pragma once
#include "faio/detail/io/protocol/backend.hpp"
#include <concepts>
#include <optional>
#include <span>

namespace faio::io::detail {
/**  @brief 具体后端的最小约定；构造时检查，允许平台别名先声明不完整类型。 */
template <class B>
concept backend_implementation = requires(B& object,
                                          backend_operation_t op,
                                          std::span<backend_event_t> events,
                                          std::optional<int> timeout,
                                          std::uint32_t kind,
                                          native_registration_t resource,
                                          std::uint64_t resource_key) {
  { B::native_proactor } -> std::convertible_to<bool>;
  { object.register_resource(resource, resource_key) } noexcept -> std::same_as<int>;
  { object.unregister_resource(resource) } noexcept -> std::same_as<void>;
  { object.request_cancel(op) } noexcept -> std::same_as<void>;
  { object.try_submit(op) } noexcept -> std::same_as<backend_submit_result_t>;
  { object.flush() } noexcept -> std::same_as<backend_flush_result_t>;
  { object.poll(events, timeout) } noexcept -> std::same_as<int>;
  { object.wake() } noexcept;
  { object.begin_shutdown() } noexcept;
  { object.quiescent() } noexcept -> std::same_as<bool>;
  { object.supports(kind) } noexcept -> std::same_as<bool>;
  { object.name() } noexcept -> std::convertible_to<const char*>;
  { object.statistics() } noexcept -> std::same_as<backend_statistics_t>;
};

}  // namespace faio::io::detail
