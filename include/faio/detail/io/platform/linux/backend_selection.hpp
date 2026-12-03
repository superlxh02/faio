/**
 * @file faio/detail/io/platform/linux/backend_selection.hpp
 * @brief 编译期后端选择。
 */
#pragma once
#include <cstdint>
#include <optional>
#include <stdexcept>
#if defined(__linux__)
#include <cerrno>
#include <charconv>
#include <string_view>
#include <sys/utsname.h>
#include <system_error>

namespace faio::runtime {
/**  @brief Linux 后端标识；构建时固定一种，显式配置仅验证与构建匹配。 */
enum class IoBackend : std::uint8_t { IO_EPOLL, IO_URING };
}  // namespace faio::runtime

namespace faio::io::detail {
/** @brief Linux 内核版本号。 */
struct kernel_version_t {
  unsigned major_{}, minor_{}; /**< 内核的次版本号，用于初始化阶段判断能力。 */
};

/**  @brief 按数字读取 uname release；用于验证固定 uring 构建的最低内核版本。 */
inline kernel_version_t parse_kernel_version(std::string_view release) {
  kernel_version_t result;
  const auto first =
      std::from_chars(release.data(), release.data() + release.size(), result.major_);
  if (first.ec != std::errc{} || first.ptr == release.data() + release.size() || *first.ptr != '.')
    throw std::invalid_argument("无法解析 Linux 内核版本");
  const auto second =
      std::from_chars(first.ptr + 1, release.data() + release.size(), result.minor_);
  if (second.ec != std::errc{})
    throw std::invalid_argument("无法解析 Linux 内核次版本");
  return result;
}

#if defined(FAIO_HAS_IO_URING) && FAIO_HAS_IO_URING
inline constexpr auto compiled_io_backend = runtime::IoBackend::IO_URING;
#else
inline constexpr auto compiled_io_backend = runtime::IoBackend::IO_EPOLL;
#endif

/** @brief 解析当前平台的 I/O 后端配置。 */
inline runtime::IoBackend resolve_io_backend(std::optional<runtime::IoBackend> requested,
                                             [[maybe_unused]] kernel_version_t version) {
  if (requested && *requested != compiled_io_backend)
    throw std::invalid_argument(
        "IO 后端已在编译期固定；epoll 请构建 FAIO_ENABLE_IO_URING=OFF，uring 请构建 ON");
#if defined(FAIO_HAS_IO_URING) && FAIO_HAS_IO_URING
  if (!(version.major_ > 5 || (version.major_ == 5 && version.minor_ >= 10)))
    throw std::invalid_argument(
        "本构建固定 io_uring，需要 Linux >= 5.10；旧内核请重新构建 epoll 版本");
#endif
  return compiled_io_backend;
}

/** @brief 解析当前平台的 I/O 后端配置。 */
inline runtime::IoBackend resolve_io_backend(std::optional<runtime::IoBackend> requested) {
#if !defined(FAIO_HAS_IO_URING) || !FAIO_HAS_IO_URING
  return resolve_io_backend(requested, {});
#else
  utsname info{};
  if (::uname(&info) < 0)
    throw std::system_error(errno, std::generic_category(), "uname");
  return resolve_io_backend(requested, parse_kernel_version(info.release));
#endif
}
}  // namespace faio::io::detail
#endif
