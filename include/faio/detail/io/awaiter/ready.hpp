/**
 * @file faio/detail/io/awaiter/ready.hpp
 * @brief 就绪观察。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"
#include <utility>

namespace faio::io::detail {
/**  @brief 支持多个观察者的 ready awaiter，不消费数据；关闭/取消与读写遵循同一终态协议。 */
class ReadyAwaiter : public IoRegistrantAwaiter<ReadyAwaiter, TypedRequest<OperationKind::READY>> {
 public:
  /** @brief 构造资源就绪等待器。 */
  ReadyAwaiter(ResourcePtr resource, Interest interest)
      : IoRegistrantAwaiter{[&] {
          TypedRequest<OperationKind::READY> r;
          r.fd_ = resource ? resource->fd() : -1;
          r.argument_ = static_cast<int>(interest);
          return r;
        }()} {
    this->operation_.resource_ = std::move(resource);
  }

  /** @brief 构造资源就绪等待器。 */
  ReadyAwaiter(NativeDescriptor fd, Interest interest)
      : IoRegistrantAwaiter{[&] {
          TypedRequest<OperationKind::READY> r;
          r.fd_ = fd;
          r.argument_ = static_cast<int>(interest);
          return r;
        }()} {}

  /** @brief 取得异步操作结果。 */
  Expected<Readiness> await_resume() const noexcept { return this->completion_result(); }
};

}  // namespace faio::io::detail

namespace faio::io {
/**  @brief 操作工厂与等待器在同一头文件中定义，按需包含即可，无需引入其他 I/O 操作。 */
template <class F>
inline auto ready(F fd, Interest interest) {
  return detail::ReadyAwaiter{std::move(fd), interest};
}
}  // namespace faio::io
