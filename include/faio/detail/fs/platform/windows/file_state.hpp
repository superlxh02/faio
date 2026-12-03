/**
 * @file faio/detail/fs/platform/windows/file_state.hpp
 * @brief 文件共享状态。
 */
#pragma once
#include "faio/detail/fs/core/active_operations.hpp"
#include "faio/detail/fs/core/file_cursor.hpp"
#include "faio/detail/fs/platform/windows/native.hpp"
#include "faio/detail/io/core/services.hpp"
#include "faio/detail/io/platform/error.hpp"
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>

namespace faio::fs::detail {
/**  @brief 持有文件状态，使 HANDLE、借用关系和关闭状态均不依赖协程对象的地址。 */
class FileState {
 public:
  std::uint64_t shutdown_registration_{}; /**< 弱清理回调，在关闭后注销。 */
  io::IoContext context_;                 /**< 保留创建时的 IO 域，不依赖恢复线程的 TLS。 */
  std::atomic<HANDLE> descriptor_{INVALID_HANDLE_VALUE}; /**< 保留完整指针宽度。 */
  bool append_{};  /**< append 写由内核使用全一偏移保证原子追加。 */
  DWORD access_{}; /**< 保存创建权限，ReOpenFile 克隆不扩大原句柄权限。 */
  std::shared_ptr<cursor_state_t> cursor_{std::make_shared<
      cursor_state_t>()}; /**< 共享文件位置或目录枚举游标，由对应的平台实现推进。 */
  std::mutex mutex_;      /**< 只保护操作接纳、租约和关闭状态，不在内核调用期间持锁。 */
  bool closing_{}, shutdown_pending_{},
      shutdown_close_started_{}; /**< 记录停机关闭操作是否已启动，防止重复关闭。 */
  std::optional<::faio::Error>
      close_error_; /**< 保存关闭过程中的错误，使重复关闭的等待者取得相同结果。 */
  ::faio::detail::CompletionEvent
      close_completion_; /**< 保留关闭完成状态的事件，所有关闭等待者共享该通知。 */

  ActiveFileOperations active_; /**< 记录尚未安全完成的文件操作，关闭和同步操作据此等待排空。 */
  io::detail::OperationOwner close_record_; /**< CreateFile 或克隆前预留的关闭记录。 */

  /** @brief 判断文件状态是否持有有效原生句柄。 */
  bool valid() const noexcept { return valid_handle(descriptor_.load()); }

  /** @brief 保存文件句柄、I/O 上下文和追加模式。 */
  FileState(io::IoContext owner, HANDLE handle, bool append_mode, DWORD access_mask)
      : context_(std::move(owner)),
        descriptor_(handle),
        append_(append_mode),
        access_(access_mask) {}

  /** @brief 回收尚未关闭的文件句柄。 */
  ~FileState() {
    io::detail::retain_cleanup_wait(context_);
    context_.unregister_shutdown_cleanup(shutdown_registration_);
    const HANDLE handle = descriptor_.exchange(INVALID_HANDLE_VALUE);
    if (valid_handle(handle))
      io::detail::submit_reserved_file_close(
          context_,
          std::move(close_record_),
          reinterpret_cast<io::detail::NativeDescriptor>(handle));
    io::detail::release_cleanup_wait(context_);
  }
};

/**  @brief 停机时，等待最后一个已接纳的租约释放后再关闭 HANDLE。 */
inline void finish_shutdown_file(const std::shared_ptr<FileState>& state) noexcept {
  HANDLE handle;
  io::detail::OperationOwner close_record;
  {
    std::lock_guard lock(state->mutex_);
    if (!state->shutdown_pending_ || !state->active_.empty() || state->shutdown_close_started_)
      return;
    state->shutdown_close_started_ = true;
    handle = state->descriptor_.exchange(INVALID_HANDLE_VALUE);
    close_record = std::move(state->close_record_);
  }
  state->context_.unregister_shutdown_cleanup(state->shutdown_registration_);
  if (!valid_handle(handle)) {
    state->close_completion_.notify();
    io::detail::release_cleanup_wait(state->context_);
    return;
  }
  io::detail::submit_reserved_file_close(state->context_,
                                         std::move(close_record),
                                         reinterpret_cast<io::detail::NativeDescriptor>(handle),
                                         [state](int error) {
                                           if (error)
                                             state->close_error_ =
                                                 io::detail::decode_io_error(error);
                                           state->close_completion_.notify();
                                           io::detail::release_cleanup_wait(state->context_);
                                         });
}

}  // namespace faio::fs::detail
