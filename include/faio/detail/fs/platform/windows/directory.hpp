#pragma once
/**
 * @file faio/detail/fs/platform/windows/directory.hpp
 * @brief Windows 有界目录迭代，以及取消和关闭租约。
 */
#include "faio/detail/fs/platform/windows/operations.hpp"
#include "faio/detail/fs/core/cleanup_scope.hpp"
#include "faio/detail/io/core/services.hpp"
#include <deque>

namespace faio::fs {
/**  @brief 独立持有 UTF-16 目录项；按需获取 metadata，无需预先查询整个目录的属性。 */
class DirEntry {
 public:
  /** @brief 保存目录项的名称、路径和文件类型。 */
  DirEntry(io::IoContext context, fs::Path filename, DWORD attributes)
      : context_(std::move(context)), path_(std::move(filename)), attributes_(attributes) {}

  /** @brief 返回对象保存的文件系统路径。 */
  fs::Path path() const { return path_; }

  /** @brief 返回目录项的末级文件名。 */
  fs::Path file_name() const { return path_.filename(); }

  /** @brief 取得文件或目录项的元数据快照。 */
  auto metadata() const { return fs::metadata(context_, path_); }

  /** @brief 返回文件或目录项的类型。 */
  auto file_type() const { return determine_type(context_, path_, attributes_); }

 private:
  /** @brief 从目录枚举信息提取文件类型。 */
  static Task<Expected<std::filesystem::file_type>> determine_type(io::IoContext context,
                                                                   fs::Path filename,
                                                                   DWORD attributes) {
    if (!(attributes & FILE_ATTRIBUTE_REPARSE_POINT))
      co_return attributes& FILE_ATTRIBUTE_DIRECTORY ? std::filesystem::file_type::directory
                                                     : std::filesystem::file_type::regular;
    auto value = co_await fs::symlink_metadata(std::move(context), std::move(filename));
    if (!value)
      co_return std::unexpected{value.error()};
    co_return value->file_type();
  }

  io::IoContext context_; /**< 持有所属 I/O 上下文租约，用于确定资源归属、选择服务并安全排空。 */
  fs::Path path_;         /**< 持有文件系统路径，保证其在异步提交和执行期间有效。 */
  DWORD attributes_{};    /**< Windows 原生文件属性，用于分类与权限映射。 */
};

namespace detail {
/**  @brief 串行目录枚举状态，最多缓存 64 个条目或 64 KiB 的名称。 */
class DirectoryState {
 public:
  std::uint64_t shutdown_registration_{}; /**< 向 IO 域登记的停机清理编号，正常关闭时撤销。 */
  io::IoContext context_; /**< 持有所属 I/O 上下文租约，用于确定资源归属、选择服务并安全排空。 */
  fs::Path path_;         /**< 持有文件系统路径，保证其在异步提交和执行期间有效。 */
  std::shared_ptr<NativeDirectoryCursor>
      cursor_;       /**< 共享文件位置或目录枚举游标，由对应的平台实现推进。 */
  std::mutex mutex_; /**< 在短临界区内保护操作接纳和 close，原生调用期间不持锁。 */
  bool busy_{}, closing_{}, eof_{}, shutdown_pending_{},
      shutdown_close_started_{}; /**< 记录停机关闭操作是否已启动，防止重复关闭。 */
  std::optional<::faio::Error> error_,
      close_error_; /**< 保存关闭过程中的错误，使重复关闭的等待者取得相同结果。 */
  ::faio::detail::CompletionEvent
      close_completion_;         /**< 保留关闭完成状态的事件，所有关闭等待者共享该通知。 */
  std::deque<DirEntry> entries_; /**< 已解析但尚未交付给调用者的目录项队列。 */
  std::shared_ptr<::faio::detail::CompletionEvent>
      pending_; /**< 当前在途目录批次的共享完成事件。 */

  /** @brief 保存目录句柄、路径和 I/O 上下文。 */
  DirectoryState(io::IoContext owner, fs::Path name, std::shared_ptr<NativeDirectoryCursor> native)
      : context_(std::move(owner)), path_(std::move(name)), cursor_(std::move(native)) {}

  /** @brief 回收目录枚举的原生句柄。 */
  ~DirectoryState() {
    io::detail::retain_cleanup_wait(context_);
    context_.unregister_shutdown_cleanup(shutdown_registration_);
    if (cursor_) {
      const HANDLE handle = cursor_->release();
      if (valid_handle(handle))
        io::detail::submit_reserved_file_close(
            context_,
            std::move(cursor_->close_record_),
            reinterpret_cast<io::detail::NativeDescriptor>(handle));
    }
    io::detail::release_cleanup_wait(context_);
  }
};

/**  @brief 当前枚举完成后才接管目录 HANDLE，无需辅助线程阻塞等待 busy 状态解除。 */
inline void finish_shutdown_directory(const std::shared_ptr<DirectoryState>& state) noexcept {
  HANDLE handle;
  io::detail::OperationOwner record;
  {
    std::lock_guard lock(state->mutex_);
    if (!state->shutdown_pending_ || state->busy_ || state->shutdown_close_started_)
      return;
    state->shutdown_close_started_ = true;
    handle = state->cursor_->release();
    record = std::move(state->cursor_->close_record_);
  }
  state->context_.unregister_shutdown_cleanup(state->shutdown_registration_);
  if (!valid_handle(handle)) {
    state->close_completion_.notify();
    io::detail::release_cleanup_wait(state->context_);
    return;
  }
  io::detail::submit_reserved_file_close(state->context_,
                                         std::move(record),
                                         reinterpret_cast<io::detail::NativeDescriptor>(handle),
                                         [state](int error) {
                                           if (error)
                                             state->close_error_ =
                                                 io::detail::decode_io_error(error);
                                           state->close_completion_.notify();
                                           io::detail::release_cleanup_wait(state->context_);
                                         });
}

/** @brief 登记目录停机清理，避免 I/O 上下文退出后遗留句柄。 */
inline void register_directory_shutdown(const std::shared_ptr<DirectoryState>& state) {
  std::weak_ptr<DirectoryState> weak = state;
  state->context_.register_owned_shutdown_cleanup(state->shutdown_registration_, [weak] {
    if (auto directory = weak.lock()) {
      {
        std::lock_guard lock(directory->mutex_);
        if (directory->closing_)
          return;
        directory->closing_ = true;
        directory->shutdown_pending_ = true;
        io::detail::retain_cleanup_wait(directory->context_);
      }
      finish_shutdown_directory(directory);
    }
  });
}

/**  @brief 枚举租约持续到原生缓存填充和缓存修改结束，close 等待其完成事件。 */
class DirectoryLease {
 public:
  std::shared_ptr<DirectoryState>
      state_; /**< 共享持有操作状态，保证其在异步执行和领取结果期间地址不变。 */
  std::shared_ptr<::faio::detail::CompletionEvent>
      completion_; /**< 保留完成状态的事件；通知后才到达的等待者也可直接继续执行。 */

  /** @brief 归还目录操作租约并通知关闭等待者。 */
  ~DirectoryLease() {
    bool shutdown_ready;
    {
      std::lock_guard lock(state_->mutex_);
      state_->busy_ = false;
      shutdown_ready = state_->shutdown_pending_;
    }
    if (shutdown_ready)
      finish_shutdown_directory(state_);
    completion_->notify();
  }
};

/** @brief 异步读取下一个目录项，枚举结束返回空值。 */
inline Task<Expected<std::optional<DirEntry>>> next_entry(std::shared_ptr<DirectoryState> state) {
  if (!state)
    co_return std::unexpected{make_error(EBADF)};
  auto completion = std::make_shared<::faio::detail::CompletionEvent>();
  {
    std::lock_guard lock(state->mutex_);
    if (state->closing_ || state->context_.stopped())
      co_return std::unexpected{make_error(EBADF)};
    if (state->busy_)
      co_return std::unexpected{make_error(EBUSY)};
    state->busy_ = true;
    state->pending_ = completion;
  }
  DirectoryLease lease{state, completion};
  if (state->entries_.empty() && !state->eof_) {
    auto result = co_await blocking::call(state->context_, [state]() -> Expected<void> {
      std::size_t count = 0, bytes = 0;
      while (count < 64 && bytes < 65536) {
        auto entry = state->cursor_->take();
        if (!entry) {
          state->error_ = entry.error();
          state->eof_ = true;
          break;
        }
        if (!*entry) {
          if (state->cursor_->eof_) {
            state->eof_ = true;
            break;
          }
          const auto filled = state->cursor_->fill();
          if (!filled) {
            state->error_ = filled.error();
            state->eof_ = true;
            break;
          }
          continue;
        }
        auto& item = **entry;
        bytes += item.name_.size() * sizeof(wchar_t);
        state->entries_.emplace_back(
            state->context_, state->path_ / fs::Path{std::move(item.name_)}, item.attributes_);
        ++count;
      }
      return {};
    });
    if (!result)
      co_return std::unexpected{result.error()};
  }
  if (!state->entries_.empty()) {
    auto entry = std::move(state->entries_.front());
    state->entries_.pop_front();
    co_return std::optional<DirEntry>{std::move(entry)};
  }
  if (state->error_)
    co_return std::unexpected{*state->error_};
  co_return std::optional<DirEntry>{};
}

/**  @brief 并发 close 共享完成事件，实际关闭前等待最后一个枚举租约结束。 */
inline Task<Expected<void>> close_directory(std::shared_ptr<DirectoryState> state) {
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
  finish_shutdown_directory(state);
  co_await state->close_completion_.wait();
  if (state->close_error_)
    co_return std::unexpected{*state->close_error_};
  co_return Expected<void>{};
}
}  // namespace detail

/**  @brief 只可移动的有界异步目录迭代器，不提供目录内容的快照语义。 */
class DirectoryReader {
 public:
  /** @brief 持有目录枚举的共享状态。 */
  explicit DirectoryReader(std::shared_ptr<detail::DirectoryState> state)
      : state_(std::move(state)) {}

  /** @brief 转移目录枚举状态和资源租约。 */
  DirectoryReader(DirectoryReader&&) noexcept = default;

  /** @brief 转移目录枚举资源和状态的所有权。 */
  DirectoryReader& operator=(DirectoryReader&&) noexcept = default;

  /** @brief 禁止复制此对象。 */
  DirectoryReader(const DirectoryReader&) = delete;

  /** @brief 禁止复制赋值。 */
  DirectoryReader& operator=(const DirectoryReader&) = delete;

  /** @brief 异步读取下一个目录项，枚举结束返回空值。 */
  auto next_entry() { return detail::next_entry(state_); }

  /** @brief 停止目录枚举，等待在途读取后关闭原生句柄。 */
  auto close() { return detail::close_directory(state_); }

 private:
  std::shared_ptr<detail::DirectoryState>
      state_; /**< 共享持有操作状态，保证其在异步执行和领取结果期间地址不变。 */
};

/** @brief 异步打开目录，返回目录枚举器。 */
inline Task<Expected<DirectoryReader>> read_dir(io::IoContext context, fs::Path filename) {
  detail::CleanupScope cleanup{context};
  if (!cleanup)
    co_return std::unexpected{make_error(ECANCELED)};
  co_return co_await blocking::call(
      context, [context, filename = std::move(filename)]() -> Expected<DirectoryReader> {
        auto cursor =
            std::make_shared<detail::NativeDirectoryCursor>(context, INVALID_HANDLE_VALUE);
        cursor->close_record_ =
            io::detail::reserve_file_close(context, io::detail::NativeHandleKind::WINDOWS_HANDLE);
        auto state = std::make_shared<detail::DirectoryState>(context, filename, cursor);
        auto handle =
            detail::open_path_handle(filename, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES);
        if (!handle)
          return std::unexpected{handle.error()};
        cursor->handle_ = std::move(*handle);
        const auto attributes = detail::metadata_handle(cursor->handle_.get());
        if (!attributes)
          return std::unexpected{attributes.error()};
        if (!attributes->is_dir())
          return std::unexpected{make_error(ENOTDIR)};
        detail::register_directory_shutdown(state);
        return DirectoryReader{std::move(state)};
      });
}

/** @brief 异步打开目录，返回目录枚举器。 */
inline auto read_dir(fs::Path filename) {
  return read_dir(io::IoContext::current(), std::move(filename));
}
}  // namespace faio::fs
