/**
 * @file faio/detail/experimental/reflection.hpp
 * @brief 运行时选项反射。
 */
#ifndef FAIO_DETAIL_EXPERIMENTAL_REFLECTION_HPP
#define FAIO_DETAIL_EXPERIMENTAL_REFLECTION_HPP

#include "faio/detail/experimental/runtime_options.hpp"
#if !FAIO_EXPERIMENTAL_HAS_REFLECTION
#error "faio experimental: reflection capability requires faio::experimental_reflection"
#endif
#include <meta>

namespace faio::experimental {
namespace detail {
/** @brief 校验反射注解中的运行时选项。 */
consteval runtime_options_t checked_annotation(runtime_options_t options) {
  if (const auto error = validate_options(options); error != OptionsError::NONE)
    throw options_error_message(error);
  return options;
}
}  // namespace detail

/** @brief 读取实体的运行时选项注解，未注解时采用默认值。 */
template <std::meta::info Entity>
consteval runtime_options_t runtime_options_of() {
  const auto annotations = std::meta::annotations_of_with_type(Entity, ^^runtime_options_t);
  if (annotations.size() > 1)
    throw "faio experimental: duplicate runtime_options_t";
  return detail::checked_annotation(
      annotations.empty() ? runtime_options_t{}
                          : std::meta::extract<runtime_options_t>(annotations.front()));
}
}  // namespace faio::experimental
#endif
