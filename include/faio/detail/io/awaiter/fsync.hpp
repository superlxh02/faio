/**
 * @file faio/detail/io/awaiter/fsync.hpp
 * @brief 文件持久化。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"
#include <utility>

namespace faio::io::detail {
/**  @brief Fsync 请求；参数保存在地址稳定的 operation_state 中，挂起前不执行内核操作。 */
class FsyncAwaiter : public IoRegistrantAwaiter<FsyncAwaiter, TypedRequest<OperationKind::FSYNC>> {
  using BaseType = IoRegistrantAwaiter<
      FsyncAwaiter,
      TypedRequest<OperationKind::FSYNC>>; /**< 共用请求注册等待器的提交、取消和完成握手。 */

 public:
  /** @brief 构造文件持久化等待器。 */
  FsyncAwaiter(NativeDescriptor fd, unsigned flags)
      : BaseType{[&] {
          TypedRequest<OperationKind::FSYNC> r;
#if defined(_WIN32)
          r.native_kind_ = NativeHandleKind::WINDOWS_HANDLE;
#endif
          r.fd_ = fd;
          r.flags_ = static_cast<int>(flags);
          return r;
        }()} {
  }

  /** @brief 构造文件持久化等待器。 */
  FsyncAwaiter(ResourcePtr resource, unsigned flags)
      : FsyncAwaiter{resource ? resource->fd() : -1, flags} {
    this->operation_.resource_ = std::move(resource);
  }

  /** @brief 取得异步操作结果。 */
  auto await_resume() const noexcept -> Expected<void> { return this->completion_result(); }
};
}  // namespace faio::io::detail

namespace faio::io {
/**  @brief 操作工厂与等待器在同一头文件中定义，按需包含即可，无需引入其他 I/O 操作。 */
template <class F>
inline auto fsync(F fd, unsigned flags = 0) {
  return detail::FsyncAwaiter{std::move(fd), flags};
}
}  // namespace faio::io
