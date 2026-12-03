/**
 * @file faio/detail/fs/platform/unix/file.hpp
 * @brief 异步文件对象。
 */
#pragma once
#include "faio/detail/io/traits/reserved_transfer.hpp"

#include "faio/detail/blocking/call.hpp"
#include "faio/detail/fs/core/cleanup_scope.hpp"
#include "faio/detail/fs/core/file_lease.hpp"
#include "faio/detail/fs/core/seek_from.hpp"
#if defined(__linux__)
#include "faio/detail/fs/platform/linux/native_metadata.hpp"
#endif
#include "faio/detail/fs/open_options.hpp"
#include "faio/detail/fs/platform/unix/sync.hpp"
#include "faio/detail/fs/provider/file_request.hpp"
#include "faio/detail/fs/provider/unix_file_service.hpp"
#include "faio/detail/io/base/buffer.hpp"
#include "faio/detail/sync/mutex.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <limits>
#include <memory>
#include <mutex>
#include <sys/uio.h>
#include <unistd.h>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace faio::fs {
namespace detail {
/** @brief 检查字节偏移是否位于平台可表示范围。 */
inline bool valid_offset(std::uint64_t offset) noexcept {
  return offset <= static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
}

/** @brief 在给定字节偏移读取，不修改逻辑游标。 */
inline Expected<std::size_t> positional_read(int fd,
                                             std::span<char> buffer,
                                             std::uint64_t offset) noexcept {
  if (!valid_offset(offset))
    return std::unexpected{make_error(EOVERFLOW)};
  if (buffer.empty())
    return 0;
  ssize_t result;
  do {
    result = ::pread(fd,
                     buffer.data(),
                     std::min(buffer.size(), static_cast<std::size_t>(SSIZE_MAX)),
                     static_cast<off_t>(offset));
  } while (result < 0 && errno == EINTR);
  if (result < 0)
    return std::unexpected{make_error(errno)};
  return static_cast<std::size_t>(result);
}

/** @brief 在给定字节偏移写入，不修改逻辑游标。 */
inline Expected<std::size_t> positional_write(int fd,
                                              std::span<const char> buffer,
                                              std::uint64_t offset,
                                              bool append) noexcept {
  if (!valid_offset(offset))
    return std::unexpected{make_error(EOVERFLOW)};
  if (buffer.empty())
    return 0;
  ssize_t result;
  do {
    result = append ? ::write(fd,
                              buffer.data(),
                              std::min(buffer.size(), static_cast<std::size_t>(SSIZE_MAX)))
                    : ::pwrite(fd,
                               buffer.data(),
                               std::min(buffer.size(), static_cast<std::size_t>(SSIZE_MAX)),
                               static_cast<off_t>(offset));
  } while (result < 0 && errno == EINTR);
  if (result < 0)
    return std::unexpected{make_error(errno)};
  return static_cast<std::size_t>(result);
}

/**  @brief 原生请求与服务调用共用一份单块读写参数，只构造选中的分支。 */
template <bool Writing>
class file_block_operation {
 public:
  std::shared_ptr<FileState>
      state_; /**< 共享持有操作状态，保证其在异步执行和领取结果期间地址不变。 */
  std::span<std::conditional_t<Writing, const char, char>>
      buffer_;           /**< 本次操作借用的数据区，操作安全完成前调用方须保持有效。 */
  std::uint64_t offset_; /**< 本次文件操作的字节偏移，定位基准由对应接口约定。 */
  bool append_{};        /**< 是否采用追加写入语义，区别于指定偏移写入。 */

  /** @brief 为当前读写生成具体原生参数，缓冲区由文件租约保护。 */
  auto native_parameters() && {
    io::detail::TypedRequest<Writing ? io::detail::OperationKind::WRITE
                                     : io::detail::OperationKind::READ>
        request;
    request.fd_ = state_->descriptor_.load();
    if constexpr (Writing)
      request.const_buffer_ = buffer_.data();
    else
      request.buffer_ = buffer_.data();
    request.length_ = std::min(buffer_.size(), static_cast<std::size_t>(INT_MAX));
    request.offset_ = append_ ? UINT64_MAX : offset_;
    return request;
  }

  /** @brief 执行当前文件请求的同步回退调用。 */
  Expected<std::size_t> operator()() const noexcept {
    if constexpr (Writing)
      return positional_write(state_->descriptor_, buffer_, offset_, append_);
    else
      return positional_read(state_->descriptor_, buffer_, offset_);
  }
};

/**  @brief 单块操作的直接等待器，保留参数校验，结果转换无需分配子协程帧。 */
template <bool Writing>
inline auto transfer_block(std::shared_ptr<FileState> state,
                           std::span<std::conditional_t<Writing, const char, char>> buffer,
                           std::uint64_t offset,
                           bool append = false) {
  using ResultType = FileByteAwaiter<file_block_operation<Writing>>;
  if (!valid_offset(offset))
    return ResultType{std::unexpected{make_error(EOVERFLOW)}};
  if (buffer.empty())
    return ResultType{std::size_t{0}};
  auto context = state->context_;
  return ResultType{std::move(context),
                    file_block_operation<Writing>{std::move(state), buffer, offset, append}};
}

/** @brief 通过文件请求读取一个有界数据块。 */
inline auto read_block(std::shared_ptr<FileState> state,
                       std::span<char> buffer,
                       std::uint64_t offset) {
  return transfer_block<false>(std::move(state), buffer, offset);
}

/**  @brief append 使用流式 offset，保留内核通过 O_APPEND 提供的原子追加语义。 */
inline auto write_block(std::shared_ptr<FileState> state,
                        std::span<const char> buffer,
                        std::uint64_t offset,
                        bool append) {
  return transfer_block<true>(std::move(state), buffer, offset, append);
}

/** @brief 读取文件字节，按需串行推进逻辑游标。 */
inline Task<Expected<std::size_t>> read_file(std::shared_ptr<FileState> state,
                                             std::span<char> buffer,
                                             std::optional<std::uint64_t> offset) {
  auto lease = FileLease::acquire(state);
  if (!lease)
    co_return std::unexpected{lease.error()};
  if (offset)
    co_return co_await read_block(state, buffer, *offset);
  try {
    auto guard = co_await state->cursor_->lane_.scoped_lock();
    auto result = co_await read_block(state, buffer, state->cursor_->position_);
    if (result)
      state->cursor_->position_ += *result;
    else
      state->cursor_->position_ += result.error().progress();
    co_return result;
  } catch (const OperationCancelled&) {
    co_return std::unexpected{make_error(ECANCELED)};
  }
}

/** @brief 写入文件字节，按需串行推进逻辑游标。 */
inline Task<Expected<std::size_t>> write_file(std::shared_ptr<FileState> state,
                                              std::span<const char> buffer,
                                              std::optional<std::uint64_t> offset) {
  auto lease = FileLease::acquire(state, true);
  if (!lease)
    co_return std::unexpected{lease.error()};
  if (offset && state->append_)
    co_return std::unexpected{make_error(EINVAL)};
  if (offset)
    co_return co_await write_block(state, buffer, *offset, false);
  try {
    auto guard = co_await state->cursor_->lane_.scoped_lock();
    auto result = co_await write_block(state, buffer, state->cursor_->position_, state->append_);
    if (result)
      state->cursor_->position_ += *result;
    else
      state->cursor_->position_ += result.error().progress();
    co_return result;
  } catch (const OperationCancelled&) {
    co_return std::unexpected{make_error(ECANCELED)};
  }
}

/**
 * @brief 组合读写全程持有游标租约，将数据按每块至多 2 MiB 单独提交到文件 provider。
 * @details 成员函数返回时已复制 state，惰性 task 不借用 this，因此移动或析构 File 不会使其失效。
 * 共享同一游标的 clone、seek 和普通读写须等待整个组合操作结束；取消错误仍保留已完成的字节数。
 */
template <bool Writing>
inline Task<Expected<std::conditional_t<Writing, void, std::size_t>>> transfer_exact(
    std::shared_ptr<FileState> state,
    std::span<std::conditional_t<Writing, const char, char>> buffer) {
  auto lease = FileLease::acquire(state, Writing);
  if (!lease)
    co_return std::unexpected{lease.error()};
  std::size_t total = 0;
  try {
    auto guard = co_await state->cursor_->lane_.scoped_lock();
    while (total < buffer.size()) {
      constexpr std::size_t transfer_chunk_size = 2 * 1024 * 1024;
      auto block = buffer.subspan(total, std::min(transfer_chunk_size, buffer.size() - total));
      Expected<std::size_t> result;
      if constexpr (Writing)
        result = co_await write_block(state, block, state->cursor_->position_, state->append_);
      else
        result = co_await read_block(state, block, state->cursor_->position_);
      const auto progress = result ? *result : result.error().progress();
      state->cursor_->position_ += progress;
      if (!result)
        co_return std::unexpected{result.error().with_progress(total + progress)};
      if (!*result)
        co_return std::unexpected{::faio::Error{
            Writing ? ::faio::Error::WRITE_ZERO : ::faio::Error::UNEXPECTED_EOF, total}};
      total += *result;
      co_await this_coro::yield_if_needed();
    }
    if constexpr (Writing)
      co_return Expected<void>{};
    else
      co_return total;
  } catch (const OperationCancelled&) {
    co_return std::unexpected{::faio::Error{ECANCELED, total}};
  }
}

/** @brief 循环完成文件写入，失败时保存传输进度。 */
inline Task<Expected<void>> write_all_file(std::shared_ptr<FileState> state,
                                           std::span<const char> buffer) {
  return transfer_exact<true>(std::move(state), buffer);
}

/** @brief 持有文件缓冲区的所有权，直到读取完成。 */
inline Task<Expected<io::io_transfer_t>> read_owned(std::shared_ptr<FileState> state,
                                                    io::IoBuffer buffer,
                                                    std::optional<std::uint64_t> offset) {
  auto result = co_await read_file(std::move(state), buffer.writable_bytes(), offset);
  if (!result)
    co_return std::unexpected{result.error()};
  buffer.set_size(*result);
  co_return io::io_transfer_t{std::move(buffer), *result};
}

/** @brief 接管数据缓冲区，写入完成后返还其所有权和写入进度。 */
inline Task<Expected<io::io_transfer_t>> write_owned(std::shared_ptr<FileState> state,
                                                     io::IoBuffer buffer,
                                                     std::optional<std::uint64_t> offset) {
  auto result = co_await write_file(std::move(state), buffer.bytes(), offset);
  if (!result)
    co_return std::unexpected{result.error()};
  co_return io::io_transfer_t{std::move(buffer), *result};
}

/** @brief 构造原生或服务回退的文件操作请求。 */
template <class F>
auto file_request(std::shared_ptr<FileState> state, F function) -> Task<
    Expected<typename blocking::detail::unwrap_expected_t<std::invoke_result_t<F&, int>>::type>> {
  auto lease = FileLease::acquire(state);
  if (!lease)
    co_return std::unexpected{lease.error()};
  co_return co_await blocking::call(state->context_,
                                    [state, function = std::move(function)]() mutable {
                                      return std::invoke(function, state->descriptor_);
                                    });
}

/** @brief 验证定位结果并串行更新文件逻辑游标。 */
inline Task<Expected<std::uint64_t>> seek_file(std::shared_ptr<FileState> state, SeekFrom from) {
  auto lease = FileLease::acquire(state);
  if (!lease)
    co_return std::unexpected{lease.error()};
  try {
    auto guard = co_await state->cursor_->lane_.scoped_lock();
    std::uint64_t base = 0;
    if (from.base_ == SeekFrom::Origin::CURRENT)
      base = state->cursor_->position_;
    else if (from.base_ == SeekFrom::Origin::END) {
      auto attributes = co_await FileMetadataService{
          state->context_, state->descriptor_.load(), std::string{}, true, true};
      if (!attributes)
        co_return std::unexpected{attributes.error()};
      base = attributes->len();
    }
    const auto magnitude = from.offset_ < 0 ? static_cast<std::uint64_t>(-(from.offset_ + 1)) + 1
                                            : static_cast<std::uint64_t>(from.offset_);
    if ((from.offset_ < 0 && magnitude > base)
        || (from.offset_ >= 0
            && magnitude > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()) - base))
      co_return std::unexpected{make_error(EINVAL)};
    state->cursor_->position_ = from.offset_ < 0 ? base - magnitude : base + magnitude;
    co_return state->cursor_->position_;
  } catch (const OperationCancelled&) {
    co_return std::unexpected{make_error(ECANCELED)};
  }
}

/**
 *  @brief 在一个 File 租约内通过属性服务读取结果，再提取所需字段。
 * @param projection 在 CQE 或 fstat 完成后转换独立持有的属性，例如权限或完整快照。
 */
template <class F>
Task<Expected<std::invoke_result_t<F&, const FileMetadata&>>> file_stat(
    std::shared_ptr<FileState> state, F projection) {
  auto lease = FileLease::acquire(state);
  if (!lease)
    co_return std::unexpected{lease.error()};
  auto attributes = co_await FileMetadataService{
      state->context_, state->descriptor_.load(), std::string{}, true, true};
  if (!attributes)
    co_return std::unexpected{attributes.error()};
  co_return std::invoke(projection, *attributes);
}

/** @brief 同一份截断参数由文件服务移交给唯一选中的执行分支。 */
class TruncateFileOperation {
 public:
  std::shared_ptr<FileState> state_;
  std::uint64_t length_;

  auto native_parameters() && {
    io::detail::TypedRequest<io::detail::OperationKind::FTRUNCATE> request;
    request.fd_ = state_->descriptor_.load();
    request.offset_ = length_;
    return request;
  }

  Expected<void> operator()() const noexcept {
    if (::ftruncate(state_->descriptor_, static_cast<off_t>(length_)))
      return std::unexpected{make_error(errno)};
    return {};
  }
};

/** @brief 同步参数不提前建立未选择的原生请求。 */
class SyncFileOperation {
 public:
  std::shared_ptr<FileState> state_;
  bool data_only_;

  auto native_parameters() && {
    io::detail::TypedRequest<io::detail::OperationKind::FSYNC> request;
    request.fd_ = state_->descriptor_.load();
    request.flags_ = data_only_ ? 1 : 0;
    return request;
  }

  Expected<void> operator()() const noexcept {
    return sync_descriptor(state_->descriptor_, data_only_);
  }
};

/**  @brief 使用原生 FTRUNCATE 或有界回退调用，活跃写租约持续到操作实际完成。 */
inline Task<Expected<void>> truncate_file(std::shared_ptr<FileState> state, std::uint64_t length) {
  auto lease = FileLease::acquire(state, true);
  if (!lease)
    co_return std::unexpected{lease.error()};
  if (!valid_offset(length))
    co_return std::unexpected{make_error(EOVERFLOW)};
  auto result =
      co_await execute_file_request(state->context_, TruncateFileOperation{state, length});
  if (!result)
    co_return std::unexpected{result.error()};
  co_return Expected<void>{};
}

/** @brief 等待所需文件操作后同步文件数据或元数据。 */
inline Task<Expected<void>> sync_file(std::shared_ptr<FileState> state,
                                      bool data_only,
                                      bool flush_only = false) {
  auto lease = FileLease::acquire(state);
  if (!lease)
    co_return std::unexpected{lease.error()};
  ActiveFileOperations::SnapshotType writes;
  {
    std::lock_guard lock(state->mutex_);
    writes = state->active_.capture(true);
  }
  for (const auto& write : writes)
    co_await write->completion_.wait();
  if (flush_only)
    co_return Expected<void>{};
  auto synced = co_await execute_file_request(state->context_, SyncFileOperation{state, data_only});
  if (!synced)
    co_return std::unexpected{synced.error()};
  co_return Expected<void>{};
}

/** @brief 停止接纳文件操作并等待已接受请求安全完成。 */
inline Task<Expected<void>> close_file(std::shared_ptr<FileState> state) {
  if (!state)
    co_return Expected<void>{};
  {
    std::lock_guard lock(state->mutex_);
    if (!state->closing_) {
      state->closing_ = true;
      state->shutdown_pending_ = true;
      io::detail::retain_cleanup_wait(state->context_);
    }
  }
  finish_shutdown_file(state);
  co_await state->close_completion_.wait();
  if (state->close_error_)
    co_return std::unexpected{*state->close_error_};
  co_return Expected<void>{};
}

/** @brief 复制 iovec 描述表，数据缓冲区仍由调用方持有。 */
inline Expected<std::vector<iovec>> copy_vectors(std::span<const iovec> input);

/** @brief 执行文件的分散聚集读写并维护游标及操作租约。 */
inline Task<Expected<std::size_t>> vectored_file(std::shared_ptr<FileState> state,
                                                 Expected<std::vector<iovec>> vectors,
                                                 std::optional<std::uint64_t> offset,
                                                 bool write);
}  // namespace detail

/**
 *  @brief
 * 持有 POSIX 文件的异步对象；原生 Proactor 使用磁盘操作码，否则交由独立的文件服务执行。
 * @details 普通 read/write/seek 使用共享的逻辑游标。read_at/write_at 不改变
 * 逻辑游标，可以并行。移动对象不影响已开始的操作。析构异步清理，不隐式 fsync。
 */
class File {
 public:
  template <class Self>
    requires std::same_as<Self, File>
  friend auto reserved_transfer(io::detail::reserved_read_exact_t,
                                Self& file,
                                std::span<char> buffer) {
    return static_cast<File&>(file).read_exact(buffer);
  }

  template <class Self>
    requires std::same_as<Self, File>
  friend auto reserved_transfer(io::detail::reserved_write_all_t,
                                Self& file,
                                std::span<const char> buffer) {
    return static_cast<File&>(file).write_all(buffer);
  }

  /** @brief 构造未打开的空文件对象。 */
  File() = default;

  /** @brief 保存文件的共享状态与关闭责任。 */
  explicit File(std::shared_ptr<detail::FileState> state) noexcept : state_(std::move(state)) {}

  /** @brief 保存文件的共享状态与关闭责任。 */
  File(File&&) noexcept = default;

  /** @brief 转移文件资源和状态的所有权。 */
  File& operator=(File&&) noexcept = default;

  /** @brief 禁止复制此对象。 */
  File(const File&) = delete;

  /** @brief 禁止复制赋值。 */
  File& operator=(const File&) = delete;

  /** @brief 按打开选项异步打开文件，并关联 I/O 上下文。 */
  static Task<Expected<File>> open(io::IoContext context, Path filename, OpenOptions options) {
    auto flags = options.flags();
    if (!flags)
      co_return std::unexpected{flags.error()};
    detail::CleanupScope cleanup{context};
    if (!cleanup)
      co_return std::unexpected{make_error(ECANCELED)};
    try {
      auto state = std::make_shared<detail::FileState>(context, -1, options.append_enabled());
      auto opening =
          detail::open_file_descriptor(context,
                                       state,
                                       AT_FDCWD,
                                       std::move(filename),
                                       *flags,
                                       static_cast<mode_t>(options.permissions().bits()));
      auto opened = co_await opening;
      if (!opened)
        co_return std::unexpected{opened.error()};
      if (auto close_record = opening.take_result_cleanup())
        state->close_record_ = std::move(close_record);
      state->descriptor_.store(static_cast<int>(*opened));
      detail::register_file_shutdown(state);
      co_return File{std::move(state)};
    } catch (const std::bad_alloc&) {
      co_return std::unexpected{make_error(ENOMEM)};
    } catch (const std::system_error& error) {
      co_return std::unexpected{make_error(error.code().value())};
    }
  }

  /** @brief 按打开选项异步打开文件，并关联 I/O 上下文。 */
  static auto open(io::IoContext context, Path filename) {
    return open(std::move(context), std::move(filename), OpenOptions{}.read());
  }

  /** @brief 按打开选项异步打开文件，并关联 I/O 上下文。 */
  static auto open(Path filename, OpenOptions options = OpenOptions{}.read()) {
    return open(io::IoContext::current(), std::move(filename), options);
  }

  /** @brief 以可写、创建和截断模式打开文件。 */
  static auto create(io::IoContext context, Path filename) {
    return open(std::move(context), std::move(filename), OpenOptions{}.write().create().truncate());
  }

  /** @brief 以可写、创建和截断模式打开文件。 */
  static auto create(Path filename) {
    return create(io::IoContext::current(), std::move(filename));
  }

  /** @brief 读取文件字节；缓冲区非空时，返回零表示 EOF。 */
  auto read(std::span<char> bytes) { return detail::read_file(state_, bytes, std::nullopt); }

  /** @brief 读取文件字节；缓冲区非空时，返回零表示 EOF。 */
  auto read(io::BorrowedBuffer bytes) { return read(bytes.bytes_); }

  /** @brief 写入文件字节并返回本次实际写入数量。 */
  auto write(std::span<const char> bytes) {
    return detail::write_file(state_, bytes, std::nullopt);
  }

  /** @brief 写入文件字节并返回本次实际写入数量。 */
  auto write(io::BorrowedConstBuffer bytes) { return write(bytes.bytes_); }

  /** @brief 读取文件字节；缓冲区非空时，返回零表示 EOF。 */
  auto read(io::IoBuffer bytes) {
    return detail::read_owned(state_, std::move(bytes), std::nullopt);
  }

  /** @brief 写入文件字节并返回本次实际写入数量。 */
  auto write(io::IoBuffer bytes) {
    return detail::write_owned(state_, std::move(bytes), std::nullopt);
  }

  /** @brief 在给定字节偏移读取文件，不改变逻辑游标。 */
  auto read_at(std::span<char> bytes, std::uint64_t offset) {
    return detail::read_file(state_, bytes, offset);
  }

  /** @brief 在给定字节偏移写入文件，不改变逻辑游标。 */
  auto write_at(std::span<const char> bytes, std::uint64_t offset) {
    return detail::write_file(state_, bytes, offset);
  }

  /** @brief 在给定字节偏移读取文件，不改变逻辑游标。 */
  auto read_at(io::IoBuffer bytes, std::uint64_t offset) {
    return detail::read_owned(state_, std::move(bytes), offset);
  }

  /** @brief 在给定字节偏移写入文件，不改变逻辑游标。 */
  auto write_at(io::IoBuffer bytes, std::uint64_t offset) {
    return detail::write_owned(state_, std::move(bytes), offset);
  }

  /**  @brief 分散读取，将 iovec 数组复制到请求中；所指内存须在操作排空前保持有效。 */
  auto read_vectored(std::span<const iovec> vectors) {
    return detail::vectored_file(state_, detail::copy_vectors(vectors), {}, false);
  }

  /** @brief 发起聚集写入，按实际完成字节数解释短写。 */
  auto write_vectored(std::span<const iovec> vectors) {
    return detail::vectored_file(state_, detail::copy_vectors(vectors), {}, true);
  }

  /** @brief 在给定字节偏移散布读取，不改变逻辑游标。 */
  auto read_vectored_at(std::span<const iovec> vectors, std::uint64_t offset) {
    return detail::vectored_file(state_, detail::copy_vectors(vectors), offset, false);
  }

  /** @brief 在给定字节偏移聚集写入，不改变逻辑游标。 */
  auto write_vectored_at(std::span<const iovec> vectors, std::uint64_t offset) {
    return detail::vectored_file(state_, detail::copy_vectors(vectors), offset, true);
  }

  /** @brief 按给定定位基准与偏移更新文件逻辑游标。 */
  auto seek(SeekFrom from) { return detail::seek_file(state_, from); }

  /** @brief 按给定定位基准与偏移更新文件逻辑游标。 */
  auto seek(std::uint64_t offset) { return seek(SeekFrom::start(offset)); }

  /** @brief 读满缓冲区；提前遇到 EOF 或失败时，报告已读字节数。 */
  auto read_exact(std::span<char> bytes) -> Task<Expected<std::size_t>> {
    return detail::transfer_exact<false>(state_, bytes);
  }

  /** @brief 循环写入全部字节，失败时报告传输进度。 */
  auto write_all(std::span<const char> bytes) -> Task<Expected<void>> {
    return detail::write_all_file(state_, bytes);
  }

  /** @brief 取得文件或目录项的元数据快照。 */
  auto metadata() {
    return detail::file_stat(state_, [](const FileMetadata& attributes) { return attributes; });
  }

  /** @brief 异步查询打开文件的权限。 */
  auto permissions() {
    return detail::file_stat(
        state_, [](const FileMetadata& attributes) { return attributes.permissions(); });
  }

  /** @brief 设置文件字节长度，扩展或截断内容。 */
  auto set_len(std::uint64_t size) { return detail::truncate_file(state_, size); }

  /** @brief 设置目标文件的权限。 */
  auto set_permissions(::faio::fs::Permissions permissions) {
    return detail::file_request(state_, [permissions](int fd) -> Expected<void> {
      if (::fchmod(fd, static_cast<mode_t>(permissions.bits())))
        return std::unexpected{make_error(errno)};
      return {};
    });
  }

  /** @brief 等待已接受写操作并同步文件数据。 */
  auto sync_data() { return detail::sync_file(state_, true); }

  /** @brief 等待已接受写操作并同步文件数据和元数据。 */
  auto sync_all() { return detail::sync_file(state_, false); }

  /**  @brief 不借用用户缓冲区，等待此前的写入完成；flush 本身不保证持久化。 */
  auto flush() { return detail::sync_file(state_, false, true); }

  /** @brief 停止接纳文件操作，等待在途操作后关闭句柄。 */
  auto close() { return detail::close_file(state_); }

  /**  @brief 通过 dup 复制句柄，并共享 faio 逻辑游标；不保证操作系统游标相互独立。 */
  auto try_clone() {
    auto state = state_;
    return detail::file_request(state, [state](int fd) -> Expected<File> {
      detail::CleanupScope cleanup{state->context_};
      if (!cleanup)
        return std::unexpected{make_error(ECANCELED)};
      auto clone = std::make_shared<detail::FileState>(state->context_, -1, state->append_);
      clone->close_record_ = io::detail::reserve_file_close(
          state->context_, io::detail::NativeHandleKind::POSIX_DESCRIPTOR);
      clone->cursor_ = state->cursor_;
      const int duplicate = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
      if (duplicate < 0)
        return std::unexpected{make_error(errno)};
      clone->descriptor_.store(duplicate);
      detail::register_file_shutdown(clone);
      return File{std::move(clone)};
    });
  }

  /** @brief 读取原生句柄值，不在此接口转移关闭责任。 */
  [[nodiscard]] int native_handle() const noexcept {
    return state_ ? state_->descriptor_.load() : -1;
  }

  /** @brief 取得当前对象关联的 IO 上下文租约。 */
  [[nodiscard]] io::IoContext context() const {
    return state_ ? state_->context_ : io::IoContext{};
  }

 private:
  std::shared_ptr<detail::FileState>
      state_; /**< 共享持有操作状态，保证其在异步执行和领取结果期间地址不变。 */
};
}  // namespace faio::fs

#include "faio/detail/fs/provider/vectored.hpp"
