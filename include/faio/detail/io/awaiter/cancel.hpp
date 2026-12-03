/**
 * @file faio/detail/io/awaiter/cancel.hpp
 * @brief 按代际取消操作。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"
#include <utility>

namespace faio::io::detail {
/**
 * @brief Cancel 请求；0、ALL(1)、FD(2) 和 ALL|FD(3) 均遵循本资源的统一取消语义。
 * @details 控制请求成功不表示原 CQE 已消费；原请求 await_resume 后才可复用数据缓冲区。
 * FD_FIXED、ANY 等需要额外原生身份的匹配选项返回 ENOTSUP。
 * 参数保存在地址稳定的 operation_state 中，挂起前不执行内核操作。
 */
class CancelAwaiter
    : public IoRegistrantAwaiter<CancelAwaiter, TypedRequest<OperationKind::CANCEL>> {
  using BaseType = IoRegistrantAwaiter<
      CancelAwaiter,
      TypedRequest<OperationKind::CANCEL>>; /**< 共用请求注册等待器的提交、取消和完成握手。 */

 public:
  /** @brief 构造 I/O 取消等待器。 */
  CancelAwaiter(NativeDescriptor fd, unsigned flags)
      : BaseType{[&] {
          TypedRequest<OperationKind::CANCEL> r;
          r.fd_ = fd;
          r.flags_ = static_cast<int>(flags);
          return r;
        }()} {}

  /** @brief 构造 I/O 取消等待器。 */
  CancelAwaiter(ResourcePtr resource, unsigned flags)
      : CancelAwaiter{resource ? resource->fd() : -1, flags} {
    this->operation_.resource_ = std::move(resource);
  }

  /** @brief 取得异步操作结果。 */
  auto await_resume() const noexcept -> Expected<void> { return this->completion_result(); }
};
}  // namespace faio::io::detail

namespace faio::io {
/**  @brief 操作工厂与等待器在同一头文件中定义，按需包含即可，无需引入其他 I/O 操作。 */
template <class F>
inline auto cancel(F fd, unsigned flags = 0) {
  return detail::CancelAwaiter{std::move(fd), flags};
}
}  // namespace faio::io
