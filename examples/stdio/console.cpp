/**
 * @file stdio/console.cpp
 * @brief 格式化输出结果与可选值，并显式刷新标准输出。
 */
#include <faio/faio.hpp>

#include <exception>
#include <optional>

namespace {
/** @brief 输出完整记录；每一步检查标准流返回的 I/O 错误。 */
faio::task<int> demonstrate() {
  const faio::expected<int> answer{42};
  const std::optional<int> selected{7};
  const auto prefix = co_await faio::stdio::print("answer={} ", answer);
  if (!prefix)
    co_return 1;
  const auto line = co_await faio::stdio::println("selected={}", selected);
  if (!line)
    co_return 1;

  const auto diagnostic = co_await faio::stdio::eprintln("stderr answer={}", answer);
  if (!diagnostic)
    co_return 1;

  auto output = faio::stdio::out();
  const auto flushed = co_await output.flush();
  if (!flushed)
    co_return 1;
  faio::log::logger().info("stdio example completed");
  co_return 0;
}
}  // namespace

/** @brief 运行无需交互输入的标准流示例。 */
int main() {
  try {
    return faio::block_on(demonstrate());
  } catch (const std::exception& failure) {
    faio::log::logger().error("标准流示例失败：{}", failure.what());
    return 1;
  }
}
