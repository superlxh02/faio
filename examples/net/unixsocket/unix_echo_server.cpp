/**
 * @file unix_echo_server.cpp
 * @brief 持续接受连接并原样回显 Unix 字节流。
 */
#include <faio/faio.hpp>

#include <array>
#include <exception>
#include <span>
#include <string>
#include <utility>

namespace {
/** @brief 持续处理一条连接，直到对端关闭或读写失败。 */
faio::task<void> echo_connection(faio::net::unix::unix_stream stream) {
  std::array<char, 4096> buffer{};
  for (;;) {
    const auto count = co_await stream.read(buffer);
    if (!count) {
      faio::log::logger().error("读取失败：{}", count.error().message());
      co_return;
    }
    if (*count == 0)
      co_return;
    const auto written = co_await stream.write_all(std::span<const char>{buffer}.first(*count));
    if (!written) {
      faio::log::logger().error("回显失败：{}", written.error().message());
      co_return;
    }
  }
}

/** @brief 直接绑定字符串地址，并持续接纳客户端。 */
faio::task<int> serve(std::string address) {
  auto listener = faio::net::unix::unix_listener::bind(address);
  if (!listener) {
    faio::log::logger().error("绑定 {} 失败：{}", address, listener.error().message());
    co_return 1;
  }
  faio::log::logger().info("Unix 回显服务监听 {}", address);
  for (;;) {
    auto accepted = co_await listener->accept();
    if (!accepted) {
      faio::log::logger().error("接受连接失败：{}", accepted.error().message());
      co_return 1;
    }
    faio::log::logger().info("接受连接：{}", accepted->second.to_string());
    faio::spawn_detached(echo_connection(std::move(accepted->first)));
  }
}
}  // namespace

/** @brief 可选参数指定监听地址，按 Ctrl+C 结束服务器。 */
int main(int argc, char** argv) {
  if (argc > 2) {
    faio::log::logger().error("用法：{} [监听地址]", argv[0]);
    return 2;
  }
  try {
    return faio::block_on(serve(argc == 2 ? argv[1] : "/tmp/faio-unix-echo.sock"));
  } catch (const std::exception& error) {
    faio::log::logger().error("Unix 回显服务器失败：{}", error.what());
    return 1;
  }
}
