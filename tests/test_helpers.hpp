/**
 * @file test_helpers.hpp
 * @brief 单元测试的运行时配置、结果检查与临时目录。
 */
#pragma once

#include "test_support.hpp"
#include <faio/faio.hpp>
#include <stdexcept>
#include <string>

namespace faio_test {
/** @brief 创建使用当前构建后端、包含两个 worker 的测试配置。 */
inline auto config(faio::runtime::mode mode = faio::runtime::mode::MULTI_THREAD) {
  return faio::config_builder{}.set_mode(mode).set_num_workers(2).build();
}

/** @brief 领取成功结果，将错误传播为测试异常。 */
template <class T>
T take(faio::expected<T> result) {
  if (!result)
    throw std::runtime_error(std::string(result.error().message()));
  return std::move(*result);
}

/** @brief 检查无返回值操作是否成功。 */
inline void take(faio::expected<void> result) {
  if (!result)
    throw std::runtime_error(std::string(result.error().message()));
}

}  // namespace faio_test
