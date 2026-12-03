/**
 * @file faio/detail/io/awaiter/connect.hpp
 * @brief 建立连接。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"
#include <utility>
#if defined(_WIN32)
#include "faio/detail/io/platform/windows/error.hpp"
#endif
#include <cstring>

namespace faio::io::detail {
/**  @brief Connect 请求；参数保存在地址稳定的 operation_state 中，挂起前不执行内核操作。 */
class ConnectAwaiter
    : public IoRegistrantAwaiter<ConnectAwaiter, TypedRequest<OperationKind::CONNECT>> {
  using BaseType = IoRegistrantAwaiter<
      ConnectAwaiter,
      TypedRequest<OperationKind::CONNECT>>; /**< 共用请求注册等待器的提交、取消和完成握手。 */

 public:
  /** @brief 构造建立连接的等待器。 */
  ConnectAwaiter(NativeDescriptor fd, const sockaddr* address, socklen_t length)
      : BaseType{[&] {
          TypedRequest<OperationKind::CONNECT> r;
          r.fd_ = fd;
          r.address_length_ = length;
          if (static_cast<std::size_t>(length) <= sizeof(r.address_) && address)
            std::memcpy(&r.address_, address, length);
          return r;
        }()} {
    if (!address || static_cast<std::size_t>(length) > sizeof(request_.address_))
      this->set_construction_error(EINVAL);
  }

  /** @brief 构造建立连接的等待器。 */
  ConnectAwaiter(ResourcePtr resource, const sockaddr* address, socklen_t length)
      : ConnectAwaiter{resource ? resource->fd() : -1, address, length} {
    this->operation_.resource_ = std::move(resource);
  }

  /** @brief 取得异步操作结果。 */
  auto await_resume() const noexcept -> Expected<void> { return this->completion_result(); }
};
}  // namespace faio::io::detail

namespace faio::io {
/**  @brief 操作工厂与等待器在同一头文件中定义，按需包含即可，无需引入其他 I/O 操作。 */
template <class F>
inline auto connect(F fd, const sockaddr* address, socklen_t length) {
  return detail::ConnectAwaiter{std::move(fd), address, length};
}
}  // namespace faio::io
