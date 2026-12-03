/**
 * @file faio/detail/io/awaiter/write.hpp
 * @brief 写入字节。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"
#include <utility>

namespace faio::io::detail {
/**  @brief Write 请求；参数保存在地址稳定的 operation_state 中，挂起前不执行内核操作。 */
class WriteAwaiter : public IoRegistrantAwaiter<WriteAwaiter, TypedRequest<OperationKind::WRITE>> {
  using BaseType = IoRegistrantAwaiter<
      WriteAwaiter,
      TypedRequest<OperationKind::WRITE>>; /**< 共用请求注册等待器的提交、取消和完成握手。 */

 public:
  /** @brief 构造写入等待器。 */
  WriteAwaiter(NativeDescriptor fd, const void* buffer, std::size_t length, std::uint64_t offset)
      : BaseType{[&] {
          TypedRequest<OperationKind::WRITE> r;
#if defined(_WIN32)
          r.native_kind_ = NativeHandleKind::WINDOWS_HANDLE;
          r.windows_implicit_cursor_ = offset == UINT64_MAX;
#endif
          r.fd_ = fd;
          r.const_buffer_ = buffer;
          r.length_ = length;
          r.offset_ = offset;
          return r;
        }()} {
  }

  /** @brief 构造写入等待器。 */
  WriteAwaiter(ResourcePtr resource, const void* buffer, std::size_t length, std::uint64_t offset)
      : WriteAwaiter{resource ? resource->fd() : -1, buffer, length, offset} {
    this->operation_.resource_ = std::move(resource);
  }

  /** @brief 取得异步操作结果。 */
  auto await_resume() const noexcept -> Expected<std::size_t> { return this->completion_result(); }
};
}  // namespace faio::io::detail

namespace faio::io {
/**  @brief 操作工厂与等待器在同一头文件中定义，按需包含即可，无需引入其他 I/O 操作。 */
template <class F>
inline auto write(F fd, const void* buffer, std::size_t length, std::uint64_t offset = UINT64_MAX) {
  return detail::WriteAwaiter{std::move(fd), buffer, length, offset};
}
}  // namespace faio::io
