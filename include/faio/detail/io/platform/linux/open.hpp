/**
 * @file faio/detail/io/platform/linux/open.hpp
 * @brief 打开文件。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"
#include <fcntl.h>
#include <linux/openat2.h>

namespace faio::io::detail {
/**  @brief Linux openat2 扩展，按值持有 open_how 参数，磁盘调用交给文件服务。 */
class Open2Awaiter : public IoRegistrantAwaiter<Open2Awaiter, TypedRequest<OperationKind::OPEN2>> {
 public:
  /** @brief 构造带路径解析约束的文件打开等待器。 */
  Open2Awaiter(int directory, const char* path, const open_how* how)
      : IoRegistrantAwaiter{[&] {
          TypedRequest<OperationKind::OPEN2> request;
          request.fd_ = directory;
          request.path_ = path ? path : "";
          if (how) {
            request.extension_flags_ = how->flags;
            request.extension_mode_ = how->mode;
            request.extension_resolve_ = how->resolve;
          }
          return request;
        }()} {
    if (!how)
      this->set_construction_error(EINVAL);
  }

  /** @brief 构造带路径解析约束的文件打开等待器。 */
  Open2Awaiter(const char* path, const open_how* how) : Open2Awaiter{AT_FDCWD, path, how} {}

  /** @brief 取得异步操作结果。 */
  Expected<NativeDescriptor> await_resume() const noexcept {
    this->release_result_cleanup();
    return this->completion_result();
  }
};
}  // namespace faio::io::detail
