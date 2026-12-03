/**
 * @file faio/detail/io/awaiter/close.hpp
 * @brief 安全关闭。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"
#include <utility>

namespace faio::io::detail {
/**  @brief Close 请求；参数保存在地址稳定的 operation_state 中，挂起前不执行内核操作。 */
class CloseAwaiter : public IoRegistrantAwaiter<CloseAwaiter, TypedRequest<OperationKind::CLOSE>> {
  using BaseType = IoRegistrantAwaiter<
      CloseAwaiter,
      TypedRequest<OperationKind::CLOSE>>; /**< 共用请求注册等待器的提交、取消和完成握手。 */

 public:
  /** @brief 构造资源关闭等待器。 */
  CloseAwaiter(NativeDescriptor fd)
      : BaseType{[&] {
          TypedRequest<OperationKind::CLOSE> r;
          r.fd_ = fd;
          return r;
        }()} {}

  /** @brief 构造资源关闭等待器。 */
  CloseAwaiter(ResourcePtr resource) : CloseAwaiter{resource ? resource->fd() : -1} {
    this->operation_.resource_ = std::move(resource);
  }
#if defined(_WIN32)
  /**  @brief 原生文件关闭由不可取消的清理流程处理，与 SOCKET 的关闭流程分开。 */
  CloseAwaiter(HANDLE handle) : CloseAwaiter{reinterpret_cast<NativeDescriptor>(handle)} {
    this->request_.native_kind_ = NativeHandleKind::WINDOWS_HANDLE;
    this->submission_.make_uncancellable();
  }
#endif

  /** @brief 取得异步操作结果。 */
  auto await_resume() const noexcept -> Expected<void> { return this->completion_result(); }
};
}  // namespace faio::io::detail

namespace faio::io {
/**  @brief 操作工厂与等待器在同一头文件中定义，按需包含即可，无需引入其他 I/O 操作。 */
template <class F>
inline auto close(F fd) {
  return detail::CloseAwaiter{std::move(fd)};
}
}  // namespace faio::io
