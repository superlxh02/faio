/**
 * @file faio/detail/io/awaiter/recvmsg.hpp
 * @brief 接收消息与附属数据。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"
#include <utility>
#if defined(_WIN32)
#include "faio/detail/io/platform/windows/error.hpp"
#endif

namespace faio::io::detail {
/**  @brief RecvMsg 请求；参数保存在地址稳定的 operation_state 中，挂起前不执行内核操作。 */
class RecvMsgAwaiter
    : public IoRegistrantAwaiter<RecvMsgAwaiter, TypedRequest<OperationKind::RECVMSG>> {
  using BaseType = IoRegistrantAwaiter<
      RecvMsgAwaiter,
      TypedRequest<OperationKind::RECVMSG>>; /**< 共用请求注册等待器的提交、取消和完成握手。 */

 public:
  /** @brief 构造消息接收等待器。 */
  RecvMsgAwaiter(NativeDescriptor fd, msghdr* message, unsigned flags)
      : BaseType{[&] {
          TypedRequest<OperationKind::RECVMSG> r;
          r.fd_ = fd;
          r.output_message_ = message;
          r.flags_ = static_cast<int>(flags);
          return r;
        }()} {
    if (!message)
      this->set_construction_error(EFAULT);
    else if (static_cast<std::uint64_t>(message->msg_iovlen) > native_iov_limit)
      this->set_construction_error(EINVAL);
    else if (message->msg_iovlen && !message->msg_iov)
      this->set_construction_error(EFAULT);
  }

  /** @brief 构造消息接收等待器。 */
  RecvMsgAwaiter(ResourcePtr resource, msghdr* message, unsigned flags)
      : RecvMsgAwaiter{resource ? resource->fd() : -1, message, flags} {
    this->operation_.resource_ = std::move(resource);
  }

  /** @brief 取得异步操作结果。 */
  auto await_resume() const noexcept -> Expected<std::size_t> { return this->completion_result(); }
};
}  // namespace faio::io::detail

namespace faio::io {
/**  @brief 操作工厂与等待器在同一头文件中定义，按需包含即可，无需引入其他 I/O 操作。 */
template <class F>
inline auto recvmsg(F fd, msghdr* message, unsigned flags = 0) {
  return detail::RecvMsgAwaiter{std::move(fd), message, flags};
}
}  // namespace faio::io
