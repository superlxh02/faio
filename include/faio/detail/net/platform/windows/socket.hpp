/**
 * @file faio/detail/net/platform/windows/socket.hpp
 * @brief 套接字资源封装。
 */
#pragma once
#include "faio/detail/io/platform/native_types.hpp"
#include "faio/detail/common/error.hpp"
#include "faio/detail/io/platform/windows/socket.hpp"
#include "faio/detail/io/platform/windows/error.hpp"
#include <iphlpapi.h>
#include <algorithm>
#include <climits>
#include <optional>

namespace faio::net::detail {
/**  @brief socket 的完整原生描述符类型，Windows 禁止缩窄为 POSIX int。 */
using NativeSocketType = io::detail::NativeDescriptor;

/**  @brief 获取最近 socket syscall 错误；Windows 明确使用 Winsock 错误域。 */
inline auto socket_error() noexcept -> Error {
  return ::faio::Error{::WSAGetLastError(), 0, ErrorDomain::WINSOCK};
}

/**  @brief 不依赖平台的 would-block 判断，同时识别显式用户 syscall 的 errno 错误。 */
inline auto socket_would_block(const Error& error) noexcept -> bool {
  if (error.domain() == ErrorDomain::WINSOCK)
    return error.value() == WSAEWOULDBLOCK;
  return error.value() == EAGAIN || error.value() == EWOULDBLOCK;
}

/**  @brief socket 控制选项只转换字节指针，不改变两平台的原生值和长度语义。 */
inline auto socket_setsockopt(NativeSocketType descriptor,
                              int level,
                              int option,
                              const void* value,
                              socklen_t length) noexcept -> int {
  return ::setsockopt(
      io::windows::as_socket(descriptor), level, option, static_cast<const char*>(value), length);
}

/** @brief 调用原生 getsockopt 并保留平台参数约定。 */
inline auto socket_getsockopt(NativeSocketType descriptor,
                              int level,
                              int option,
                              void* value,
                              socklen_t* length) noexcept -> int {
  return ::getsockopt(
      io::windows::as_socket(descriptor), level, option, static_cast<char*>(value), length);
}

/**
 *  @brief 查询 socket 地址族；Windows 未绑定 socket 不能用 getsockname 推断。
 * @details SO_PROTOCOL_INFOW 在未绑定阶段也可读取，保留 import、TTL 的配置约定。
 */
inline auto socket_address_family(NativeSocketType descriptor) noexcept -> Expected<int> {
  WSAPROTOCOL_INFOW protocol{};
  int length = sizeof(protocol);
  if (::getsockopt(io::windows::as_socket(descriptor),
                   SOL_SOCKET,
                   SO_PROTOCOL_INFOW,
                   reinterpret_cast<char*>(&protocol),
                   &length)
      == SOCKET_ERROR)
    return std::unexpected{socket_error()};
  return protocol.iAddressFamily;
}

/**  @brief 显式同步 stream syscall；Windows 对较长范围只提交可表示的前缀，允许短 IO。 */
inline auto socket_recv(NativeSocketType descriptor,
                        void* buffer,
                        std::size_t length,
                        int flags) noexcept {
  return ::recv(io::windows::as_socket(descriptor),
                static_cast<char*>(buffer),
                static_cast<int>(std::min(length, std::size_t{INT_MAX})),
                flags & ~MSG_DONTWAIT);
}

/** @brief 发送字节并应用平台的信号和标志处理。 */
inline auto socket_send(NativeSocketType descriptor,
                        const void* buffer,
                        std::size_t length,
                        int flags) noexcept {
  const char empty{};
  if (!buffer && !length)
    buffer = &empty;
  return ::send(io::windows::as_socket(descriptor),
                static_cast<const char*>(buffer),
                static_cast<int>(std::min(length, std::size_t{INT_MAX})),
                flags & ~MSG_DONTWAIT);
}

/**  @brief 数据报不能拆分；超过 Windows int 长度直接报告消息过长。 */
inline auto socket_sendto(NativeSocketType descriptor,
                          const void* buffer,
                          std::size_t length,
                          int flags,
                          const sockaddr* address,
                          socklen_t address_length) noexcept {
  if (length > INT_MAX)
    return io::windows::socket_failure(WSAEMSGSIZE);
  const char empty{};
  if (!buffer && !length)
    buffer = &empty;
  return ::sendto(io::windows::as_socket(descriptor),
                  static_cast<const char*>(buffer),
                  static_cast<int>(length),
                  flags & ~MSG_DONTWAIT,
                  address,
                  address_length);
}

/** @brief 调用平台消息接收接口。 */
inline auto socket_recvmsg(NativeSocketType descriptor, msghdr* message, int flags) noexcept {
  return io::windows::recv_message(descriptor, message, flags);
}

/** @brief 调用平台消息发送接口。 */
inline auto socket_sendmsg(NativeSocketType descriptor, const msghdr* message, int flags) noexcept {
  return io::windows::send_message(descriptor, message, flags);
}

/** @brief 向多个缓冲区分散读取字节。 */
inline auto socket_readv(NativeSocketType descriptor,
                         const iovec* vectors,
                         std::size_t count) noexcept {
  if (!count)
    return std::intptr_t{0};
  if (vectors && count <= IOV_MAX && std::all_of(vectors, vectors + count, [](const iovec& vector) {
        return vector.iov_len == 0;
      }))
    return std::intptr_t{0};
  msghdr message{};
  message.msg_iov = const_cast<iovec*>(vectors);
  message.msg_iovlen = count;
  return io::windows::recv_message(descriptor, &message, 0);
}

/**  @brief close 始终只执行一次；Windows 与 POSIX 使用各自正确的关闭函数。 */
inline void close_native_socket(NativeSocketType descriptor) noexcept {
  (void)::closesocket(io::windows::as_socket(descriptor));
}

#ifdef SO_REUSEPORT
inline constexpr std::optional<int> reuseport_option = SO_REUSEPORT;
#else
inline constexpr std::optional<int> reuseport_option = std::nullopt;
#endif
#ifdef IP_PKTINFO
inline constexpr std::optional<int> packet_info_v4_option = IP_PKTINFO;
#elif defined(IP_RECVDSTADDR)
inline constexpr std::optional<int> packet_info_v4_option = IP_RECVDSTADDR;
#else
inline constexpr std::optional<int> packet_info_v4_option = std::nullopt;
#endif
#ifdef IPV6_RECVPKTINFO
inline constexpr std::optional<int> packet_info_v6_option = IPV6_RECVPKTINFO;
#elif defined(_WIN32) && defined(IPV6_PKTINFO)
inline constexpr std::optional<int> packet_info_v6_option = IPV6_PKTINFO;
#else
inline constexpr std::optional<int> packet_info_v6_option = std::nullopt;
#endif
#ifdef SO_PASSCRED
inline constexpr std::optional<int> passcred_option = SO_PASSCRED;
#else
inline constexpr std::optional<int> passcred_option = std::nullopt;
#endif
#ifdef SO_MARK
inline constexpr std::optional<int> mark_option = SO_MARK;
#else
inline constexpr std::optional<int> mark_option = std::nullopt;
#endif

inline constexpr auto native_linger_limit = USHRT_MAX;
using MulticastV4OptionValue = DWORD;
inline constexpr int no_signal_flags = 0;

/** @brief 把原生 socket 错误码转换为 faio 错误。 */
inline Error socket_error_from_code(int value) noexcept {
  return io::windows::make_io_error(value);
}

/** @brief 判断原生 socket 错误是否表示系统调用被中断。 */
inline bool socket_interrupted(const Error& error) noexcept {
  return error.value() == EINTR || error.value() == WSAEINTR;
}

/** @brief 初始化平台的名称解析运行环境。 */
inline Expected<void> initialize_resolver() noexcept {
  return io::windows::initialize_winsock();
}

/** @brief 将名称解析错误转换为对应错误域。 */
inline Error resolver_error(int failure) noexcept {
  return ::faio::Error{failure, 0, ErrorDomain::RESOLVER};
}

/** @brief 为导入或新建 socket 设置平台必要的非阻塞及继承属性。 */
inline Expected<void> prepare_native_socket(NativeSocketType descriptor) noexcept {
  return io::windows::prepare_socket(descriptor);
}

/** @brief 内部创建仍按 Winsock 要求设置非阻塞及继承属性。 */
inline Expected<void> prepare_created_native_socket(NativeSocketType descriptor) noexcept {
  return prepare_native_socket(descriptor);
}

/** @brief 创建平台 socket 并在失败时归还已经取得的句柄。 */
inline Expected<NativeSocketType> create_native_socket(int domain,
                                                       int type,
                                                       int protocol) noexcept {
  if (auto initialized = io::windows::initialize_winsock(); !initialized)
    return std::unexpected{initialized.error()};
  const auto descriptor =
      static_cast<NativeSocketType>(::WSASocketW(domain,
                                                 type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC),
                                                 protocol,
                                                 nullptr,
                                                 0,
                                                 WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT));
  if (descriptor < 0)
    return std::unexpected{socket_error()};
  return descriptor;
}

/** @brief 尝试接受一个原生连接，结果保留暂不可用与永久错误的区别。 */
inline NativeSocketType accept_native_socket(NativeSocketType descriptor,
                                             sockaddr* address,
                                             socklen_t* length) noexcept {
  return static_cast<NativeSocketType>(
      ::accept(io::windows::as_socket(descriptor), address, length));
}

/** @brief 按平台约定处理原生 socket 地址的长度字段。 */
template <class Address>
inline void set_native_address_length(Address&) noexcept {}

}  // namespace faio::net::detail
