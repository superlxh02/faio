/**
 * @file faio/detail/coroutine/composition/shared_task.hpp
 * @brief 为词法任务组持有的共享工作提供不可单独取消的观察接口。
 */
#pragma once

#include "faio/detail/coroutine/composition/shared_task_state.hpp"

namespace faio {
template <class T, class S>
class SharedTask;

/** @brief 持有共享终态，在对象的生命周期内提供只读结果。 */
template <class T, class S = DefaultScheduler>
class SharedResult {
 public:
  /** @brief 取得稳定结果的引用，不复制结果；失败时可重复抛出异常。 */
  const detail::HandleValue<T>& value() const& {
    if (state_->failure_)
      std::rethrow_exception(state_->failure_);
    return *state_->value_;
  }

  const detail::HandleValue<T>& value() const&& = delete;

  /** @brief 查询已发布异常。 */
  std::exception_ptr exception() const noexcept { return state_->failure_; }

 private:
  friend class SharedTask<T, S>;

  explicit SharedResult(std::shared_ptr<detail::SharedTaskState<T, S>> state) noexcept
      : state_(std::move(state)) {}

  std::shared_ptr<detail::SharedTaskState<T, S>> state_;
};

/** @brief 可复制的共享观察句柄。等待不可单独取消，生产者仍受原任务组的停止策略约束。 */
template <class T, class S = DefaultScheduler>
class [[nodiscard]] SharedTask {
 public:
  /**
   * @brief 按原生事件协议等待，取得持有结果的对象。
   * @details 支持同一静态调度器类型的调用者，并使用其自己的恢复目标。
   */
  Task<SharedResult<T, S>, S> observe_uncancellable() const { return observe(state_); }

 private:
  friend class BasicTaskGroupContext<S>;
  using StateType = detail::SharedTaskState<T, S>;

  explicit SharedTask(std::shared_ptr<StateType> state) noexcept : state_(std::move(state)) {}

  static Task<SharedResult<T, S>, S> observe(std::shared_ptr<StateType> state) {
    if (!state)
      throw std::logic_error("共享任务观察句柄为空");
    co_await state->ready_.wait();
    co_return SharedResult<T, S>{std::move(state)};
  }

  std::shared_ptr<StateType> state_;
};

template <class S>
template <class T>
auto BasicTaskGroupContext<S>::spawn_shared_uncancellable(Task<T, S> child) {
  using StateType = detail::SharedTaskState<T, S>;
  auto state = std::make_shared<StateType>();
  (void)spawn_observed(StateType::produce(std::move(child), state));
  return SharedTask<T, S>{std::move(state)};
}
}  // namespace faio
