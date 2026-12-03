/**
 * @file faio/detail/io/platform/windows/request_operations.hpp
 * @brief 具体操作的系统调用实现。
 */
#pragma once
#include "faio/detail/io/core/request_rules.hpp"
#include "faio/detail/io/protocol/typed_request.hpp"
#include "faio/detail/io/core/resource_state.hpp"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <limits>
#include "faio/detail/io/platform/windows/file.hpp"
#include "faio/detail/io/platform/windows/socket.hpp"

namespace faio::io::detail::windows_operations {
/** @brief 初次借用 socket 时启用非阻塞属性。 */
inline bool prepare_borrowed_descriptor(NativeDescriptor descriptor) {
  u_long enabled = 1;
  if (::ioctlsocket(static_cast<SOCKET>(descriptor), FIONBIO, &enabled) == SOCKET_ERROR)
    throw std::system_error(windows::encode_winsock_error(::WSAGetLastError()),
                            std::generic_category());
  return false;
}

/** @brief 查询 socket 地址族，非 socket 返回未指定。 */
inline int query_socket_family(NativeDescriptor descriptor) noexcept {
  sockaddr_storage address{};
  int length = sizeof(address);
  if (::getsockname(static_cast<SOCKET>(descriptor), reinterpret_cast<sockaddr*>(&address), &length)
      == SOCKET_ERROR)
    return AF_UNSPEC;
  return address.ss_family;
}

/** @brief Windows 原生 ready 结果已经使用中立位。 */
inline std::uint32_t readiness_flags(std::int64_t result) noexcept {
  return static_cast<std::uint32_t>(result);
}

/** @brief 请求 socket 写半关闭。 */
inline void shutdown_write(NativeDescriptor descriptor) noexcept {
  (void)::shutdown(static_cast<SOCKET>(descriptor), SD_SEND);
}

/** @brief 执行原生句柄关闭。 */
inline int close_native(NativeDescriptor fd, NativeHandleKind kind) noexcept {
  if (kind == NativeHandleKind::WINDOWS_HANDLE || kind == NativeHandleKind::WINDOWS_PIPE)
    return ::CloseHandle(reinterpret_cast<HANDLE>(fd))
               ? 0
               : windows::encode_windows_error(::GetLastError());
  return ::closesocket(static_cast<SOCKET>(fd)) == 0
             ? 0
             : windows::encode_winsock_error(::WSAGetLastError());
}

/** @brief 具体 RECV 或 SEND 只实例化对应的缓冲区方向。 */
template <OperationKind Kind>
inline std::int64_t perform_socket_scalar(TypedRequest<Kind>& request) noexcept {
  static_assert(Kind == OperationKind::RECV || Kind == OperationKind::SEND);
  const int size = static_cast<int>(std::min<std::size_t>(request.length_, INT_MAX));
  int result;
  if constexpr (Kind == OperationKind::RECV)
    result = ::recv(static_cast<SOCKET>(request.fd_),
                    static_cast<char*>(request.buffer_),
                    size,
                    request.flags_);
  else
    result = ::send(static_cast<SOCKET>(request.fd_),
                    static_cast<const char*>(request.const_buffer_),
                    size,
                    request.flags_);
  return result == SOCKET_ERROR ? -windows::encode_winsock_error(::WSAGetLastError()) : result;
}

/** @brief 具体 Windows 操作只实例化自己的原生输入。 */
template <OperationKind Kind>
inline std::int64_t perform(TypedRequest<Kind>& r, bool&, const ResourceState* = nullptr) noexcept {
  const SOCKET socket = static_cast<SOCKET>(r.fd_);
  int result{};
  do {
    if constexpr (Kind == OperationKind::SHUTDOWN) {
      result = ::shutdown(socket, r.argument_);
    } else if constexpr (Kind == OperationKind::SOCKET) {
      {
        if (r.flags_)
          return -EOPNOTSUPP;
        const SOCKET created = ::WSASocketW(r.argument_,
                                            r.argument2_ & ~(SOCK_NONBLOCK | SOCK_CLOEXEC),
                                            r.argument3_,
                                            nullptr,
                                            0,
                                            WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
        if (created == INVALID_SOCKET)
          return -windows::encode_winsock_error(::WSAGetLastError());
        u_long mode = 1;
        if (::ioctlsocket(created, FIONBIO, &mode) == SOCKET_ERROR) {
          auto error = ::WSAGetLastError();
          ::closesocket(created);
          return -windows::encode_winsock_error(error);
        }
        return static_cast<std::int64_t>(created);
      }
    } else if constexpr (Kind == OperationKind::GETSOCKOPT) {
      {
        int length = static_cast<int>(r.length_);
        result =
            ::getsockopt(socket, r.argument_, r.argument2_, static_cast<char*>(r.buffer_), &length);
        if (!result)
          return length;
        break;
      }
    } else if constexpr (Kind == OperationKind::SETSOCKOPT) {
      result = ::setsockopt(socket,
                            r.argument_,
                            r.argument2_,
                            static_cast<const char*>(r.const_buffer_),
                            static_cast<int>(r.length_));
    } else if constexpr (Kind == OperationKind::SOCKET_INQ) {
      {
        u_long bytes{};
        result = ::ioctlsocket(socket, FIONREAD, &bytes);
        if (!result)
          return bytes;
        break;
      }
    } else if constexpr (Kind == OperationKind::SOCKET_OUTQ) {
      return -EOPNOTSUPP;
    } else if constexpr (Kind == OperationKind::ACCEPT || Kind == OperationKind::ACCEPT_NOWAIT) {
      {
        SOCKET accepted = ::accept(socket, r.output_address_, r.output_address_length_);
        if (accepted == INVALID_SOCKET) {
          auto e = ::WSAGetLastError();
          return e == WSAEWOULDBLOCK ? -EAGAIN : -windows::encode_winsock_error(e);
        }
        return static_cast<std::int64_t>(accepted);
      }
    } else if constexpr (Kind == OperationKind::OPEN) {
      return windows::open_file(r);
    } else if constexpr (Kind == OperationKind::READ || Kind == OperationKind::WRITE) {
      return windows::scalar_file(r);
    } else if constexpr (Kind == OperationKind::READV || Kind == OperationKind::WRITEV) {
      return windows::vectored_file(r);
    } else if constexpr (Kind == OperationKind::CLOSE) {
      return -close_native(r.fd_, r.native_kind_);
    } else if constexpr (Kind == OperationKind::FSYNC) {
      return ::FlushFileBuffers(reinterpret_cast<HANDLE>(r.fd_))
                 ? 0
                 : -windows::encode_windows_error(::GetLastError());
    } else
      return -EOPNOTSUPP;
  } while (false);
  return result == SOCKET_ERROR ? -windows::encode_winsock_error(::WSAGetLastError()) : result;
}

}  // namespace faio::io::detail::windows_operations
