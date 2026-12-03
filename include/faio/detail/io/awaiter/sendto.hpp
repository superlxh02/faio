/**
 * @file faio/detail/io/awaiter/sendto.hpp
 * @brief 向对端发送数据报。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"
#include <utility>
#if defined(_WIN32)
#include "faio/detail/io/platform/windows/error.hpp"
#endif
#include <cstring>

namespace faio::io::detail {
/**  @brief SendTo 请求；参数保存在地址稳定的 operation_state 中，挂起前不执行内核操作。 */
class SendToAwaiter
    : public IoRegistrantAwaiter<SendToAwaiter, TypedRequest<OperationKind::SENDTO>> {
  using BaseType = IoRegistrantAwaiter<
      SendToAwaiter,
      TypedRequest<OperationKind::SENDTO>>; /**< 共用请求注册等待器的提交、取消和完成握手。 */

 public:
  /** @brief 构造数据报发送等待器。 */
  SendToAwaiter(NativeDescriptor fd,
                const void* buffer,
                std::size_t length,
                int flags,
                const sockaddr* address,
                socklen_t address_length)
      : BaseType{[&] {
          TypedRequest<OperationKind::SENDTO> r;
          r.fd_ = fd;
          r.const_buffer_ = buffer;
          r.length_ = length;
          r.flags_ = flags;
          r.address_length_ = address_length;
          if (static_cast<std::size_t>(address_length) <= sizeof(r.address_) && address)
            std::memcpy(&r.address_, address, address_length);
          return r;
        }()} {
    if (!address || static_cast<std::size_t>(address_length) > sizeof(request_.address_))
      this->set_construction_error(EINVAL);
  }

  /** @brief 构造数据报发送等待器。 */
  SendToAwaiter(ResourcePtr resource,
                const void* buffer,
                std::size_t length,
                int flags,
                const sockaddr* address,
                socklen_t address_length)
      : SendToAwaiter{
            resource ? resource->fd() : -1, buffer, length, flags, address, address_length} {
    this->operation_.resource_ = std::move(resource);
  }

  /** @brief 取得异步操作结果。 */
  auto await_resume() const noexcept -> Expected<std::size_t> { return this->completion_result(); }
};
}  // namespace faio::io::detail

namespace faio::io {
/**  @brief 操作工厂与等待器在同一头文件中定义，按需包含即可，无需引入其他 I/O 操作。 */
template <class F>
inline auto sendto(F fd,
                   const void* buffer,
                   std::size_t length,
                   int flags,
                   const sockaddr* address,
                   socklen_t address_length) {
  return detail::SendToAwaiter{std::move(fd), buffer, length, flags, address, address_length};
}
}  // namespace faio::io
