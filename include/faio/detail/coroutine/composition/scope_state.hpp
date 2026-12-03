/**
 * @file faio/detail/coroutine/composition/scope_state.hpp
 * @brief 结构化并发作用域的帧内共享状态。
 */
#pragma once

#include "faio/detail/coroutine/context/execution_binding.hpp"
#include "faio/detail/coroutine/context/current_context.hpp"
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
#include "faio/detail/coroutine/execution_adapter/context.hpp"
#endif
#include "faio/detail/coroutine/lifetime/tracker.hpp"
#include "faio/detail/coroutine/wait/completion_event.hpp"
#include <atomic>
#include <cstddef>
#include <exception>
#include <memory>
#include <mutex>
#include <stop_token>
#include <utility>

namespace faio::detail {
/**
 * @brief 结构化任务组的内部状态，存放于 scope 的协程帧。
 * 所有子任务只借用该状态；scope 排空子任务后才允许销毁这块存储。
 */
template <class S>
class BasicScopeState
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
    : public execution_scope_context_t
#endif
{
 public:
  BasicScopeState(SchedulerRefFor<S> target, TaskTracker* outer, std::stop_token parent_stop)
      : scheduler_(target), tracker_(outer) {
    if (cancellation_policy_ == CancellationErrorPolicy::NORMAL_IF_STOP_REQUESTED
        || current_task_context().cancellation_owner_) {
      cancellation_owner_ = std::make_shared<CancellationState>(
          parent_stop, current_task_context().cancellation_owner_);
      stop_ = cancellation_owner_->source_;
    }
  }

  SchedulerRefFor<S> scheduler_;
  ::faio::detail::TaskTracker* tracker_;
  TaskLifetimeRef lifetime_{current_task_lifetime()};
  CancellationErrorPolicy cancellation_policy_{current_task_context().cancellation_policy_};
  std::shared_ptr<CancellationState> cancellation_owner_;
  std::stop_source stop_;
  std::atomic<std::size_t> remaining_{1};
  ::faio::detail::BasicCompletionEvent<S> completion_;
  std::mutex error_mutex_;
  std::exception_ptr first_error_;

  void fail(std::exception_ptr error) {
    {
      std::lock_guard lock(error_mutex_);
      if (!first_error_)
        first_error_ = std::move(error);
    }
    stop_.request_stop();
  }

  void done() {
    if (remaining_.fetch_sub(1, std::memory_order_acq_rel) == 1)
      completion_.notify();
  }
};

using ScopeState = BasicScopeState<DefaultScheduler>;

}  // namespace faio::detail
