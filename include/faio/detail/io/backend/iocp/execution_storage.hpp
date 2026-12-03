/**
 * @file faio/detail/io/backend/iocp/execution_storage.hpp
 * @brief 按 Windows 原生操作选择稳定执行存储。
 */
#pragma once
#if defined(_WIN32)
#include "faio/detail/io/platform/windows/socket.hpp"
#include <array>
#include <cstddef>
#include <utility>
#include <vector>

namespace faio::io::windows::execution {
/** @brief 标量 socket 调用只持有一个缓冲区描述符。 */
struct scalar_socket_t {
  std::array<WSABUF, 1> scalar_{};
  DWORD bytes_{}, flags_{};
};

/** @brief 数据报接收独立拥有内核写入的对端地址。 */
struct datagram_receive_t : scalar_socket_t {
  sockaddr_storage address_{};
  int address_length_{sizeof(sockaddr_storage)};
};

/** @brief 只有消息操作拥有消息头与向量描述符。 */
struct message_t {
  std::array<WSABUF, 2> scalar_{};
  std::vector<WSABUF> vectors_;
  WSAMSG message_{};
  DWORD bytes_{}, flags_{};
};

/** @brief AcceptEx 临时 socket 在成功转交之前由执行存储唯一拥有。 */
class AcceptedSocket {
 public:
  AcceptedSocket() = default;
  AcceptedSocket(const AcceptedSocket&) = delete;
  AcceptedSocket& operator=(const AcceptedSocket&) = delete;

  ~AcceptedSocket() { reset(); }

  SOCKET get() const noexcept { return value_; }

  void reset(SOCKET value = INVALID_SOCKET) noexcept {
    const auto previous = std::exchange(value_, value);
    if (previous != INVALID_SOCKET)
      ::closesocket(previous);
  }

  SOCKET release() noexcept { return std::exchange(value_, INVALID_SOCKET); }

 private:
  SOCKET value_{INVALID_SOCKET};
};

/** @brief AcceptEx 输出地址与临时 socket 不进入其它执行节点。 */
struct accept_t {
  std::array<std::byte, 2 * (sizeof(sockaddr_storage) + 16)> accept_addresses_{};
  AcceptedSocket accepted_;
  DWORD bytes_{};
};

/** @brief ReadFile、WriteFile 与 ConnectEx 只需保存字节输出。 */
struct transfer_t {
  DWORD bytes_{};
};

/** @brief readiness 观察没有内核参数存储。 */
struct ready_t {};
}  // namespace faio::io::windows::execution
#endif
