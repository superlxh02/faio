/**
 * @file faio/detail/io/platform/unix/request_operations.hpp
 * @brief 具体操作的系统调用实现。
 */
#pragma once
#include "faio/detail/io/core/request_rules.hpp"
#include "faio/detail/io/protocol/typed_request.hpp"
#include "faio/detail/io/core/resource_state.hpp"
#include <cerrno>
#include <limits>
#include <fcntl.h>
#include <pthread.h>
#include <poll.h>
#include <system_error>
#include "faio/detail/io/protocol/reactor.hpp"
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <linux/openat2.h>
#include <sys/syscall.h>
#endif

namespace faio::io::detail::unix_operations {
/** @brief 校验借用句柄属性，并为就绪后端准备必要的非阻塞设置。 */
inline bool prepare_borrowed_descriptor(int fd) {
  struct stat status{};
  if (::fstat(fd, &status) < 0)
    throw std::system_error(errno, std::generic_category());
  const bool regular =
      S_ISREG(status.st_mode) || S_ISDIR(status.st_mode) || S_ISBLK(status.st_mode);
  if (!regular) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
      throw std::system_error(errno, std::generic_category());
#ifdef F_SETNOSIGPIPE
    if (S_ISFIFO(status.st_mode) && ::fcntl(fd, F_SETNOSIGPIPE, 1) < 0)
      throw std::system_error(errno, std::generic_category());
#endif
#ifdef SO_NOSIGPIPE
    if (S_ISSOCK(status.st_mode)) {
      const int enabled = 1;
      if (::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) < 0)
        throw std::system_error(errno, std::generic_category());
    }
#endif
  }
  return regular;
}

/** @brief 请求安全写半关闭，保持读方向独立，不产生额外的读 EOF。 */
inline void shutdown_write(int fd) noexcept {
  (void)::shutdown(fd, SHUT_WR);
}

/** @brief 读取资源的就绪标志。 */
inline std::uint32_t readiness_flags(std::int64_t result) noexcept {
  std::uint32_t flags{};
  if (result & (POLLIN | POLLPRI))
    flags |= READABLE_BIT;
  if (result & POLLOUT)
    flags |= WRITABLE_BIT;
  if (result & POLLERR)
    flags |= ERROR_BIT;
  if (result & POLLHUP)
    flags |= READABLE_BIT | WRITABLE_BIT | CLOSED_BIT;
#ifdef POLLRDHUP
  if (result & POLLRDHUP)
    flags |= READABLE_BIT | READ_CLOSED_BIT;
#endif
  return flags;
}

/** @brief 在控制面首次绑定资源时查询 socket 地址族并缓存结果。 */
inline int query_socket_family(int fd) noexcept {
  int family = AF_UNSPEC;
#if defined(SO_DOMAIN)
  socklen_t length = sizeof(family);
  if (::getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &family, &length) < 0)
    return AF_UNSPEC;
#else
  sockaddr_storage address{};
  socklen_t length = sizeof(address);
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) < 0)
    return AF_UNSPEC;
  family = address.ss_family;
#endif
  return family;
}

/** @brief 向管道写入并处理 SIGPIPE。 */
template <class F>
inline ssize_t pipe_write(F&& call) noexcept {
  sigset_t signal_set, previous, pending;
  sigemptyset(&signal_set);
  sigaddset(&signal_set, SIGPIPE);
  const int mask_error = ::pthread_sigmask(SIG_BLOCK, &signal_set, &previous);
  if (mask_error) {
    errno = mask_error;
    return -1;
  }
  (void)::sigpending(&pending);
  const bool already_pending = sigismember(&pending, SIGPIPE) == 1;
  const auto result = call();
  const int error = errno;
  if (result < 0 && error == EPIPE && !already_pending) {
    (void)::sigpending(&pending);
    if (sigismember(&pending, SIGPIPE) == 1) {
      int consumed{};
      (void)::sigwait(&signal_set, &consumed);
    }
  }
  (void)::pthread_sigmask(SIG_SETMASK, &previous, nullptr);
  errno = error;
  return result;
}

/** @brief 具体 RECV 或 SEND 只实例化对应的缓冲区方向。 */
template <OperationKind Kind>
inline std::int64_t perform_socket_scalar(TypedRequest<Kind>& request) noexcept {
  static_assert(Kind == OperationKind::RECV || Kind == OperationKind::SEND);
  ssize_t result;
  do {
    if constexpr (Kind == OperationKind::RECV)
      result = ::recv(request.fd_, request.buffer_, request.length_, request.flags_);
    else
      result = ::send(request.fd_,
                      request.const_buffer_,
                      request.length_,
                      request.flags_
#ifdef MSG_NOSIGNAL
                          | MSG_NOSIGNAL
#endif
      );
  } while (result < 0 && errno == EINTR);
  return result >= 0 ? result : -errno;
}

/** @brief 具体操作直接执行对应系统调用。 */
template <OperationKind Kind>
inline std::int64_t perform(TypedRequest<Kind>& r,
                            bool& connecting,
                            const ResourceState* resource = nullptr) noexcept {
  if constexpr (Kind == OperationKind::READ || Kind == OperationKind::WRITE
                || Kind == OperationKind::READV || Kind == OperationKind::WRITEV)
    if (r.offset_ != UINT64_MAX && resource && resource->regular_file_
        && r.offset_ > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()))
      return -EINVAL;

  ssize_t result = -1;
  do {
    if constexpr (Kind == OperationKind::RECV || Kind == OperationKind::SEND) {
      return perform_socket_scalar(r);
    } else if constexpr (Kind == OperationKind::RECVFROM) {
      result = ::recvfrom(
          r.fd_, r.buffer_, r.length_, r.flags_, r.output_address_, r.output_address_length_);
    } else if constexpr (Kind == OperationKind::SENDTO) {
      result = ::sendto(r.fd_,
                        r.const_buffer_,
                        r.length_,
                        r.flags_
#ifdef MSG_NOSIGNAL
                            | MSG_NOSIGNAL
#endif
                        ,
                        reinterpret_cast<const sockaddr*>(&r.address_),
                        r.address_length_);
    } else if constexpr (Kind == OperationKind::RECVMSG) {
      result = ::recvmsg(r.fd_, r.output_message_, r.flags_);
    } else if constexpr (Kind == OperationKind::SENDMSG) {
      result = ::sendmsg(r.fd_,
                         &r.message_,
                         r.flags_
#ifdef MSG_NOSIGNAL
                             | MSG_NOSIGNAL
#endif
      );
    } else if constexpr (Kind == OperationKind::READ) {
      result = (r.offset_ == UINT64_MAX || (resource && !resource->regular_file_))
                   ? ::read(r.fd_, r.buffer_, r.length_)
                   : ::pread(r.fd_, r.buffer_, r.length_, static_cast<off_t>(r.offset_));
    } else if constexpr (Kind == OperationKind::WRITE) {
      result = (r.offset_ == UINT64_MAX || (resource && !resource->regular_file_))
                   ? (resource && !resource->regular_file_
                          ? pipe_write([&] { return ::write(r.fd_, r.const_buffer_, r.length_); })
                          : ::write(r.fd_, r.const_buffer_, r.length_))
                   : ::pwrite(r.fd_, r.const_buffer_, r.length_, static_cast<off_t>(r.offset_));
    } else if constexpr (Kind == OperationKind::READV) {
      if (r.flags_) {
#if defined(__linux__) && defined(__GLIBC__)
        const auto offset = r.offset_ == UINT64_MAX || (resource && !resource->regular_file_)
                                ? off_t{-1}
                                : static_cast<off_t>(r.offset_);
        result = ::preadv2(
            r.fd_, r.vectors_.data(), static_cast<int>(r.vectors_.size()), offset, r.flags_);
        break;
#else
        return -ENOTSUP;
#endif
      }
      result = (r.offset_ == UINT64_MAX || (resource && !resource->regular_file_))
                   ? ::readv(r.fd_, r.vectors_.data(), static_cast<int>(r.vectors_.size()))
                   : ::preadv(r.fd_,
                              r.vectors_.data(),
                              static_cast<int>(r.vectors_.size()),
                              static_cast<off_t>(r.offset_));
    } else if constexpr (Kind == OperationKind::WRITEV) {
      if (r.flags_) {
#if defined(__linux__) && defined(__GLIBC__)
        const auto offset = r.offset_ == UINT64_MAX || (resource && !resource->regular_file_)
                                ? off_t{-1}
                                : static_cast<off_t>(r.offset_);
        if (resource && !resource->regular_file_)
          result = pipe_write([&] {
            return ::pwritev2(
                r.fd_, r.vectors_.data(), static_cast<int>(r.vectors_.size()), offset, r.flags_);
          });
        else
          result = ::pwritev2(
              r.fd_, r.vectors_.data(), static_cast<int>(r.vectors_.size()), offset, r.flags_);
        break;
#else
        return -ENOTSUP;
#endif
      }
      result = (r.offset_ == UINT64_MAX || (resource && !resource->regular_file_))
                   ? (resource && !resource->regular_file_
                          ? pipe_write([&] {
                              return ::writev(
                                  r.fd_, r.vectors_.data(), static_cast<int>(r.vectors_.size()));
                            })
                          : ::writev(r.fd_, r.vectors_.data(), static_cast<int>(r.vectors_.size())))
                   : ::pwritev(r.fd_,
                               r.vectors_.data(),
                               static_cast<int>(r.vectors_.size()),
                               static_cast<off_t>(r.offset_));
    } else if constexpr (Kind == OperationKind::CONNECT) {
      if (!connecting) {
        result =
            ::connect(r.fd_, reinterpret_cast<const sockaddr*>(&r.address_), r.address_length_);
        if (result < 0 && errno == EINPROGRESS) {
          connecting = true;
          return -EAGAIN;
        }
      } else {
        int error{};
        socklen_t size = sizeof(error);
        if (::getsockopt(r.fd_, SOL_SOCKET, SO_ERROR, &error, &size) < 0)
          return -errno;
        if (error)
          return -error;
        sockaddr_storage peer{};
        socklen_t peer_length = sizeof(peer);
        if (::getpeername(r.fd_, reinterpret_cast<sockaddr*>(&peer), &peer_length) < 0)
          return errno == ENOTCONN ? -EAGAIN : -errno;
        result = 0;
      }
    } else if constexpr (Kind == OperationKind::ACCEPT) {
#if defined(__linux__)
      result = ::accept4(r.fd_,
                         r.output_address_,
                         r.output_address_length_,
                         r.flags_ | SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
      if (r.flags_)
        return -ENOTSUP;

      result = ::accept(r.fd_, r.output_address_, r.output_address_length_);
      if (result >= 0) {
        const int fd = static_cast<int>(result);
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0
            || ::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
          const int error = errno;
          (void)::close(fd);
          return -error;
        }
#ifdef SO_NOSIGPIPE
        const int enabled = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
      }
#endif
    } else if constexpr (Kind == OperationKind::OPEN) {
      result =
          ::openat(r.fd_, r.path_.c_str(), r.flags_ | O_CLOEXEC, static_cast<mode_t>(r.argument_));
    } else if constexpr (Kind == OperationKind::OPEN2) {
#if defined(__linux__) && defined(SYS_openat2)
      {
        const open_how how{r.extension_flags_ | O_CLOEXEC, r.extension_mode_, r.extension_resolve_};
        result = ::syscall(SYS_openat2, r.fd_, r.path_.c_str(), &how, sizeof(how));
      }
      break;
#else
      return -ENOTSUP;
#endif
    } else if constexpr (Kind == OperationKind::FSYNC) {
      if (r.flags_ & ~1)
        return -EINVAL;
#if defined(__linux__)
      result = r.flags_ ? ::fdatasync(r.fd_) : ::fsync(r.fd_);
#else
      result = ::fsync(r.fd_);
#endif
    } else if constexpr (Kind == OperationKind::CLOSE) {
      result = ::close(r.fd_);
    } else if constexpr (Kind == OperationKind::SHUTDOWN) {
      result = ::shutdown(r.fd_, r.argument_);
    } else if constexpr (Kind == OperationKind::SOCKET) {
      if (r.flags_)
        return -ENOTSUP;

#if defined(__linux__)
      result = ::socket(r.argument_, r.argument2_ | SOCK_NONBLOCK | SOCK_CLOEXEC, r.argument3_);
#else
      result = ::socket(r.argument_, r.argument2_, r.argument3_);
      if (result >= 0) {
        const int fd = static_cast<int>(result);
        if (::fcntl(fd, F_SETFL, O_NONBLOCK) < 0 || ::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
          const int error = errno;
          (void)::close(fd);
          return -error;
        }
      }
#endif
    } else if constexpr (Kind == OperationKind::GETSOCKOPT) {
      {
        auto size = static_cast<socklen_t>(r.length_);
        result = ::getsockopt(r.fd_, r.argument_, r.argument2_, r.buffer_, &size);
        if (!result)
          result = size;
        break;
      }
    } else if constexpr (Kind == OperationKind::SETSOCKOPT) {
      result = ::setsockopt(
          r.fd_, r.argument_, r.argument2_, r.const_buffer_, static_cast<socklen_t>(r.length_));
    } else if constexpr (Kind == OperationKind::SOCKET_INQ) {
      {
        int queued{};
        result = ::ioctl(r.fd_, FIONREAD, &queued);
        if (!result)
          result = queued;
        break;
      }
    } else if constexpr (Kind == OperationKind::SOCKET_OUTQ) {
      {
        int queued{};
#if defined(TIOCOUTQ)
        result = ::ioctl(r.fd_, TIOCOUTQ, &queued);
#elif defined(SO_NWRITE)
        socklen_t size = sizeof(queued);
        result = ::getsockopt(r.fd_, SOL_SOCKET, SO_NWRITE, &queued, &size);
#else
        return -ENOTSUP;
#endif
        if (!result)
          result = queued;
        break;
      }
    } else if constexpr (Kind == OperationKind::UNSUPPORTED || Kind == OperationKind::SEND_ZC
                         || Kind == OperationKind::SENDMSG_ZC) {
      return -ENOTSUP;
    } else {
      return -EOPNOTSUPP;
    }
  } while (result < 0 && errno == EINTR);
  return result >= 0 ? result : -errno;
}
}  // namespace faio::io::detail::unix_operations
