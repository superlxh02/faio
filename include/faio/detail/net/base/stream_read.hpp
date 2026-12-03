/**
 * @file faio/detail/net/base/stream_read.hpp
 * @brief 字节流读取算法。
 */
#ifndef FAIO_DETAIL_NET_BASE_STREAM_READ_HPP
#define FAIO_DETAIL_NET_BASE_STREAM_READ_HPP
#include "faio/detail/net/platform/select.hpp"
#include "faio/detail/common/error.hpp"
#include "faio/detail/coroutine/task.hpp"
#include "faio/detail/io/base/buffer.hpp"
#include "faio/detail/io/awaiter/recv.hpp"
#include "faio/detail/io/awaiter/recvmsg.hpp"
#include "faio/detail/io/core/direction_lease.hpp"
#include "faio/detail/net/base/awaiter_options.hpp"
#include <array>
#include <climits>
#include <span>
#include <vector>

namespace faio::net::detail {
/**  @brief recvmsg 组合 awaiter；iovec 与 msghdr 始终位于最终协程帧内。 */
template <std::size_t N>
class VectoredRead : public AwaiterOptions<VectoredRead<N>> {
 public:
  /** @brief 接管源对象的状态和资源租约。 */
  template <class... Buffers>
  VectoredRead(std::shared_ptr<io::detail::ResourceState> resource, Buffers&&... buffers)
      : resource_{std::move(resource)},
        vectors_{iovec{std::span<char>{buffers}.data(), std::span<char>{buffers}.size_bytes()}...},
        message_{[&] {
          msghdr message{};
          message.msg_iov = vectors_.data();
          message.msg_iovlen = N;
          return message;
        }()},
        operation_{io::recvmsg(resource_, &message_, 0)} {
    operation_.empty_success();
    message_.msg_iov = vectors_.data();
    message_.msg_iovlen = N;
  }

  /** @brief 禁止复制此对象。 */
  VectoredRead(const VectoredRead&) = delete;

  /**  @brief 仅提交前可移动；重建操作使原生消息指针指向新 awaiter。 */
  VectoredRead(VectoredRead&& other) noexcept
      : AwaiterOptions<VectoredRead<N>>{std::move(other)},
        resource_{std::move(other.resource_)},
        vectors_{other.vectors_},
        message_{[&] {
          msghdr message{};
          message.msg_iov = vectors_.data();
          message.msg_iovlen = N;
          return message;
        }()},
        operation_{io::recvmsg(resource_, &message_, 0)} {
    operation_.empty_success();
    message_.msg_iov = vectors_.data();
    message_.msg_iovlen = N;
  }

  /** @brief 检查等待是否已经满足；返回 true 时编译器跳过挂起登记。 */
  auto await_ready() noexcept { return operation_.await_ready(); }

  /** @brief 登记恢复目标，按等待协议交接挂起与完成责任。 */
  template <class Promise>
  auto await_suspend(std::coroutine_handle<Promise> continuation) {
    this->configure(operation_);
    return operation_.await_suspend(continuation);
  }

  /** @brief 完成交接后领取结果，并按接口约定传播失败或取消。 */
  auto await_resume() noexcept { return operation_.await_resume(); }

 private:
  std::shared_ptr<io::detail::ResourceState>
      resource_; /**< 共享资源控制块的租约，在挂起期间保持句柄身份及所属 I/O 域不变。 */
  std::array<iovec, N> vectors_{}; /**< 分散/聚集 I/O 的缓冲区描述，调用方仍须保持负载有效。 */
  msghdr message_{};               /**< 稳定保存的消息描述及缓冲区引用，安全完成前不得迁移。 */
  decltype(io::recvmsg(
      std::declval<std::shared_ptr<io::detail::ResourceState>>(),
      nullptr,
      0)) operation_; /**< 地址固定的底层异步操作，由包装器负责启动、等待和交付结果。 */
};

/**  @brief 借用 iovec 数组的分散读取，不复制 payload、不新增 task 帧。 */
class BorrowedVectoredRead : public AwaiterOptions<BorrowedVectoredRead> {
 public:
  /** @brief 借用分散读取描述表，调用方须保证其存活至操作完成。 */
  BorrowedVectoredRead(std::shared_ptr<io::detail::ResourceState> resource,
                       std::span<iovec> vectors)
      : resource_{std::move(resource)},
        message_{[&] {
          msghdr message{};
          message.msg_iov = vectors.data();
          message.msg_iovlen = static_cast<decltype(message.msg_iovlen)>(vectors.size());
          return message;
        }()},
        operation_{io::recvmsg(resource_, &message_, 0)} {
    operation_.empty_success();
    message_.msg_iov = vectors.data();
    message_.msg_iovlen = static_cast<decltype(msghdr{}.msg_iovlen)>(vectors.size());
  }

  /** @brief 禁止复制此对象。 */
  BorrowedVectoredRead(const BorrowedVectoredRead&) = delete;

  /** @brief 接管源对象的状态和资源租约。 */
  BorrowedVectoredRead(BorrowedVectoredRead&& other) noexcept
      : AwaiterOptions<BorrowedVectoredRead>{std::move(other)},
        resource_{std::move(other.resource_)},
        message_{other.message_},
        operation_{io::recvmsg(resource_, &message_, 0)} {
    operation_.empty_success();
  }

  /** @brief 检查等待是否已经满足；返回 true 时编译器跳过挂起登记。 */
  auto await_ready() noexcept { return operation_.await_ready(); }

  /** @brief 登记恢复目标，按等待协议交接挂起与完成责任。 */
  template <class Promise>
  auto await_suspend(std::coroutine_handle<Promise> continuation) {
    this->configure(operation_);
    return operation_.await_suspend(continuation);
  }

  /** @brief 完成交接后领取结果，并按接口约定传播失败或取消。 */
  auto await_resume() noexcept { return operation_.await_resume(); }

 private:
  std::shared_ptr<io::detail::ResourceState>
      resource_;     /**< 共享资源控制块的租约，在挂起期间保持句柄身份及所属 I/O 域不变。 */
  msghdr message_{}; /**< 稳定保存的消息描述及缓冲区引用，安全完成前不得迁移。 */
  decltype(io::recvmsg(
      std::declval<std::shared_ptr<io::detail::ResourceState>>(),
      nullptr,
      0)) operation_; /**< 地址固定的底层异步操作，由包装器负责启动、等待和交付结果。 */
};

/**  @brief TCP/Unix stream 读方向接口，空 buffer 成功但不表示 EOF。 */
template <class T>
class ImplStreamRead {
 public:
  /** @brief 读取一段字节，非空缓冲区返回零表示 EOF。 */
  auto read(std::span<char> buffer) const noexcept {
    auto operation =
        io::recv(static_cast<const T*>(this)->resource(), buffer.data(), buffer.size(), 0);
    operation.empty_success();
    return operation;
  }

  /** @brief 读取一段字节，非空缓冲区返回零表示 EOF。 */
  auto read(io::BorrowedBuffer buffer) const noexcept { return read(buffer.bytes_); }

  /** @brief 读取一段字节，非空缓冲区返回零表示 EOF。 */
  auto read(io::IoBuffer buffer) const -> Task<Expected<io::io_transfer_t>> {
    return read_buffer_owned(static_cast<const T*>(this)->resource(), std::move(buffer));
  }

  /** @brief 查看当前可读数据，不从接收队列移除。 */
  auto peek(std::span<char> buffer) const noexcept {
    auto operation =
        io::recv(static_cast<const T*>(this)->resource(), buffer.data(), buffer.size(), MSG_PEEK);
    operation.empty_success();
    return operation;
  }

  /** @brief 发起分散读取，缓冲区描述及负载在完成前均须有效。 */
  auto read_vectored(std::span<iovec> vectors) const noexcept {
    return BorrowedVectoredRead{static_cast<const T*>(this)->resource(), vectors};
  }

  /** @brief 发起分散读取，缓冲区描述及负载在完成前均须有效。 */
  template <class... Buffers>
    requires(sizeof...(Buffers) > 0
             && (requires(Buffers& buffer) { std::span<char>{buffer}; } && ...))
  auto read_vectored(Buffers&&... buffers) const noexcept {
    return VectoredRead<sizeof...(Buffers)>{static_cast<const T*>(this)->resource(),
                                            std::forward<Buffers>(buffers)...};
  }

  /** @brief 提交多个缓冲区的分散读取。 */
  template <class... Buffers>
  auto read_v(Buffers&&... buffers) const noexcept {
    return read_vectored(std::forward<Buffers>(buffers)...);
  }

  /**  @brief 同步尝试读取；would_block 返回 EAGAIN，不覆盖现有异步 waiter。 */
  [[nodiscard]] auto try_read(std::span<char> buffer) const -> Expected<std::size_t> {
    return try_read_flags(buffer, 0);
  }

  /** @brief 即时查看可读数据，不从接收队列移除。 */
  [[nodiscard]] auto try_peek(std::span<char> buffer) const -> Expected<std::size_t> {
    return try_read_flags(buffer, MSG_PEEK);
  }

  /** @brief 即时尝试分散读取，返回实际完成字节数。 */
  [[nodiscard]] auto try_read_vectored(std::span<iovec> vectors) const -> Expected<std::size_t> {
    auto* object = static_cast<const T*>(this);
    return io::detail::with_resource(
        object->resource(), io::Interest::READABLE, [&]() -> Expected<std::size_t> {
          if (vectors.size() > IOV_MAX)
            return std::unexpected{make_error(EINVAL)};
          const auto result =
              socket_readv(object->fd(), vectors.data(), static_cast<int>(vectors.size()));
          if (result < 0)
            return std::unexpected{socket_error()};
          return static_cast<std::size_t>(result);
        });
  }

  /**
   *  @brief 精确读满；中途 EOF 返回 UnexpectedEOF，已经消费的数据保留在
   * buffer。
   */
  Task<Expected<void>> read_exact(std::span<char> buffer) const {
    return read_exact_impl(static_cast<const T*>(this)->resource(), buffer);
  }

  /** @brief 分配拥有型字节缓冲区并读取数据。 */
  Task<Expected<void>> read_bytes(std::span<char> buffer) const { return read_exact(buffer); }

  /**  @brief 读取到拥有型 buffer，返回实际读取的初始化字节。 */
  Task<Expected<std::vector<char>>> read_owned(std::size_t capacity) const {
    return read_vector_owned(static_cast<const T*>(this)->resource(), capacity);
  }

  /**  @brief 向 vector 尾部追加一次读取，所有提交范围先初始化。 */
  Task<Expected<std::size_t>> read_buf(std::vector<char>& buffer, std::size_t count = 8192) const {
    return read_vector_append(static_cast<const T*>(this)->resource(), buffer, count);
  }

  /** @brief 读取到可初始化缓冲区并推进已填充区域。 */
  auto read_buf(io::ReadBuf& buffer) const -> Task<Expected<std::size_t>> {
    return read_initialized(static_cast<const T*>(this)->resource(), buffer);
  }

  /** @brief 即时读取到可初始化缓冲区并推进实际进度。 */
  [[nodiscard]] auto try_read_buf(io::ReadBuf& buffer) const -> Expected<std::size_t> {
    auto result = try_read(buffer.unfilled());
    if (result)
      buffer.advance(*result);
    return result;
  }

  /** @brief 即时读取到可初始化缓冲区并推进实际进度。 */
  [[nodiscard]] auto try_read_buf(std::vector<char>& buffer, std::size_t count = 8192) const
      -> Expected<std::size_t> {
    const auto original = buffer.size();
    if (count > buffer.max_size() - original)
      return std::unexpected{make_error(EOVERFLOW)};
    buffer.resize(original + count);
    auto result = try_read(std::span<char>{buffer}.subspan(original));
    buffer.resize(original + (result ? *result : 0));
    return result;
  }

 private:
  /**
   *  @brief 非成员协程拥有 resource 快照；首次恢复前移动包装对象也不会解引用旧
   * this。
   */
  static Task<Expected<std::vector<char>>> read_vector_owned(
      std::shared_ptr<io::detail::ResourceState> resource, std::size_t capacity) {
    std::vector<char> buffer(capacity);
    auto operation = io::recv(std::move(resource), buffer.data(), buffer.size(), 0);
    operation.empty_success();
    auto result = co_await operation;
    if (!result)
      co_return std::unexpected{result.error()};
    buffer.resize(*result);
    co_return buffer;
  }

  /** @brief 扩展 vector 的已初始化区域并追加读取结果。 */
  static Task<Expected<std::size_t>> read_vector_append(
      std::shared_ptr<io::detail::ResourceState> resource,
      std::vector<char>& buffer,
      std::size_t count) {
    const auto original = buffer.size();
    if (count > buffer.max_size() - original)
      co_return std::unexpected{make_error(EOVERFLOW)};
    buffer.resize(original + count);
    const auto writable = std::span<char>{buffer}.subspan(original);
    auto operation = io::recv(std::move(resource), writable.data(), writable.size(), 0);
    operation.empty_success();
    auto result = co_await operation;
    buffer.resize(original + (result ? *result : 0));
    co_return result;
  }

  /** @brief 向已初始化尾部读取并更新已填充长度。 */
  static Task<Expected<std::size_t>> read_initialized(
      std::shared_ptr<io::detail::ResourceState> resource, io::ReadBuf& buffer) {
    const auto writable = buffer.unfilled();
    auto operation = io::recv(std::move(resource), writable.data(), writable.size(), 0);
    operation.empty_success();
    auto result = co_await operation;
    if (result)
      buffer.advance(*result);
    co_return result;
  }

  /** @brief 持有缓冲区所有权直至读取完成。 */
  static Task<Expected<io::io_transfer_t>> read_buffer_owned(
      std::shared_ptr<io::detail::ResourceState> resource, io::IoBuffer buffer) {
    auto operation = io::recv(std::move(resource), buffer.data(), buffer.capacity(), 0);
    operation.empty_success();
    auto result = co_await operation;
    if (!result)
      co_return std::unexpected{result.error()};
    buffer.set_size(*result);
    co_return io::io_transfer_t{std::move(buffer), *result};
  }

  /** @brief 循环读取直至填满缓冲区，失败时保存已完成字节数。 */
  static Task<Expected<void>> read_exact_impl(std::shared_ptr<io::detail::ResourceState> resource,
                                              std::span<char> buffer) {
    if (buffer.empty())
      co_return Expected<void>{};
    char owner_identity{};

    if (!resource)
      co_return std::unexpected{make_error(EBADF)};
    io::detail::BorrowedDirectionLease reservation{
        *resource, io::Interest::READABLE, &owner_identity};
    std::size_t transferred{};
    bool first_operation = true;
    while (!buffer.empty()) {
      {
        auto operation = io::recv(resource, buffer.data(), buffer.size(), 0);
        if (first_operation) {
          operation.establish_reservation(&owner_identity);
          first_operation = false;
        } else {
          operation.reservation(&owner_identity);
        }
        operation.empty_success();
        auto result = co_await operation;

        if (!result)
          co_return std::unexpected{
              result.error().with_progress(transferred + result.error().progress())};
        if (*result == 0)
          co_return std::unexpected{
              ::faio::Error{::faio::Error::UNEXPECTED_EOF, transferred, ErrorDomain::FAIO}};
        transferred += *result;
        buffer = buffer.subspan(*result);
      }

      co_await this_coro::yield_if_needed();
    }
    co_return Expected<void>{};
  }

  /** @brief 使用指定原生标志即时尝试读取。 */
  [[nodiscard]] auto try_read_flags(std::span<char> buffer, int flags) const
      -> Expected<std::size_t> {
    auto* object = static_cast<const T*>(this);
    return io::detail::with_resource(
        object->resource(), io::Interest::READABLE, [&]() -> Expected<std::size_t> {
          if (buffer.empty())
            return std::size_t{0};
          decltype(socket_recv(0, nullptr, 0, 0)) result{};
          for (int attempt = 0; attempt < 8; ++attempt) {
            result = socket_recv(object->fd(), buffer.data(), buffer.size(), flags);
            if (result >= 0 || !socket_interrupted(socket_error()))
              break;
          }
          if (result < 0)
            return std::unexpected{socket_error()};
          return static_cast<std::size_t>(result);
        });
  }
};
}  // namespace faio::net::detail
#endif
