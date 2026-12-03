/**
 * @file faio/detail/io/protocol/request.hpp
 * @brief 具体操作共用的提交描述与类别。
 */
#pragma once
#include "faio/detail/io/core/fwd.hpp"
#include "faio/detail/io/core/types.hpp"
#include "faio/detail/io/protocol/backend.hpp"
#include <climits>

namespace faio::io::detail {
inline constexpr std::size_t native_iov_limit =
#ifdef IOV_MAX
    IOV_MAX;
#else
    1024;
#endif
enum class OperationKind : std::uint8_t {
  RECV,
  SEND,
  RECVFROM,
  SENDTO,
  RECVMSG,
  SENDMSG,
  SEND_ZC,
  SENDMSG_ZC,
  CONNECT,
  ACCEPT,
  ACCEPT_NOWAIT,
  READ,
  WRITE,
  READV,
  WRITEV,
  OPEN,
  OPEN2,
  FSYNC,
  CLOSE,
  SHUTDOWN,
  SOCKET,
  READY,
  CANCEL,
  GETSOCKOPT,
  SETSOCKOPT,
  SOCKET_INQ,
  SOCKET_OUTQ,
  STATX,
  MKDIRAT,
  UNLINKAT,
  RENAMEAT,
  LINKAT,
  SYMLINKAT,
  FTRUNCATE,
  UNSUPPORTED
};

/**  @brief 后端无关请求；构造仅保存参数，没有注册或系统调用副作用。 */
struct request_base_t {
 public:
  OperationKind kind_{OperationKind::UNSUPPORTED}; /**< 种类标签，用于区分请求、事件或句柄。 */
  NativeDescriptor fd_{-1}; /**< 请求使用的完整宽度原生句柄，不能将 Win64 SOCKET 截断为 int。 */
#if defined(_WIN32)
  NativeHandleKind native_kind_{NativeHandleKind::WINDOWS_SOCKET};
#endif
};

}  // namespace faio::io::detail
