/**
 * @file faio/detail/io/awaiter/sendmsg.hpp
 * @brief 发送消息与附属数据。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"
#include <utility>
#if defined(_WIN32)
#include "faio/detail/io/platform/windows/error.hpp"
#endif

namespace faio::io::detail {
/** @brief 消息描述在构造时验证，错误直接进入结果 ticket。 */
inline int validate_message(const msghdr* message) noexcept {
  if (!message)
    return EFAULT;
  if (static_cast<std::uint64_t>(message->msg_iovlen) > native_iov_limit)
    return EINVAL;
  if (message->msg_iovlen && !message->msg_iov)
    return EFAULT;
  return 0;
}

/**  @brief SendMsg 请求；参数保存在地址稳定的 operation_state 中，挂起前不执行内核操作。 */
class SendMsgAwaiter
    : public IoRegistrantAwaiter<SendMsgAwaiter, TypedRequest<OperationKind::SENDMSG>> {
  using BaseType = IoRegistrantAwaiter<
      SendMsgAwaiter,
      TypedRequest<OperationKind::SENDMSG>>; /**< 共用请求注册等待器的提交、取消和完成握手。 */

 public:
  /** @brief 构造消息发送等待器。 */
  SendMsgAwaiter(NativeDescriptor fd, const msghdr* message, unsigned flags)
      : BaseType{[&] {
          TypedRequest<OperationKind::SENDMSG> r;
          r.fd_ = fd;
          r.flags_ = static_cast<int>(flags);
          if (validate_message(message))
            return r;
          r.message_ = *message;
          if (message->msg_iovlen)
            r.vectors_.assign(message->msg_iov, message->msg_iov + message->msg_iovlen);
          return r;
        }()} {
    if (const auto error = validate_message(message); error)
      this->set_construction_error(error);
  }

  /** @brief 构造消息发送等待器。 */
  SendMsgAwaiter(ResourcePtr resource, const msghdr* message, unsigned flags)
      : SendMsgAwaiter{resource ? resource->fd() : -1, message, flags} {
    this->operation_.resource_ = std::move(resource);
  }

  /** @brief 取得异步操作结果。 */
  auto await_resume() const noexcept -> Expected<std::size_t> { return this->completion_result(); }
};

/**
 *  @brief SendMsgZC 请求；参数保存在地址稳定的 operation_state 中，
 * 挂起前不执行内核操作。
 */
class SendMsgZcAwaiter
    : public IoRegistrantAwaiter<SendMsgZcAwaiter, TypedRequest<OperationKind::SENDMSG_ZC>> {
  using BaseType = IoRegistrantAwaiter<
      SendMsgZcAwaiter,
      TypedRequest<OperationKind::SENDMSG_ZC>>; /**< 共用请求注册等待器的提交、取消和完成握手。 */

 public:
  /** @brief 构造消息零拷贝发送等待器。 */
  SendMsgZcAwaiter(NativeDescriptor fd, const msghdr* message, unsigned flags)
      : BaseType{[&] {
          TypedRequest<OperationKind::SENDMSG_ZC> r;
          r.fd_ = fd;
          r.flags_ = static_cast<int>(flags);
          if (validate_message(message))
            return r;
          r.message_ = *message;
          if (message->msg_iovlen)
            r.vectors_.assign(message->msg_iov, message->msg_iov + message->msg_iovlen);
          return r;
        }()} {
    if (const auto error = validate_message(message); error)
      this->set_construction_error(error);
  }

  /** @brief 构造消息零拷贝发送等待器。 */
  SendMsgZcAwaiter(ResourcePtr resource, const msghdr* message, unsigned flags)
      : SendMsgZcAwaiter{resource ? resource->fd() : -1, message, flags} {
    operation_.resource_ = std::move(resource);
  }

  /** @brief 取得异步操作结果。 */
  auto await_resume() const noexcept -> Expected<std::size_t> { return this->completion_result(); }
};
}  // namespace faio::io::detail

namespace faio::io {
/**  @brief 操作工厂与等待器在同一头文件中定义，按需包含即可，无需引入其他 I/O 操作。 */
template <class F>
inline auto sendmsg(F fd, const msghdr* message, unsigned flags = 0) {
  return detail::SendMsgAwaiter{std::move(fd), message, flags};
}

/** @brief 提交向量零拷贝发送请求。 */
template <class F>
inline auto sendmsg_zc(F fd, const msghdr* message, unsigned flags = 0) {
  return detail::SendMsgZcAwaiter{std::move(fd), message, flags};
}
}  // namespace faio::io
