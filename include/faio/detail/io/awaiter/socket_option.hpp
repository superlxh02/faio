/**
 * @file faio/detail/io/awaiter/socket_option.hpp
 * @brief 具体套接字选项操作。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"
#if defined(_WIN32)
#include "faio/detail/io/platform/windows/error.hpp"
#endif

namespace faio::io::detail {
/** @brief 固定套接字命令只保存对应的输入和输出描述。 */
template <OperationKind Kind>
class SocketCommandAwaiter
    : public IoRegistrantAwaiter<SocketCommandAwaiter<Kind>, TypedRequest<Kind>> {
  using BaseType = IoRegistrantAwaiter<SocketCommandAwaiter<Kind>, TypedRequest<Kind>>;

 public:
  SocketCommandAwaiter(NativeDescriptor descriptor, int level, int option, void* value, int length)
      : BaseType{[&] {
          TypedRequest<Kind> request;
          request.fd_ = descriptor;
          request.argument_ = level;
          request.argument2_ = option;
          if constexpr (Kind == OperationKind::GETSOCKOPT)
            request.buffer_ = value;
          else
            request.const_buffer_ = value;
          if (length >= 0)
            request.length_ = static_cast<std::size_t>(length);
          return request;
        }()} {
    if (length < 0)
      this->set_construction_error(EINVAL);
  }

  /** @brief 交付套接字控制结果。 */
  Expected<std::size_t> await_resume() const noexcept { return this->completion_result(); }
};
}  // namespace faio::io::detail

namespace faio::io {
/**  @brief 操作工厂与等待器在同一头文件中定义，按需包含即可，无需引入其他 I/O 操作。 */
inline auto getsockopt(
    detail::NativeDescriptor fd, int level, int option, void* value, int length) {
  return detail::SocketCommandAwaiter<detail::OperationKind::GETSOCKOPT>{
      fd, level, option, value, length};
}

/** @brief 设置原生套接字选项。 */
inline auto setsockopt(
    detail::NativeDescriptor fd, int level, int option, void* value, int length) {
  return detail::SocketCommandAwaiter<detail::OperationKind::SETSOCKOPT>{
      fd, level, option, value, length};
}

}  // namespace faio::io
