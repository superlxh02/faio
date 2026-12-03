/**
 * @file faio/detail/io/awaiter/shutdown.hpp
 * @brief 连接半关闭。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"
#include <utility>
#if defined(_WIN32)
#include "faio/detail/io/platform/windows/error.hpp"
#endif

namespace faio::io::detail {
/**
 *  @brief Shutdown 请求；参数保存在地址稳定的 operation_state 中，
 * 挂起前不执行内核操作。
 */
class ShutdownAwaiter
    : public IoRegistrantAwaiter<ShutdownAwaiter, TypedRequest<OperationKind::SHUTDOWN>> {
  using BaseType = IoRegistrantAwaiter<
      ShutdownAwaiter,
      TypedRequest<OperationKind::SHUTDOWN>>; /**< 共用请求注册等待器的提交、取消和完成握手。 */

 public:
  /** @brief 构造 I/O 方向关闭等待器。 */
  ShutdownAwaiter(NativeDescriptor fd, int how)
      : BaseType{[&] {
          TypedRequest<OperationKind::SHUTDOWN> r;
          r.fd_ = fd;
          r.argument_ = how;
          return r;
        }()} {}

  /** @brief 构造 I/O 方向关闭等待器。 */
  ShutdownAwaiter(ResourcePtr resource, int how)
      : ShutdownAwaiter{resource ? resource->fd() : -1, how} {
    this->operation_.resource_ = std::move(resource);
  }

  /** @brief 取得异步操作结果。 */
  auto await_resume() const noexcept -> Expected<void> { return this->completion_result(); }
};
}  // namespace faio::io::detail

namespace faio::io {
/**  @brief 操作工厂与等待器在同一头文件中定义，按需包含即可，无需引入其他 I/O 操作。 */
template <class F>
inline auto shutdown(F fd, int how) {
  return detail::ShutdownAwaiter{std::move(fd), how};
}
}  // namespace faio::io
