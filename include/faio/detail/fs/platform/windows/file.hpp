#pragma once
#include "faio/detail/io/traits/reserved_transfer.hpp"
/**
 * @file faio/detail/fs/platform/windows/file.hpp
 * @brief Windows IOCP 文件读写，以及租约和关闭协议。
 */
#include "faio/detail/blocking/call.hpp"
#include "faio/detail/fs/core/cleanup_scope.hpp"
#include "faio/detail/fs/provider/file_request.hpp"
#include "faio/detail/fs/core/file_lease.hpp"
#include "faio/detail/fs/core/seek_from.hpp"
#include "faio/detail/fs/platform/windows/open_options.hpp"
#include "faio/detail/io/awaiter/native_file.hpp"
#include "faio/detail/io/base/buffer.hpp"
#include "faio/detail/sync/mutex.hpp"
#include <atomic>
#include <climits>
#include <memory>
#include <mutex>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace faio::fs {
namespace detail {
/** @brief 检查字节偏移是否位于平台可表示范围。 */
inline bool valid_offset(std::uint64_t value) noexcept {
  return value <= static_cast<std::uint64_t>(INT64_MAX);
}

/**
 *  @brief 原生操作码不可用时使用的有界回退调用，通过事件句柄低位阻止产生孤立的 IOCP 完成包。
 * @details 该调用仅在独立的文件服务线程上执行。已开始的操作即使收到取消，也须等待
 *          GetOverlappedResult 实际完成，再由外层 execute 桥接逻辑仲裁取消与字节进度。
 */
inline Expected<std::size_t> blocking_transfer(
    HANDLE handle, void* buffer, std::size_t length, std::uint64_t offset, bool write) noexcept {
  io::windows::OwnedFileHandle event{::CreateEventW(nullptr, TRUE, FALSE, nullptr)};
  if (!event)
    return std::unexpected{io::windows::make_windows_error(::GetLastError())};
  OVERLAPPED operation{};
  operation.Offset = static_cast<DWORD>(offset);
  operation.OffsetHigh = static_cast<DWORD>(offset >> 32);
  operation.hEvent = reinterpret_cast<HANDLE>(reinterpret_cast<std::uintptr_t>(event.get()) | 1);
  DWORD count = 0;
  const BOOL completed =
      write ? ::WriteFile(handle, buffer, static_cast<DWORD>(length), &count, &operation)
            : ::ReadFile(handle, buffer, static_cast<DWORD>(length), &count, &operation);
  if (!completed) {
    const DWORD error = ::GetLastError();
    if (!write && error == ERROR_HANDLE_EOF)
      return std::size_t{0};
    if (error != ERROR_IO_PENDING)
      return std::unexpected{io::windows::make_windows_error(error)};
    if (!::GetOverlappedResult(handle, &operation, &count, TRUE)) {
      const DWORD final_error = ::GetLastError();
      if (!write && final_error == ERROR_HANDLE_EOF)
        return std::size_t{0};
      return std::unexpected{io::windows::make_windows_error(final_error, count)};
    }
  }
  return static_cast<std::size_t>(count);
}

/**  @brief 持有单次读写的参数，IOCP 与服务回退路径共用同一份描述。 */
template <bool Writing>
class file_block_operation {
 public:
  std::shared_ptr<FileState>
      state_; /**< 共享持有操作状态，保证其在异步执行和领取结果期间地址不变。 */
  std::span<std::conditional_t<Writing, const char, char>>
      buffer_;           /**< 本次操作借用的数据区，操作安全完成前调用方须保持有效。 */
  std::uint64_t offset_; /**< 本次文件操作的字节偏移，定位基准由对应接口约定。 */
  bool append_{};        /**< 是否采用追加写入语义，区别于指定偏移写入。 */

  /** @brief 生成当前读写的 IOCP 参数，文件租约保护句柄。 */
  auto native_parameters() && {
    io::detail::TypedRequest<Writing ? io::detail::OperationKind::WRITE
                                     : io::detail::OperationKind::READ>
        request;
    request.fd_ = reinterpret_cast<std::intptr_t>(state_->descriptor_.load());
    request.native_kind_ = io::detail::NativeHandleKind::WINDOWS_HANDLE;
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
    return blocking_transfer(state_->descriptor_.load(),
                             const_cast<char*>(buffer_.data()),
                             std::min(buffer_.size(), static_cast<std::size_t>(INT_MAX)),
                             append_ ? UINT64_MAX : offset_,
                             Writing);
  }
};

/**  @brief 直接 awaiter 保留参数校验和零长度行为，不创建单块转发协程帧。 */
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
                       std::span<char> bytes,
                       std::uint64_t offset) {
  return transfer_block<false>(std::move(state), bytes, offset);
}

/** @brief 通过文件请求写入一个有界数据块。 */
inline auto write_block(std::shared_ptr<FileState> state,
                        std::span<const char> bytes,
                        std::uint64_t offset,
                        bool append) {
  return transfer_block<true>(std::move(state), bytes, offset, append);
}

/** @brief 以下组合算法在逻辑游标、进度和取消方面遵循与 Unix 接口相同的约定。 */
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
 * @brief 组合读写全程持有游标租约，将数据按每块至多 64 KiB 单独提交到文件 provider。
 * @details 成员函数返回时已复制 state，惰性 task 不借用 this，因此移动或析构 File 不会使其失效。
 * 共享同一游标的 clone、seek 和普通读写须等待整个组合操作结束；取消错误仍保留已完成的字节数。
 */
template <bool Writing>
inline Task<Expected<std::size_t>> transfer_exact(
    std::shared_ptr<FileState> state,
    std::span<std::conditional_t<Writing, const char, char>> buffer) {
  auto lease = FileLease::acquire(state, Writing);
  if (!lease)
    co_return std::unexpected{lease.error()};
  std::size_t total = 0;
  try {
    auto guard = co_await state->cursor_->lane_.scoped_lock();
    while (total < buffer.size()) {
      auto block = buffer.subspan(total, std::min<std::size_t>(65536, buffer.size() - total));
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
    co_return total;
  } catch (const OperationCancelled&) {
    co_return std::unexpected{::faio::Error{ECANCELED, total}};
  }
}

/** @brief 循环完成文件写入，失败时保存传输进度。 */
inline Task<Expected<void>> write_all_file(std::shared_ptr<FileState> state,
                                           std::span<const char> buffer) {
  auto result = co_await transfer_exact<true>(std::move(state), buffer);
  if (!result)
    co_return std::unexpected{result.error()};
  co_return Expected<void>{};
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

/**  @brief 由文件租约保护的同步控制操作，仅在有界文件服务中执行。 */
template <class F>
auto file_request(std::shared_ptr<FileState> state, F function) -> Task<Expected<
    typename blocking::detail::unwrap_expected_t<std::invoke_result_t<F&, HANDLE>>::type>> {
  auto lease = FileLease::acquire(state);
  if (!lease)
    co_return std::unexpected{lease.error()};
  co_return co_await blocking::call(state->context_,
                                    [state, function = std::move(function)]() mutable {
                                      return std::invoke(function, state->descriptor_.load());
                                    });
}

/**  @brief 仅改变逻辑游标；seek(end) 查询已打开句柄长度，不重新解析路径。 */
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
      auto length = co_await blocking::call(state->context_, [state]() -> Expected<std::uint64_t> {
        LARGE_INTEGER size{};
        if (!::GetFileSizeEx(state->descriptor_.load(), &size))
          return std::unexpected{io::windows::make_windows_error(::GetLastError())};
        return static_cast<std::uint64_t>(size.QuadPart);
      });
      if (!length)
        co_return std::unexpected{length.error()};
      base = *length;
    }
    const std::uint64_t magnitude = from.offset_ < 0
                                        ? static_cast<std::uint64_t>(-(from.offset_ + 1)) + 1
                                        : static_cast<std::uint64_t>(from.offset_);
    if ((from.offset_ < 0 && magnitude > base)
        || (from.offset_ >= 0
            && (base > INT64_MAX || magnitude > static_cast<std::uint64_t>(INT64_MAX) - base)))
      co_return std::unexpected{make_error(EINVAL)};
    state->cursor_->position_ = from.offset_ < 0 ? base - magnitude : base + magnitude;
    co_return state->cursor_->position_;
  } catch (const OperationCancelled&) {
    co_return std::unexpected{make_error(ECANCELED)};
  }
}

/** @brief 异步查询打开文件的原生属性。 */
template <class F>
auto file_stat(std::shared_ptr<FileState> state, F projection) {
  return file_request(std::move(state),
                      [projection = std::move(projection)](HANDLE handle) mutable
                          -> Expected<std::invoke_result_t<F&, const FileMetadata&>> {
                        auto attributes = metadata_handle(handle);
                        if (!attributes)
                          return std::unexpected{attributes.error()};
                        return std::invoke(projection, *attributes);
                      });
}

/**  @brief FileEndOfFileInfo 改变长度，不改变共享内核游标。 */
inline Task<Expected<void>> truncate_file(std::shared_ptr<FileState> state, std::uint64_t length) {
  if (!valid_offset(length))
    co_return std::unexpected{make_error(EOVERFLOW)};
  auto lease = FileLease::acquire(state, true);
  if (!lease)
    co_return std::unexpected{lease.error()};
  co_return co_await blocking::call(state->context_, [state, length]() -> Expected<void> {
    FILE_END_OF_FILE_INFO end{};
    end.EndOfFile.QuadPart = static_cast<LONGLONG>(length);
    if (!::SetFileInformationByHandle(
            state->descriptor_.load(), FileEndOfFileInfo, &end, sizeof(end)))
      return std::unexpected{io::windows::make_windows_error(::GetLastError())};
    return {};
  });
}

/**  @brief 写屏障保存已有写租约；持久化时在辅助服务中调用 FlushFileBuffers。 */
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
  for (const auto& operation : writes)
    co_await operation->completion_.wait();
  if (flush_only)
    co_return Expected<void>{};
  (void)data_only;
  co_return co_await blocking::call(state->context_, [state]() -> Expected<void> {
    if (!::FlushFileBuffers(state->descriptor_.load()))
      return std::unexpected{io::windows::make_windows_error(::GetLastError())};
    return {};
  });
}

/**  @brief 拒绝新请求，等待全部已有租约结束后关闭一次；并发 close 等待同一结果。 */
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
 *  @brief Windows 文件拥有者；磁盘读写直接提交 IOCP，控制/路径操作使用隔离服务。
 * @details 普通 read/write/seek 共享逻辑游标；read_at/write_at 可并行。
 *          创建并返回的 task 已持有状态；移动或析构原 File 不影响已开始操作。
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

  /**  @brief 在有界文件服务中执行 CreateFileW，直接交付持有句柄的 File，避免取消时丢失 HANDLE。 */
  static Task<Expected<File>> open(io::IoContext context, Path filename, OpenOptions options) {
    auto access = options.flags();
    if (!access)
      co_return std::unexpected{access.error()};
    detail::CleanupScope cleanup{context};
    if (!cleanup)
      co_return std::unexpected{make_error(ECANCELED)};
    co_return co_await blocking::call(
        context,
        [context, filename = std::move(filename), options, access = static_cast<DWORD>(*access)]()
            -> Expected<File> {
          auto state = std::make_shared<detail::FileState>(
              context, INVALID_HANDLE_VALUE, options.append_enabled(), access);
          state->close_record_ =
              io::detail::reserve_file_close(context, io::detail::NativeHandleKind::WINDOWS_HANDLE);
          auto name = detail::native_path(filename);
          if (!name)
            return std::unexpected{name.error()};
          const HANDLE handle =
              ::CreateFileW(name->c_str(),
                            access,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr,
                            options.disposition(),
                            FILE_FLAG_OVERLAPPED
                                | (options.permissions().readonly() ? FILE_ATTRIBUTE_READONLY
                                                                    : FILE_ATTRIBUTE_NORMAL),
                            nullptr);
          if (!detail::valid_handle(handle))
            return std::unexpected{io::windows::make_windows_error(::GetLastError())};
          state->descriptor_.store(handle);
          const auto attributes = detail::metadata_handle(handle);
          if (!attributes)
            return std::unexpected{attributes.error()};
          if (!attributes->is_file())
            return std::unexpected{make_error(EISDIR)};
          detail::register_file_shutdown(state);
          return File{std::move(state)};
        });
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

  /**
   *  @brief 按共享逻辑游标读取，EOF 返回零，短读取返回实际字节数。
   * @param bytes 借用的输出缓冲区，须在整个等待和取消排空期间保持有效。
   * @return 已构造的任务拥有 File 状态，调用者可随后移动 File。
   */
  auto read(std::span<char> bytes) { return detail::read_file(state_, bytes, std::nullopt); }

  /** @brief 读取文件字节；缓冲区非空时，返回零表示 EOF。 */
  auto read(io::BorrowedBuffer bytes) { return read(bytes.bytes_); }

  /**
   *  @brief 按共享游标写入，追加文件由内核原子选择文件末尾。
   * @param bytes 借用的输入缓冲区，在 OVERLAPPED 操作实际结束前不得修改或释放。
   */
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

  /**  @brief 按指定位置读取，不占用逻辑游标，可与其他指定位置的请求并行。 */
  auto read_at(std::span<char> bytes, std::uint64_t offset) {
    return detail::read_file(state_, bytes, offset);
  }

  /**  @brief 按指定位置写入，不改变游标；append 文件拒绝此类写入，避免语义冲突。 */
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

  /**  @brief 串行修改逻辑游标位置；位置为负或超出 INT64_MAX 时返回错误。 */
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

  /**  @brief 查询所持句柄的属性快照，无需重新解析可能被重命名或替换的路径。 */
  auto metadata() {
    return detail::file_stat(state_, [](const FileMetadata& attributes) { return attributes; });
  }

  /** @brief 异步查询打开文件的权限。 */
  auto permissions() {
    return detail::file_stat(
        state_, [](const FileMetadata& attributes) { return attributes.permissions(); });
  }

  /**  @brief 原生 FileEndOfFileInfo 改变长度；不改动 faio 逻辑游标。 */
  auto set_len(std::uint64_t size) { return detail::truncate_file(state_, size); }

  /**  @brief 修改 Windows 只读属性，不改写 ACL 或其它属性。 */
  auto set_permissions(::faio::fs::Permissions permissions) {
    return detail::file_request(state_, [permissions](HANDLE handle) {
      io::windows::OwnedFileHandle control{
          ::ReOpenFile(handle,
                       FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       FILE_FLAG_OVERLAPPED)};
      if (!control)
        return Expected<void>{std::unexpected{io::windows::make_windows_error(::GetLastError())}};
      return detail::set_handle_permissions(control.get(), permissions);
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

  /**
   *  @brief 通过 ReOpenFile 克隆文件句柄，并共享 faio 逻辑游标。
   * @details ReOpenFile 使用原文件对象身份，无需重新解析可能已替换的路径。
   *          新 FILE_OBJECT 可独立关联 IOCP；DuplicateHandle 共用已关联对象，
   *          不能再次 CreateIoCompletionPort。关闭一个克隆不影响其它 HANDLE。
   */
  auto try_clone() {
    auto state = state_;
    return detail::file_request(state, [state](HANDLE original) -> Expected<File> {
      detail::CleanupScope cleanup{state->context_};
      if (!cleanup)
        return std::unexpected{make_error(ECANCELED)};
      auto clone = std::make_shared<detail::FileState>(
          state->context_, INVALID_HANDLE_VALUE, state->append_, state->access_);
      clone->close_record_ = io::detail::reserve_file_close(
          state->context_, io::detail::NativeHandleKind::WINDOWS_HANDLE);
      clone->cursor_ = state->cursor_;
      HANDLE duplicate = ::ReOpenFile(original,
                                      state->access_,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      FILE_FLAG_OVERLAPPED);
      if (!detail::valid_handle(duplicate))
        return std::unexpected{io::windows::make_windows_error(::GetLastError())};
      clone->descriptor_.store(duplicate);
      detail::register_file_shutdown(clone);
      return File{std::move(clone)};
    });
  }

  /** @brief 读取原生句柄值，不在此接口转移关闭责任。 */
  [[nodiscard]] HANDLE native_handle() const noexcept {
    return state_ ? state_->descriptor_.load() : INVALID_HANDLE_VALUE;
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

#include "faio/detail/fs/platform/windows/vectored.hpp"
