/**
 * @file faio/detail/io/backend/factory.hpp
 * @brief 平台后端工厂。
 */
#pragma once
#include "faio/detail/io/backend/epoll/backend.hpp"
#include "faio/detail/io/backend/iocp/backend.hpp"
#include "faio/detail/io/backend/kqueue/backend.hpp"
#include "faio/detail/io/backend/uring/backend.hpp"
#include "faio/detail/io/platform/backend.hpp"
#include "faio/detail/io/platform/linux/backend_selection.hpp"
#include "faio/detail/io/platform/reactor.hpp"
#include <memory>

#if defined(_WIN32)
#include <expected>
#include <system_error>
#elif defined(__linux__)
#include <optional>
#endif

#if defined(_WIN32)
namespace faio::io::windows {
using BackendBox = ::faio::io::detail::BackendBox;

/**  @brief 初始化 IOCP 并建立选定拥有者；失败保留原生错误。 */
inline std::expected<BackendBox, std::error_code> make_iocp_backend() noexcept {
  try {
    return BackendBox{std::make_unique<IocpBackend>()};
  } catch (const std::system_error& error) {
    return std::unexpected{error.code()};
  } catch (...) {
    return std::unexpected{std::make_error_code(std::errc::not_enough_memory)};
  }
}
}  // namespace faio::io::windows
#endif

namespace faio::io::detail {
#if defined(__linux__)
/** @brief 管理 epoll 后端的对象，供平台选择和独立 backend 约定共用。 */
inline auto make_epoll_backend() {
  using Reactor = BasicReactorBox<EpollReactor>;
  return BasicBackendBox<EpollBackend>{
      std::make_unique<EpollBackend>(Reactor{std::make_unique<EpollReactor>()})};
}

/** @brief 构造当前平台的就绪反应器。 */
inline ReactorBox make_platform_reactor() {
  return ReactorBox{std::make_unique<EpollReactor>()};
}
#elif defined(__APPLE__) || defined(__FreeBSD__)
/** @brief 管理 kqueue 后端的对象，供平台选择和独立 backend 约定共用。 */
inline auto make_kqueue_backend() {
  using Reactor = BasicReactorBox<KqueueReactor>;
  return BasicBackendBox<KqueueBackend>{
      std::make_unique<KqueueBackend>(Reactor{std::make_unique<KqueueReactor>()})};
}

/** @brief 构造当前平台的就绪反应器。 */
inline ReactorBox make_platform_reactor() {
  return ReactorBox{std::make_unique<KqueueReactor>()};
}
#endif

inline BackendBox make_platform_backend(
#if defined(__linux__)
    std::optional<runtime::IoBackend> requested = {},
#endif
    [[maybe_unused]] unsigned ring_capacity = 256) {
#if defined(__linux__)
  (void)resolve_io_backend(requested);
#if defined(FAIO_HAS_IO_URING) && FAIO_HAS_IO_URING
  return BackendBox{std::make_unique<UringBackend>(ring_capacity)};
#else
  return BackendBox{make_epoll_backend()};
#endif
#elif defined(__APPLE__) || defined(__FreeBSD__)
  return BackendBox{make_kqueue_backend()};
#elif defined(_WIN32)
  auto backend = windows::make_iocp_backend();
  if (!backend)
    throw std::system_error(backend.error(), "IOCP 初始化失败");
  return std::move(*backend);
#else
#error "faio has no IO backend for this platform"
#endif
}
}  // namespace faio::io::detail
