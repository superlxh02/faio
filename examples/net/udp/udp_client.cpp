/**
 * @file udp_client.cpp
 * @brief 连接 UDP 回显服务器，依次发送和校验十个数据报。
 */
#include <faio/faio.hpp>

#include <array>
#include <chrono>
#include <exception>
#include <format>
#include <span>
#include <string>
#include <string_view>

namespace {
/** @brief 每次发送一个数据报，并确认收到的内容与发送消息一致。 */
faio::task<int> request_echo(std::string address) {
  auto socket = faio::net::udp_socket::bind("127.0.0.1:0");
  if (!socket) {
    faio::log::logger().error("绑定客户端失败：{}", socket.error().message());
    co_return 1;
  }
  const auto connected = co_await socket->connect(address);
  if (!connected) {
    faio::log::logger().error("连接 {} 失败：{}", address, connected.error().message());
    co_return 1;
  }
  std::array<char, 256> buffer{};
  for (int sequence = 1; sequence <= 10; ++sequence) {
    const auto message = std::format("hello udp:{}", sequence);
    const auto sent = co_await socket->send(std::span<const char>{message.data(), message.size()});
    if (!sent) {
      faio::log::logger().error("发送第 {} 条消息失败：{}", sequence, sent.error().message());
      co_return 1;
    }
    if (*sent != message.size()) {
      faio::log::logger().error(
          "第 {} 条数据报发送不完整：{} / {} 字节", sequence, *sent, message.size());
      co_return 1;
    }
    faio::log::logger().info("发送：{}", message);

    const auto received = co_await socket->recv(buffer).set_timeout(std::chrono::seconds{5});
    if (!received) {
      faio::log::logger().error("接收第 {} 条回显失败：{}", sequence, received.error().message());
      co_return 1;
    }
    const std::string_view response{buffer.data(), *received};
    if (response != message) {
      faio::log::logger().error("第 {} 条回显不匹配：{}", sequence, response);
      co_return 1;
    }
    faio::log::logger().info("收到：{}", response);
  }
  const auto closed = co_await socket->close();
  if (!closed) {
    faio::log::logger().error("关闭客户端失败：{}", closed.error().message());
    co_return 1;
  }
  faio::log::logger().info("UDP 客户端完成 10 次回显");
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
    return faio::block_on(request_echo(argc == 2 ? argv[1] : "127.0.0.1:8081"));
  } catch (const std::exception& error) {
    faio::log::logger().error("UDP 客户端失败：{}", error.what());
    return 1;
  }
}
