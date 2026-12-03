/**
 * @file faio/detail/io/platform/reactor.hpp
 * @brief 就绪反应器。
 */
#pragma once
#include "faio/detail/io/base/reactor.hpp"

namespace faio::io::detail {
#if defined(__linux__)
/** @brief Linux epoll 就绪反应器。 */
class EpollReactor;
using ReactorBox = BasicReactorBox<EpollReactor>;
#elif defined(__APPLE__) || defined(__FreeBSD__)
/** @brief BSD kqueue 就绪反应器。 */
class KqueueReactor;
using ReactorBox = BasicReactorBox<KqueueReactor>;
#endif
}  // namespace faio::io::detail

#if !defined(_WIN32)
namespace faio::io::detail {
/** @brief 构造当前平台的就绪反应器。 */
ReactorBox make_platform_reactor();
}  // namespace faio::io::detail
#endif
