/**
 * @file faio/detail/coroutine/composition/shared_task_state.hpp
 * @brief 组内共享任务独立存储的终态与广播事件。
 */
#pragma once

#include "faio/detail/coroutine/composition/task_group.hpp"

namespace faio::detail {
/** @brief 单发布、多读取的共享终态。 */
template <class T, class S>
class SharedTaskState {
 public:
  std::optional<HandleValue<T>> value_;
  std::exception_ptr failure_;
  BasicCompletionEvent<S> ready_;

  /** @brief 完成后允许所有观察者并行取得稳定只读结果。 */
  static Task<void, S> produce(Task<T, S> work, std::shared_ptr<SharedTaskState> state) {
    try {
      if constexpr (std::is_void_v<T>) {
        co_await std::move(work);
        state->value.emplace();
      } else {
        state->value_.emplace(co_await std::move(work));
      }
    } catch (...) {
      state->failure_ = std::current_exception();
      state->ready_.notify();
      throw;
    }
    state->ready_.notify();
  }
};
}  // namespace faio::detail
