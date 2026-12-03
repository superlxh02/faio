/**
 * @file faio/detail/io/awaiter/send.hpp
 * @brief 发送数据与零拷贝发送。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"
#include <utility>
#if defined(_WIN32)
#include "faio/detail/io/platform/windows/error.hpp"
#endif

namespace faio::io::detail {
/**  @brief Send 请求；参数保存在地址稳定的 operation_state 中，挂起前不执行内核操作。 */
class SendAwaiter : public IoRegistrantAwaiter<SendAwaiter, TypedRequest<OperationKind::SEND>> {
  using BaseType = IoRegistrantAwaiter<
      SendAwaiter,
      TypedRequest<OperationKind::SEND>>; /**< 共用请求注册等待器的提交、取消和完成握手。 */

 public:
  /** @brief 构造套接字发送等待器。 */
  SendAwaiter(NativeDescriptor fd, const void* buffer, std::size_t length, int flags)
      : BaseType{[&] {
          TypedRequest<OperationKind::SEND> r;
          r.fd_ = fd;
          r.const_buffer_ = buffer;
          r.length_ = length;
          r.flags_ = flags;
          return r;
        }} {}

  /** @brief 构造套接字发送等待器。 */
  SendAwaiter(ResourcePtr resource, const void* buffer, std::size_t length, int flags)
      : SendAwaiter{resource ? resource->fd() : -1, buffer, length, flags} {
    this->operation_.resource_ = std::move(resource);
  }

  /** @brief 取得异步操作结果。 */
  auto await_resume() const noexcept -> Expected<std::size_t> { return this->completion_result(); }
};

/**  @brief SendZC 请求；参数保存在地址稳定的 operation_state 中，挂起前不执行内核操作。 */
class SendZcAwaiter
    : public IoRegistrantAwaiter<SendZcAwaiter, TypedRequest<OperationKind::SEND_ZC>> {
  using BaseType = IoRegistrantAwaiter<
      SendZcAwaiter,
      TypedRequest<OperationKind::SEND_ZC>>; /**< 共用请求注册等待器的提交、取消和完成握手。 */

 public:
  /** @brief 构造零拷贝发送等待器。 */
  SendZcAwaiter(
      NativeDescriptor fd, const void* buffer, std::size_t length, int flags, unsigned zc_flags)
      : BaseType{[&] {
          TypedRequest<OperationKind::SEND_ZC> r;
          r.fd_ = fd;
          r.const_buffer_ = buffer;
          r.length_ = length;
          r.flags_ = flags;
          r.argument_ = static_cast<int>(zc_flags);
          return r;
        }} {}

  /** @brief 构造零拷贝发送等待器。 */
  SendZcAwaiter(ResourcePtr resource,
                const void* buffer,
                std::size_t length,
                int flags,
                unsigned zc_flags = 0)
      : SendZcAwaiter{resource ? resource->fd() : -1, buffer, length, flags, zc_flags} {
    operation_.resource_ = std::move(resource);
  }

  /** @brief 取得异步操作结果。 */
  auto await_resume() const noexcept -> Expected<std::size_t> { return this->completion_result(); }
};
}  // namespace faio::io::detail

namespace faio::io {
/**  @brief 操作工厂与等待器在同一头文件中定义，按需包含即可，无需引入其他 I/O 操作。 */
template <class F>
inline auto send(F fd, const void* buffer, std::size_t length, int flags = 0) {
  return detail::SendAwaiter{std::move(fd), buffer, length, flags};
}

/** @brief 提交零拷贝发送请求。 */
template <class F>
inline auto send_zc(
    F fd, const void* buffer, std::size_t length, int flags, unsigned zc_flags = 0) {
  return detail::SendZcAwaiter{std::move(fd), buffer, length, flags, zc_flags};
}
}  // namespace faio::io
