/**
 * @file faio/detail/io/awaiter/open.hpp
 * @brief 打开文件。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"
#include <fcntl.h>

namespace faio::io::detail {
class OpenAwaiter : public IoRegistrantAwaiter<OpenAwaiter, TypedRequest<OperationKind::OPEN>> {
  using BaseType = IoRegistrantAwaiter<OpenAwaiter, TypedRequest<OperationKind::OPEN>>;

 public:
  /** @brief 构造文件打开请求。 */
  OpenAwaiter(NativeDescriptor directory, const char* path, int flags, mode_t mode)
      : BaseType{[&] {
          TypedRequest<OperationKind::OPEN> r;
#if defined(_WIN32)
          r.native_kind_ = NativeHandleKind::WINDOWS_HANDLE;
#endif
          r.fd_ = directory;
          r.path_ = path ? path : "";
          r.flags_ = flags;
          r.argument_ = static_cast<int>(mode);
          return r;
        }()} {
  }

  /** @brief 构造文件打开请求。 */
  OpenAwaiter(const char* path, int flags, mode_t mode)
      : OpenAwaiter{AT_FDCWD, path, flags, mode} {}

#if defined(_WIN32)
  /** @brief 取得异步操作结果。 */
  auto await_resume() const noexcept -> Expected<HANDLE> {
    this->release_result_cleanup();
    const auto& result = this->completion_result();
    if (!result)
      return std::unexpected{result.error()};
    return reinterpret_cast<HANDLE>(*result);
  }
#else
  auto await_resume() const noexcept -> Expected<NativeDescriptor> {
    this->release_result_cleanup();
    return this->completion_result();
  }
#endif
};
}  // namespace faio::io::detail

#if defined(__linux__)
#include "faio/detail/io/platform/linux/open.hpp"
#endif

namespace faio::io {
inline auto open(const char* path, int flags, mode_t mode = 0666) {
  return detail::OpenAwaiter{path, flags, mode};
}

inline auto openat(detail::NativeDescriptor directory,
                   const char* path,
                   int flags,
                   mode_t mode = 0666) {
  return detail::OpenAwaiter{directory, path, flags, mode};
}
}  // namespace faio::io
