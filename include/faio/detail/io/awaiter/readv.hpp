/**
 * @file faio/detail/io/awaiter/readv.hpp
 * @brief 分散读取。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"
#include <utility>

namespace faio::io::detail {
/**  @brief ReadV 请求；参数保存在地址稳定的 operation_state 中，挂起前不执行内核操作。 */
class ReadVAwaiter : public IoRegistrantAwaiter<ReadVAwaiter, TypedRequest<OperationKind::READV>> {
  using BaseType = IoRegistrantAwaiter<
      ReadVAwaiter,
      TypedRequest<OperationKind::READV>>; /**< 共用请求注册等待器的提交、取消和完成握手。 */

 public:
  /** @brief 构造向量读取等待器。 */
  ReadVAwaiter(NativeDescriptor fd,
               const iovec* vectors,
               unsigned count,
               std::uint64_t offset,
               int flags = 0)
      : BaseType{[&] {
          TypedRequest<OperationKind::READV> r;
#if defined(_WIN32)
          r.native_kind_ = NativeHandleKind::WINDOWS_HANDLE;
          r.windows_implicit_cursor_ = offset == UINT64_MAX;
#endif
          r.fd_ = fd;
          if (count && count <= native_iov_limit && count <= INT_MAX && vectors)
            r.vectors_.assign(vectors, vectors + count);
          r.offset_ = offset;
          r.flags_ = flags;
          return r;
        }()} {
    if (count > native_iov_limit || count > INT_MAX)
      this->set_construction_error(EINVAL);
    else if (count && !vectors)
      this->set_construction_error(EFAULT);
  }

  /** @brief 构造向量读取等待器。 */
  ReadVAwaiter(ResourcePtr resource,
               const iovec* vectors,
               unsigned count,
               std::uint64_t offset,
               int flags = 0)
      : ReadVAwaiter{resource ? resource->fd() : -1, vectors, count, offset, flags} {
    this->operation_.resource_ = std::move(resource);
  }

  /** @brief 取得异步操作结果。 */
  auto await_resume() const noexcept -> Expected<std::size_t> { return this->completion_result(); }
};
}  // namespace faio::io::detail

namespace faio::io {
/**  @brief 操作工厂与等待器在同一头文件中定义，按需包含即可，无需引入其他 I/O 操作。 */
template <class F>
inline auto readv(
    F fd, const iovec* vectors, unsigned count, std::uint64_t offset = UINT64_MAX, int flags = 0) {
  return detail::ReadVAwaiter{std::move(fd), vectors, count, offset, flags};
}
}  // namespace faio::io
