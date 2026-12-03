/**
 * @file faio/detail/coroutine/composition/scope.hpp
 * @brief 结构化任务组视图、子任务包装与排空实现。
 */
#pragma once

#include "faio/detail/coroutine/launch/observed_task.hpp"
#include "faio/detail/coroutine/task.hpp"
#include "faio/detail/coroutine/composition/scope_state.hpp"
#include "faio/detail/coroutine/composition/join_handle.hpp"
#include <atomic>
#include <concepts>
#include <exception>
#include <functional>
#include <optional>
#include <stop_token>
#include <type_traits>
#include <utility>

namespace faio {
namespace detail {
/**
 * @brief 将用户子任务包装为由调度器持有的根协程。
 * child 的所有权转入根帧；state 由正在等待排空的 scope 帧保证存活。
 */
template <class T, class S>
RootTask scope_root_task_wrapper(Task<T, S> child, BasicScopeState<S>* state) {
  try {
    co_await std::move(child);
  } catch (const OperationCancelled&) {
    if (!state->stop_.stop_requested())
      state->fail(std::current_exception());
  } catch (...) {
    state->fail(std::current_exception());
  }
  state->done();
}
}  // namespace detail

/**
 * @brief 提供给 body 的子任务组操作视图，只借用内部状态。
 * 只有通过此对象的 spawn 启动的子任务才计入 scope 的完成计数。
 */
template <class S = DefaultScheduler>
class BasicScopeContext {
 public:
  /** @brief scope 的静态调度器类型，用于保持 scope 的调度约束。 */
  using SchedulerType = S;

  /** @brief 借用正在执行的 scope 状态；scope 完成后不得继续使用此视图。 */
  explicit BasicScopeContext(detail::BasicScopeState<S>& state) noexcept : state_(&state) {}

  /** @brief 禁止复制视图，避免在作用域外保留借用。 */
  BasicScopeContext(const BasicScopeContext&) = delete;

  /** @brief 禁止复制赋值，视图始终对应构造时的 scope。 */
  BasicScopeContext& operator=(const BasicScopeContext&) = delete;

  /**
   * @brief 子任务必须在 scope 结束前完成。失败会请求停止所有兄弟任务，
   * scope 等它们退出后才传播第一个异常，不留下引用已失效的后台任务。
   * 立即提交一个由本 scope 管理的子任务，并接管 child 的协程帧所有权。
   * 提交失败会归还本组计数，并把错误抛给 body。
   */
  template <class T>
  void spawn(Task<T, S> child) {
    auto root = detail::scope_root_task_wrapper(std::move(child), state_);
    auto task_context = detail::capture_task_context();
    task_context.scope_ = state_->tracker_;
    task_context.stop_token_ = state_->stop_.get_token();
    task_context.cancellation_policy_ = state_->cancellation_policy_;
    task_context.cancellation_owner_ = state_->cancellation_owner_;
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
    task_context.external_scope_ = state_->external_scope_;
#endif
    root.set_context(std::move(task_context));
    state_->remaining_.fetch_add(1, std::memory_order_relaxed);
    if (state_->tracker_)
      state_->tracker_->add();
    try {
      schedule_task(std::move(root), state_->scheduler_, state_->tracker_, state_->lifetime_);
    } catch (...) {
      state_->done();
      throw;
    }
  }

  /** @brief 主动请求停止本组子任务；函数返回不代表子任务已经结束，scope 仍会等待它们全部退出。 */
  void request_stop() noexcept { state_->stop.request_stop(); }

  /** @brief 取得本组停止令牌，允许 body 的其他操作显式观察停止状态。 */
  std::stop_token stop_token() const noexcept { return state_->stop.get_token(); }

 private:
  detail::BasicScopeState<S>*
      state_; /**< 借用 scope 帧中的状态，不分配内存，也不延长其生命周期。 */
};

using ScopeContext = BasicScopeContext<DefaultScheduler>;

/**
 * @brief body(scope_context&) 返回 task<T>。body 返回后仍等待其启动的所有子任务；
 * body 或任一子任务抛异常时请求停止，等待清理完成后向调用者传播异常。
 * 构造惰性的结构化作用域任务；F 按值保存在 scope 帧中。
 * 只有 co_await/block_on 启动它后才调用 body(context)，排空后返回 body 的结果。
 */
template <class S = DefaultScheduler, class F>
  requires std::same_as<typename std::invoke_result_t<F&, BasicScopeContext<S>&>::SchedulerType, S>
auto scope(F body)
    -> Task<typename std::invoke_result_t<F&, BasicScopeContext<S>&>::value_type, S> {
  using T = typename std::invoke_result_t<F&, BasicScopeContext<S>&>::value_type;
  auto scheduler = co_await this_coro::scheduler();
  auto parent_stop = co_await this_coro::stop_token();
  auto body_target = ::faio::detail::capture_current_resume_target<S>();
  auto drain_target = ::faio::detail::capture_current_resume_target<S>();
  detail::BasicScopeState<S> state{scheduler, detail::current_task_context().scope_, parent_stop};
  std::optional<std::stop_callback<detail::forward_stop>> parent_callback;
  if (!state.cancellation_owner_ && parent_stop.stop_possible())
    parent_callback.emplace(parent_stop, detail::forward_stop{&state.stop_});
  BasicScopeContext<S> context{state};
  std::optional<detail::HandleValue<T>> result;
  try {
    auto body_task = std::invoke(body, context);
    auto body_state = detail::schedule_observed_task(scheduler,
                                                     std::move(body_task),
                                                     state.tracker_,
                                                     state.stop_.get_token(),
                                                     state.lifetime_,
                                                     state.cancellation_owner_);
    co_await body_state->completion_.wait(std::move(body_target));
    if constexpr (std::is_void_v<T>) {
      body_state->take();
      result.emplace();
    } else {
      result.emplace(body_state->take());
    }
  } catch (...) {
    state.fail(std::current_exception());
  }
  state.done();
  co_await state.completion_.wait(std::move(drain_target));
  if (state.first_error_)
    std::rethrow_exception(state.first_error_);
  if constexpr (std::is_void_v<T>)
    co_return;
  else
    co_return std::move(*result);
}

}  // namespace faio
