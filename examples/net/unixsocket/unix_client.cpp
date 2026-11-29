/**
 * @file unix_client.cpp
 * @brief 连接 Unix 回显服务器，依次发送和校验十条消息。
 */
#include <faio/faio.hpp>

#include <exception>
#include <format>
#include <span>
#include <string>

namespace {
/** @brief 每次读满当前消息的长度，避免把流的一次短读当作完整回显。 */
faio::task<int> request_echo(std::string address) {
  auto stream = co_await faio::net::unix::unix_stream::connect(address);
  if (!stream) {
    faio::log::logger().error("连接 {} 失败：{}", address, stream.error().message());
    co_return 1;
  }
  for (int sequence = 1; sequence <= 10; ++sequence) {
    const auto message = std::format("hello unix:{}", sequence);
    const auto written =
        co_await stream->write_all(std::span<const char>{message.data(), message.size()});
    if (!written) {
      faio::log::logger().error("发送第 {} 条消息失败：{}", sequence, written.error().message());
      co_return 1;
    }
    faio::log::logger().info("发送：{}", message);

    std::string response(message.size(), '\0');
    const auto read =
        co_await stream->read_exact(std::span<char>{response.data(), response.size()});
    if (!read) {
      faio::log::logger().error("接收第 {} 条回显失败：{}", sequence, read.error().message());
      co_return 1;
    }
    if (response != message) {
      faio::log::logger().error("第 {} 条回显不匹配：{}", sequence, response);
      co_return 1;
    }
    faio::log::logger().info("收到：{}", response);
  }
  const auto closed = co_await stream->close();
  if (!closed) {
    faio::log::logger().error("关闭连接失败：{}", closed.error().message());
    co_return 1;
  }
  faio::log::logger().info("Unix 客户端完成 10 次回显");
  co_return 0;
}
}  // namespace

/** @brief 可选参数指定服务器地址，完成十次收发后退出。 */
int main(int argc, char** argv) {
  if (argc > 2) {
    faio::log::logger().error("用法：{} [服务器地址]", argv[0]);
    return 2;
  }
  try {
    return faio::block_on(request_echo(argc == 2 ? argv[1] : "/tmp/faio-unix-echo.sock"));
  } catch (const std::exception& error) {
    faio::log::logger().error("Unix 客户端失败：{}", error.what());
    return 1;
  }
}
