/**
 * @file faio/detail/io/platform/unix/native_operations.hpp
 * @brief 原生操作适配。
 */
#pragma once
#include "faio/detail/common/error.hpp"
#include "faio/detail/io/platform/native_types.hpp"
#include <fcntl.h>
#include <unistd.h>

namespace faio::io::detail::native_operations {
/** @brief 关闭尚未绑定 IO 域的原生资源，确保导入失败路径不泄漏句柄。 */
template <class Resource>
void close_unbound_resource(Resource& resource) noexcept {
  const auto fd = resource.handle_.exchange(-1);
  if (fd >= 0)
    (void)::close(fd);
}

/** @brief 初始化资源的原生种类及平台属性，后续热路径使用缓存值。 */
template <class Resource>
void initialize_resource_kind(Resource&, bool) noexcept {}

/** @brief 配置原生描述符的非阻塞状态，错误按平台原生约定转换。 */
inline Expected<void> set_nonblocking(NativeDescriptor fd, bool enabled) noexcept {
  if (!enabled)
    return std::unexpected{make_error(EINVAL)};
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
    return std::unexpected{make_error(errno)};
  return {};
}

/** @brief 查询原生描述符的非阻塞状态，错误按平台原生约定转换。 */
inline Expected<bool> nonblocking(NativeDescriptor fd) noexcept {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0)
    return std::unexpected{make_error(errno)};
  return (flags & O_NONBLOCK) != 0;
}
}  // namespace faio::io::detail::native_operations
