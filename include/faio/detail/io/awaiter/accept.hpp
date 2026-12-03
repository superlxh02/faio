/**
 * @file faio/detail/io/awaiter/accept.hpp
 * @brief 接受连接。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"
#include <utility>
#if defined(_WIN32)
#include "faio/detail/io/platform/windows/error.hpp"
#endif

namespace faio::io::detail {
/**  @brief Accept 请求；参数保存在地址稳定的 operation_state 中，挂起前不执行内核操作。 */
class AcceptAwaiter
    : public IoRegistrantAwaiter<AcceptAwaiter, TypedRequest<OperationKind::ACCEPT>> {
  using BaseType = IoRegistrantAwaiter<
      AcceptAwaiter,
      TypedRequest<OperationKind::ACCEPT>>; /**< 共用请求注册等待器的提交、取消和完成握手。 */

 public:
  /** @brief 构造接受连接的等待器。 */
  AcceptAwaiter(NativeDescriptor fd, sockaddr* address, socklen_t* length, int flags)
      : BaseType{[&] {
          TypedRequest<OperationKind::ACCEPT> r;
          r.fd_ = fd;
          r.output_address_ = address;
          r.output_address_length_ = length;
          r.flags_ = flags;
          return r;
        }()} {}

  /** @brief 构造接受连接的等待器。 */
  AcceptAwaiter(ResourcePtr resource, sockaddr* address, socklen_t* length, int flags)
      : AcceptAwaiter{resource ? resource->fd() : -1, address, length, flags} {
    this->operation_.resource_ = std::move(resource);
  }

  /** @brief 取得异步操作结果。 */
  auto await_resume() const noexcept -> Expected<NativeDescriptor> {
    this->release_result_cleanup();
    return this->completion_result();
  }

  /**  @brief 将请求设为立即接受连接；没有待接连接时，CQE 返回 EAGAIN，不等待下一条连接。 */
  auto no_wait() & noexcept -> AcceptAwaiter& {
    this->request_.no_wait_ = true;
    return *this;
  }

  /** @brief 将请求设为立即接受连接，不等待后续连接到达。 */
  auto no_wait() && noexcept -> AcceptAwaiter {
    this->request_.no_wait_ = true;
    return std::move(*this);
  }
};
}  // namespace faio::io::detail

namespace faio::io {
/**  @brief 操作工厂与等待器在同一头文件中定义，按需包含即可，无需引入其他 I/O 操作。 */
template <class F>
inline auto accept(F fd, sockaddr* address, socklen_t* length, int flags = 0) {
  return detail::AcceptAwaiter{std::move(fd), address, length, flags};
}
}  // namespace faio::io
