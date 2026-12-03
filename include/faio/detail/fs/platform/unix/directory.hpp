/**
 * @file faio/detail/fs/platform/unix/directory.hpp
 * @brief 目录项与异步枚举。
 */
#pragma once
#include "faio/detail/fs/operations.hpp"
#include "faio/detail/fs/core/cleanup_scope.hpp"
#include "faio/detail/io/core/services.hpp"
#include <deque>
#include <dirent.h>

namespace faio::fs {
/**
 *  @brief 持有目录项路径，不借用 readdir 的临时内存；metadata 按需另行异步获取。
 */
class DirEntry {
 public:
  /** @brief 保存目录项的名称、路径和文件类型。 */
  DirEntry(io::IoContext context, fs::Path filename, unsigned char type)
      : context_(std::move(context)), path_(std::move(filename)), type_(type) {}

  /** @brief 返回对象保存的文件系统路径。 */
  [[nodiscard]] fs::Path path() const { return path_; }

  /** @brief 返回目录项的末级文件名。 */
  [[nodiscard]] fs::Path file_name() const { return path_.filename(); }

  /** @brief 取得文件或目录项的元数据快照。 */
  auto metadata() const { return fs::metadata(context_, path_); }

  /**  @brief d_type 已知时立即返回；未知时异步调用 lstat，无需预先查询整个目录的属性。 */
  auto file_type() const { return determine_type(context_, path_, type_); }

 private:
  /**  @brief 创建 task 时持有路径、context 和 type，临时 DirEntry 销毁后仍可安全等待。 */
  static Task<Expected<std::filesystem::file_type>> determine_type(io::IoContext context,
                                                                   fs::Path filename,
                                                                   unsigned char type) {
    switch (type) {
      case DT_REG:
        co_return std::filesystem::file_type::regular;
      case DT_DIR:
        co_return std::filesystem::file_type::directory;
      case DT_LNK:
        co_return std::filesystem::file_type::symlink;
      case DT_FIFO:
        co_return std::filesystem::file_type::fifo;
      case DT_SOCK:
        co_return std::filesystem::file_type::socket;
      case DT_CHR:
        co_return std::filesystem::file_type::character;
      case DT_BLK:
        co_return std::filesystem::file_type::block;
      default:
        break;
    }
    auto attributes = co_await fs::symlink_metadata(std::move(context), std::move(filename));
    if (!attributes)
      co_return std::unexpected{attributes.error()};
    co_return attributes->file_type();
  }

 private:
  io::IoContext context_; /**< 持有所属 I/O 上下文租约，用于确定资源归属、选择服务并安全排空。 */
  fs::Path path_;         /**< 持有文件系统路径，保证其在异步提交和执行期间有效。 */
  unsigned char type_;    /**< 目录项的原生类型提示，完整元数据查询仍以系统结果为准。 */
};

namespace detail {
/**  @brief 独占目录游标，最多缓存 64 个条目或 64 KiB 的名称；取消后仍可领取已枚举的条目。 */
class DirectoryState {
 public:
  std::uint64_t shutdown_registration_{}; /**< 向 IO 域登记的停机清理编号，正常关闭时撤销。 */
  io::IoContext context_; /**< 持有所属 I/O 上下文租约，用于确定资源归属、选择服务并安全排空。 */
  fs::Path path_;         /**< 持有文件系统路径，保证其在异步提交和执行期间有效。 */
  DIR* native_{};         /**< 本次遍历拥有的原生目录枚举句柄。 */
#if defined(__linux__)
  std::shared_ptr<NativeDirectoryCursor> native_cursor_;
#endif
  std::mutex mutex_; /**< 保护目录枚举的共享状态；调度与用户回调应遵循锁外调用协议。 */
  bool busy_{}, closing_{}, eof_{}, shutdown_pending_{},
      shutdown_close_started_{};       /**< 记录停机关闭操作是否已启动，防止重复关闭。 */
  std::optional<::faio::Error> error_; /**< 保存操作错误，供操作完成或重复查询时返回。 */
  std::optional<::faio::Error>
      close_error_; /**< 保存关闭过程中的错误，使重复关闭的等待者取得相同结果。 */
  ::faio::detail::CompletionEvent
      close_completion_;         /**< 保留关闭完成状态的事件，所有关闭等待者共享该通知。 */
  std::deque<DirEntry> entries_; /**< 已解析但尚未交付给调用者的目录项队列。 */
  std::shared_ptr<::faio::detail::CompletionEvent>
      pending_;                               /**< 当前在途目录批次的共享完成事件。 */
  io::detail::OperationOwner cleanup_record_; /**< opendir 前预留的 closedir 执行记录。 */

  /** @brief 保存目录句柄、路径和 I/O 上下文。 */
  DirectoryState(io::IoContext owner, fs::Path name, DIR* directory)
      : context_(std::move(owner)), path_(std::move(name)), native_(directory) {}

  /** @brief 回收目录枚举的原生句柄。 */
  ~DirectoryState() {
    io::detail::retain_cleanup_wait(context_);
    context_.unregister_shutdown_cleanup(shutdown_registration_);
    auto* directory = std::exchange(native_, nullptr);
    if (directory)
      io::detail::submit_reserved_cleanup(
          context_, std::move(cleanup_record_), [directory] { (void)::closedir(directory); });
#if defined(__linux__)
    if (native_cursor_) {
      const int fd = native_cursor_->release();
      if (fd >= 0)
        io::detail::submit_reserved_file_close(
            context_, std::move(native_cursor_->close_record_), fd);
    }
#endif
    io::detail::release_cleanup_wait(context_);
  }
};

/**  @brief 在最后一个枚举租约结束后发起关闭，无需线程等待 busy 条件变量。 */
inline void finish_shutdown_directory(const std::shared_ptr<DirectoryState>& state) noexcept {
  DIR* directory;
  int fd = -1;
  io::detail::OperationOwner record;
  {
    std::lock_guard lock(state->mutex_);
    if (!state->shutdown_pending_ || state->busy_ || state->shutdown_close_started_)
      return;
    state->shutdown_close_started_ = true;
    directory = std::exchange(state->native_, nullptr);
    record = std::move(state->cleanup_record_);
#if defined(__linux__)
    if (state->native_cursor_) {
      fd = state->native_cursor_->release();
      record = std::move(state->native_cursor_->close_record_);
    }
#endif
  }
  state->context_.unregister_shutdown_cleanup(state->shutdown_registration_);
  if (fd >= 0) {
    io::detail::submit_reserved_file_close(
        state->context_, std::move(record), fd, [state](int error) {
          if (error)
            state->close_error_ = io::detail::decode_io_error(error);
          state->close_completion_.notify();
          io::detail::release_cleanup_wait(state->context_);
        });
    return;
  }
  if (directory) {
    io::detail::submit_reserved_cleanup(state->context_, std::move(record), [state, directory] {
      if (::closedir(directory))
        state->close_error_ = make_error(errno);
      state->close_completion_.notify();
      io::detail::release_cleanup_wait(state->context_);
    });
  } else {
    state->close_completion_.notify();
    io::detail::release_cleanup_wait(state->context_);
  }
}

/**  @brief 通过弱引用登记目录清理，实际关闭由最后一个租约结束或当前空闲状态触发。 */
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

/**  @brief 请求租约保证 close 等待批量系统调用和缓存更新全部结束。 */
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
  auto event = std::make_shared<::faio::detail::CompletionEvent>();
  {
    std::lock_guard lock(state->mutex_);
    if (state->closing_ || state->context_.stopped())
      co_return std::unexpected{make_error(EBADF)};
    if (state->busy_)
      co_return std::unexpected{make_error(EBUSY)};
    state->busy_ = true;
    state->pending_ = event;
  }
  DirectoryLease lease{state, event};
  if (state->entries_.empty() && !state->eof_) {
#if defined(__linux__)
    if (state->native_cursor_) {
      std::size_t count = 0, bytes = 0;
      while (count < 64 && bytes < 65536) {
        auto entry = state->native_cursor_->take();
        if (!entry) {
          state->error_ = entry.error();
          state->eof_ = true;
          break;
        }
        if (!*entry) {
          if (state->native_cursor_->eof_) {
            state->eof_ = true;
            break;
          }
          auto cursor = state->native_cursor_;
          auto filled =
              co_await blocking::call(state->context_, [cursor] { return cursor->fill(); });
          if (!filled)
            co_return std::unexpected{filled.error()};
          continue;
        }
        bytes += (*entry)->name_.size();
        state->entries_.emplace_back(
            state->context_, state->path_ / fs::Path{(*entry)->name_}, (*entry)->type_);
        ++count;
      }
    } else
#endif
    {
      auto batch = co_await blocking::call(state->context_, [state]() -> Expected<void> {
        std::size_t count = 0, bytes = 0;
        while (count < 64 && bytes < 65536) {
          errno = 0;
          auto* entry = ::readdir(state->native_);
          if (!entry) {
            if (errno)
              state->error_ = make_error(errno);
            state->eof_ = true;
            break;
          }
          std::string_view name{entry->d_name};
          if (name == "." || name == "..")
            continue;
          state->entries_.emplace_back(
              state->context_, state->path_ / fs::Path{name}, entry->d_type);
          ++count;
          bytes += name.size();
        }
        return {};
      });
      if (!batch)
        co_return std::unexpected{batch.error()};
    }
  }
  if (!state->entries_.empty()) {
    auto result = std::move(state->entries_.front());
    state->entries_.pop_front();
    co_return std::optional<DirEntry>{std::move(result)};
  }
  if (state->error_)
    co_return std::unexpected{*state->error_};
  co_return std::optional<DirEntry>{};
}

/** @brief 关闭目录枚举并排空正在执行的读取。 */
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

/**  @brief 按有界批次枚举的异步目录迭代器，无法在目录被外部修改时保证快照语义。 */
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
#if defined(__linux__)
  {
    auto opened =
        co_await detail::open_native_directory(context, AT_FDCWD, filename.native(), false);
    if (!opened)
      co_return std::unexpected{opened.error()};
    auto state = std::make_shared<detail::DirectoryState>(context, filename, nullptr);
    state->native_cursor_ = std::move(*opened);
    detail::register_directory_shutdown(state);
    co_return DirectoryReader{std::move(state)};
  }
#else
  co_return co_await blocking::call(
      context, [context, filename = std::move(filename)]() -> Expected<DirectoryReader> {
        auto state = std::make_shared<detail::DirectoryState>(context, filename, nullptr);
        state->cleanup_record_ = io::detail::reserve_cleanup_work(context);
        auto* native = ::opendir(filename.c_str());
        if (!native)
          return std::unexpected{make_error(errno)};
        state->native_ = native;
        detail::register_directory_shutdown(state);
        return DirectoryReader{std::move(state)};
      });
#endif
}

/** @brief 异步打开目录，返回目录枚举器。 */
inline auto read_dir(fs::Path filename) {
  return read_dir(io::IoContext::current(), std::move(filename));
}
}  // namespace faio::fs
