/**
 * @file faio/detail/fs/platform/unix/file_state.hpp
 * @brief 文件共享状态。
 */
#pragma once
#include "faio/detail/fs/core/active_operations.hpp"
#include "faio/detail/fs/core/file_cursor.hpp"
#include "faio/detail/io/core/context_impl.hpp"
#include "faio/detail/io/core/services.hpp"
#include "faio/detail/io/platform/error.hpp"
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <unistd.h>

namespace faio::fs::detail {
/** @brief 文件句柄、逻辑游标、活跃操作和停机清理的共享状态。 */
class FileState {
 public:
  std::uint64_t
      shutdown_registration_{}; /**< 关闭后移除弱回调，避免反复 open 时累积控制状态所占的内存。 */
  io::IoContext context_;       /**< 不依赖析构线程的 TLS，清理始终交给创建时的服务。 */
  std::atomic<int> descriptor_{-1}; /**< 仅在所有操作租约排空后失效。 */
  bool append_{};                   /**< 是否采用追加写入语义，区别于指定偏移写入。 */
  std::shared_ptr<cursor_state_t> cursor_{std::make_shared<
      cursor_state_t>()}; /**< 共享文件位置或目录枚举游标，由对应的平台实现推进。 */
  std::mutex mutex_;      /**< 保护操作接纳、close 和活跃操作登记。 */
  bool closing_{}, shutdown_pending_{},
      shutdown_close_started_{}; /**< 记录停机关闭操作是否已启动，防止重复关闭。 */
  std::optional<::faio::Error>
      close_error_; /**< 保存关闭过程中的错误，使重复关闭的等待者取得相同结果。 */
  ::faio::detail::CompletionEvent
      close_completion_; /**< 保留关闭完成状态的事件，所有关闭等待者共享该通知。 */

  ActiveFileOperations active_; /**< 记录尚未安全完成的文件操作，关闭和同步操作据此等待排空。 */
  io::detail::OperationOwner close_record_; /**< 句柄产生前预留的唯一关闭记录。 */

  /** @brief 判断文件状态是否持有有效原生句柄。 */
  bool valid() const noexcept { return descriptor_.load() >= 0; }

  /** @brief 保存文件句柄、I/O 上下文和追加模式。 */
  FileState(io::IoContext ctx, int fd, bool append_mode)
      : context_(std::move(ctx)), descriptor_(fd), append_(append_mode) {}

  /** @brief 回收尚未关闭的文件句柄。 */
  ~FileState() {
    io::detail::retain_cleanup_wait(context_);
    context_.unregister_shutdown_cleanup(shutdown_registration_);
    const int fd = descriptor_.exchange(-1);
    if (fd >= 0)
      io::detail::submit_reserved_file_close(context_, std::move(close_record_), fd);
    io::detail::release_cleanup_wait(context_);
  }
};

/**
 *  @brief 停机时在最后一个租约释放后提交关闭请求，无需辅助线程阻塞等待租约。
 * @details 通过 exchange 取出的唯一 fd 交由原生 CLOSE 或回退清理任务持有；完成事件必须
 *          等待实际的 CQE 或 close 结果，不能在移交句柄时提前通知。
 */
inline void finish_shutdown_file(const std::shared_ptr<FileState>& file) noexcept {
  int fd;
  io::detail::OperationOwner close_record;
  {
    std::lock_guard lock(file->mutex_);
    if (!file->shutdown_pending_ || !file->active_.empty() || file->shutdown_close_started_)
      return;
    file->shutdown_close_started_ = true;
    fd = file->descriptor_.exchange(-1);
    close_record = std::move(file->close_record_);
  }
  file->context_.unregister_shutdown_cleanup(file->shutdown_registration_);
  if (fd < 0) {
    file->close_completion_.notify();
    io::detail::release_cleanup_wait(file->context_);
    return;
  }
  io::detail::submit_reserved_file_close(
      file->context_, std::move(close_record), fd, [file](int error) {
        if (error)
          file->close_error_ = io::detail::decode_io_error(error);
        file->close_completion_.notify();
        io::detail::release_cleanup_wait(file->context_);
      });
}

}  // namespace faio::fs::detail
