/**
 * @file udp_echo_server.cpp
 * @brief 持续接收 UDP 数据报，并原样回显给发送方。
 */
#include <faio/faio.hpp>

#include <array>
#include <exception>
#include <span>
#include <string>

namespace {
/** @brief 直接绑定字符串地址，每次接收和回显一个完整数据报。 */
faio::task<int> serve(std::string address) {
  auto socket = faio::net::udp_socket::bind(address);
  if (!socket) {
    faio::log::logger().error("绑定 {} 失败：{}", address, socket.error().message());
    co_return 1;
  }
  faio::log::logger().info("UDP 回显服务监听 {}", address);
  std::array<char, 65507> buffer{};
  for (;;) {
    auto received = co_await socket->recv_from(buffer);
    if (!received) {
      faio::log::logger().error("接收数据报失败：{}", received.error().message());
      co_return 1;
    }
    const auto& [size, peer] = *received;
    const auto sent = co_await socket->send_to(std::span<const char>{buffer}.first(size), peer);
    if (!sent) {
      faio::log::logger().error("回显给 {} 失败：{}", peer.to_string(), sent.error().message());
      co_return 1;
    }
    if (*sent != size) {
      faio::log::logger().error("数据报回显不完整：{} / {} 字节", *sent, size);
      co_return 1;
    }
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
    return faio::block_on(serve(argc == 2 ? argv[1] : "127.0.0.1:8081"));
  } catch (const std::exception& error) {
    faio::log::logger().error("UDP 回显服务器失败：{}", error.what());
    return 1;
  }
}
