/**
 * @file faio/detail/fs/core/file_state.hpp
 * @brief 文件共享状态。
 */
#pragma once
#if defined(_WIN32)
#include "faio/detail/fs/platform/windows/file_state.hpp"
#else
#include "faio/detail/fs/platform/unix/file_state.hpp"
#endif

namespace faio::fs::detail {
/**  @brief 通过弱引用登记停机回调，避免 File 与 domain 形成引用环。 */
inline void register_file_shutdown(const std::shared_ptr<FileState>& state) {
  std::weak_ptr<FileState> weak = state;
  state->context_.register_owned_shutdown_cleanup(state->shutdown_registration_, [weak] {
    if (auto file = weak.lock()) {
      {
        std::lock_guard lock(file->mutex_);
        if (file->closing_)
          return;
        file->closing_ = true;
        file->shutdown_pending_ = true;
        io::detail::retain_cleanup_wait(file->context_);
      }
      finish_shutdown_file(file);
    }
  });
}
}  // namespace faio::fs::detail
