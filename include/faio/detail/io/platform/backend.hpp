/**
 * @file faio/detail/io/platform/backend.hpp
 * @brief 后端封装与提交协议。
 */
#pragma once
#include "faio/detail/io/base/backend.hpp"
#include "faio/detail/io/platform/reactor.hpp"

namespace faio::io::detail {
/** @brief 将原生请求映射为就绪等待的适配器。 */
template <class R>
class BasicReadinessAdapter;
/** @brief 就绪反应器的静态封装。 */
template <class R>
class BasicReactorBox;
/** @brief Linux epoll 就绪反应器。 */
class EpollReactor;
/** @brief BSD kqueue 就绪反应器。 */
class KqueueReactor;
/** @brief Linux io_uring 原生完成后端。 */
class UringBackend;
#if !defined(_WIN32)
using ReadinessAdapter = BasicReadinessAdapter<ReactorBox>;
#endif
}  // namespace faio::io::detail

namespace faio::io::windows {
/** @brief Windows IOCP 原生完成后端。 */
class IocpBackend;
}  // namespace faio::io::windows

namespace faio::io::detail {
#if defined(__linux__) && defined(FAIO_HAS_IO_URING) && FAIO_HAS_IO_URING
using BackendBox = BasicBackendBox<UringBackend>;
#elif defined(__linux__)
using BackendBox = BasicBackendBox<BasicReadinessAdapter<BasicReactorBox<EpollReactor>>>;
#elif defined(__APPLE__) || defined(__FreeBSD__)
using BackendBox = BasicBackendBox<BasicReadinessAdapter<BasicReactorBox<KqueueReactor>>>;
#elif defined(_WIN32)
using BackendBox = BasicBackendBox<windows::IocpBackend>;
#endif
}  // namespace faio::io::detail
