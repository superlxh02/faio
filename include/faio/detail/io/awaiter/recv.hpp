/**
 * @file faio/detail/io/awaiter/recv.hpp
 * @brief 接收数据。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"
#include <utility>
#if defined(_WIN32)
#include "faio/detail/io/platform/windows/error.hpp"
#endif

namespace faio::io::detail {
/**  @brief Recv 请求；参数保存在地址稳定的 operation_state 中，挂起前不执行内核操作。 */
class RecvAwaiter : public IoRegistrantAwaiter<RecvAwaiter, TypedRequest<OperationKind::RECV>> {
  using BaseType = IoRegistrantAwaiter<
      RecvAwaiter,
      TypedRequest<OperationKind::RECV>>; /**< 共用请求注册等待器的提交、取消和完成握手。 */

 public:
  /** @brief 构造套接字接收等待器。 */
  RecvAwaiter(NativeDescriptor fd, void* buffer, std::size_t length, int flags)
      : BaseType{[&] {
          TypedRequest<OperationKind::RECV> r;
          r.fd_ = fd;
          r.buffer_ = buffer;
          r.length_ = length;
          r.flags_ = flags;
          return r;
        }} {}

  /** @brief 构造套接字接收等待器。 */
  RecvAwaiter(ResourcePtr resource, void* buffer, std::size_t length, int flags)
      : RecvAwaiter{resource ? resource->fd() : -1, buffer, length, flags} {
    this->operation_.resource_ = std::move(resource);
  }

  /** @brief 取得异步操作结果。 */
  auto await_resume() const noexcept -> Expected<std::size_t> { return this->completion_result(); }
};
}  // namespace faio::io::detail

namespace faio::io {
/**  @brief 操作工厂与等待器在同一头文件中定义，按需包含即可，无需引入其他 I/O 操作。 */
template <class F>
inline auto recv(F fd, void* buffer, std::size_t length, int flags = 0) {
  return detail::RecvAwaiter{std::move(fd), buffer, length, flags};
}
}  // namespace faio::io
