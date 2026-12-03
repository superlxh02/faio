/**
 * @file faio/detail/io/core/request_rules.hpp
 * @brief 请求方向与快速完成规则。
 */
#pragma once
#include "faio/detail/io/protocol/typed_request.hpp"
#include <algorithm>

namespace faio::io::detail {
/** @brief 按操作种类计算占用读方向、写方向或仅观察的执行权。 */
inline constexpr std::uint32_t direction_of(OperationKind kind) noexcept {
  switch (kind) {
    case OperationKind::RECV:
    case OperationKind::RECVFROM:
    case OperationKind::RECVMSG:
    case OperationKind::ACCEPT:
    case OperationKind::ACCEPT_NOWAIT:
    case OperationKind::READ:
    case OperationKind::READV:
      return 1;
    case OperationKind::SEND:
    case OperationKind::SENDTO:
    case OperationKind::SENDMSG:
    case OperationKind::SEND_ZC:
    case OperationKind::SENDMSG_ZC:
    case OperationKind::CONNECT:
    case OperationKind::WRITE:
    case OperationKind::WRITEV:
      return 2;
    default:
      return 0;
  }
}

/** @brief 具体流参数的零长度判定，不读取不相关操作成员。 */
template <OperationKind Kind>
inline bool empty_stream_request(const TypedRequest<Kind>& request, bool enabled = false) noexcept {
  if (!enabled)
    return false;
  if constexpr (Kind == OperationKind::RECV || Kind == OperationKind::SEND
                || Kind == OperationKind::SEND_ZC || Kind == OperationKind::READ
                || Kind == OperationKind::WRITE)
    return request.length_ == 0;
  else if constexpr (Kind == OperationKind::READV || Kind == OperationKind::WRITEV
                     || Kind == OperationKind::SENDMSG || Kind == OperationKind::SENDMSG_ZC)
    return std::all_of(request.vectors_.begin(), request.vectors_.end(), [](const iovec& vector) {
      return vector.iov_len == 0;
    });
  else if constexpr (Kind == OperationKind::RECVMSG) {
    if (!request.output_message_)
      return false;
    if constexpr (std::signed_integral<decltype(request.output_message_->msg_iovlen)>)
      if (request.output_message_->msg_iovlen < 0)
        return false;
    if (static_cast<std::size_t>(request.output_message_->msg_iovlen) > native_iov_limit)
      return false;
    for (std::size_t i = 0; i < static_cast<std::size_t>(request.output_message_->msg_iovlen); ++i)
      if (!request.output_message_->msg_iov || request.output_message_->msg_iov[i].iov_len)
        return false;
    return true;
  } else
    return false;
}

}  // namespace faio::io::detail
