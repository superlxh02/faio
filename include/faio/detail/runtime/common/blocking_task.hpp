/**
 * @file faio/detail/runtime/common/blocking_task.hpp
 * @brief 阻塞任务完成状态。
 */
#ifndef FAIO_DETAIL_RUNTIME_COMMON_BLOCKING_TASK_HPP
#define FAIO_DETAIL_RUNTIME_COMMON_BLOCKING_TASK_HPP

#include "faio/detail/coroutine/context/context_scope.hpp"
#include "faio/detail/coroutine/lifetime/reference.hpp"
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
#include "faio/detail/runtime/execution_adapter/blocking_task.hpp"
#endif
#include "faio/detail/common/cancellation.hpp"
#include "faio/detail/coroutine/composition/join_handle.hpp"
#include "faio/detail/coroutine/lifetime/tracker.hpp"
#include "faio/detail/runtime/common/blocking_pool.hpp"
#include <concepts>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <type_traits>
#include <utility>

namespace faio::runtime::detail {
template <class F, class S = ::faio::DefaultScheduler>
class BlockingTaskState : public ::faio::detail::JoinHandleState<std::invoke_result_t<F&>, S>
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
    ,
                          public BlockingTaskExecution
#endif
{
 public:
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
  using BlockingTaskExecution::host_;
  using BlockingTaskExecution::external_scope_;
  using BlockingTaskExecution::external_child_;
#endif
  using ResultType = std::invoke_result_t<F&>;
  static constexpr bool inline_function =
      sizeof(F) <= ::faio::MoveOnlyFunction<void()>::inline_capacity
      && alignof(F) <= alignof(std::max_align_t);
  using FunctionStorage = std::conditional_t<inline_function, std::optional<F>, std::unique_ptr<F>>;

  template <class Function>
  static FunctionStorage store_function(Function&& callable) {
    if constexpr (inline_function)
      return std::optional<F>{std::in_place, std::forward<Function>(callable)};
    else
      return std::make_unique<F>(std::forward<Function>(callable));
  }

  template <class Function>
  BlockingTaskState(Function&& callable,
                    BlockingPool& service,
                    ::faio::detail::TaskTracker* scope,
                    ::faio::TaskLifetimeRef owner,
                    ::faio::SchedulerRefFor<S> scheduler
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
                    ,
                    ::faio::detail::ExternalWorkHost* external_host
#endif
                    )
      :
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
        BlockingTaskExecution(external_host),
#endif
        function_(store_function(std::forward<Function>(callable))),
        pool_(service),
        tracker_(scope),
        lifetime_(owner),
        target_(scheduler) {
  }

  void run() {
    {
      ::faio::detail::ScopedSubmissionBinding submission{target_,
                                                         lifetime_,
                                                         pool_
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
                                                         ,
                                                         host_
#endif
      };
      ::faio::detail::ScopedTaskContext context{
          ::faio::detail::task_context_t{.scope_ = tracker_,
                                         .stop_token_ = this->stop_source_.get_token(),
                                         .cancellation_policy_ = this->cancellation_policy_,
                                         .scheduling_ = scheduling_,
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
                                         .external_scope_ = external_scope_,
#endif
                                         .cancellation_owner_ = this->cancellation_owner_}};
      try {
        if (this->stop_source_.stop_requested())
          throw OperationCancelled{};
        if constexpr (std::is_void_v<ResultType>) {
          std::invoke(*function_);
          this->value_.emplace();
        } else {
          this->value_.emplace(std::invoke(*function_));
        }
      } catch (...) {
        this->capture_error(std::current_exception());
      }
      this->publish();
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
      auto completion =
          tracker_ ? tracker_->done() : ::faio::detail::TaskTracker::CompletionGuard{};
#else
      if (tracker_)
        tracker_->done();
#endif
      lifetime_.finish_task();
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
      external_child_.reset();
#endif
    }
    function_.reset();
  }

  ::faio::detail::TaskSchedulingPolicy scheduling_{};
  FunctionStorage function_;
  BlockingPool& pool_;
  ::faio::detail::TaskTracker* tracker_;
  ::faio::TaskLifetimeRef lifetime_;
  ::faio::SchedulerRefFor<S> target_;
};

/** @brief 向阻塞池提交同步函数，保存结果并登记任务组与运行时生命周期。 */
template <class S = ::faio::DefaultScheduler, class F>
  requires std::invocable<std::decay_t<F>&>
auto submit_blocking_task(
    BlockingPool& pool,
    F&& function,
    ::faio::detail::TaskTracker* tracker,
    std::stop_token parent_stop,
    ::faio::TaskLifetimeRef lifetime,
    ::faio::SchedulerRefFor<S> target = ::faio::detail::current_scheduler_for<S>()
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
        ,
    ::faio::detail::ExternalWorkHost* host = ::faio::detail::current_external_host()
#endif
        ) -> JoinHandle<std::invoke_result_t<std::decay_t<F>&>, S> {
  using ResultType = std::invoke_result_t<std::decay_t<F>&>;
  static_assert(!std::is_reference_v<ResultType>, "阻塞任务不能返回引用");
  using StateType = BlockingTaskState<std::decay_t<F>, S>;
  auto state = std::make_shared<StateType>(std::forward<F>(function),
                                           pool,
                                           tracker,
                                           lifetime,
                                           target
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
                                           ,
                                           host
#endif
  );
  const bool same_host = target && ::faio::detail::current_scheduler_matches(target)
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
                         && host == ::faio::detail::current_external_host()
#endif
      ;
  state->scheduling_ = same_host ? ::faio::detail::current_task_context().scheduling_
                                 : ::faio::detail::TaskSchedulingPolicy{};
  state->cancellation_policy_ = same_host
                                    ? ::faio::detail::current_task_context().cancellation_policy_
                                    : ::faio::detail::CancellationErrorPolicy::FATAL_IF_UNOBSERVED;
  if (state->cancellation_policy_
          == ::faio::detail::CancellationErrorPolicy::NORMAL_IF_STOP_REQUESTED
      || (same_host && ::faio::detail::current_task_context().cancellation_owner_)) {
    state->cancellation_owner_ = std::make_shared<::faio::detail::CancellationState>(
        parent_stop,
        same_host ? ::faio::detail::current_task_context().cancellation_owner_ : nullptr);
    state->stop_source_ = state->cancellation_owner_->source_;
  }
  if (!state->cancellation_owner_ && parent_stop.stop_possible())
    state->parent_callback_.emplace(parent_stop,
                                    ::faio::detail::forward_stop{&state->stop_source_});
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
  state->inherit_scope(same_host);
#endif

  lifetime.register_task();
  if (tracker)
    tracker->add();
  try {
    pool.submit([state] { state->run(); });
  } catch (...) {
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
    auto completion = tracker ? tracker->done() : ::faio::detail::TaskTracker::CompletionGuard{};
#else
    if (tracker)
      tracker->done();
#endif
    lifetime.finish_task();
    throw;
  }
  return JoinHandle<ResultType, S>{std::move(state)};
}
}  // namespace faio::runtime::detail
#endif
