/**
 * @file faio/detail/coroutine/composition/task_group.hpp
 * @brief 词法任务组、子结果领取与组退出。
 */
#pragma once

#include "faio/detail/coroutine/composition/settle.hpp"
#include "faio/detail/coroutine/composition/task_group_state.hpp"
#include <functional>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace faio {
template <class S>
class BasicTaskGroupContext;

namespace detail {
class GroupLifetimeAccess;
/** @brief 固定窗口在投递一批子任务之前预留唯一的结果恢复目标。 */
template <class T, class S>
Task<std::vector<TaskOutcome<T>>, S> join_limited_body(BasicTaskGroupContext<S>&,
                                                       std::size_t,
                                                       std::vector<Task<T, S>>);
}  // namespace detail

/** @brief 仅允许主体在其词法区域内一次性领取已接纳任务的结果。 */
template <class T, class S = DefaultScheduler>
class [[nodiscard]] ScopedJoinHandle {
 public:
  using SchedulerType = S;

  ScopedJoinHandle(ScopedJoinHandle&&) noexcept = default;
  ScopedJoinHandle& operator=(ScopedJoinHandle&&) noexcept = default;
  ScopedJoinHandle(const ScopedJoinHandle&) = delete;
  ScopedJoinHandle& operator=(const ScopedJoinHandle&) = delete;

  /** @brief 持有结果槽并按原生事件协议等待。 */
  class Awaiter {
   public:
    using SchedulerType = S;

    std::shared_ptr<detail::GroupValueSlot<T, S>> slot_;
    typename detail::BasicCompletionEvent<S>::Awaiter ready_;

    bool await_ready() const noexcept { return ready_.await_ready(); }

    template <class Promise>
    bool await_suspend(std::coroutine_handle<Promise> parent) {
      return ready_.await_suspend(parent);
    }

    TaskOutcome<T> await_resume() const {
      if (!slot_->body_active_->load(std::memory_order_acquire))
        throw std::logic_error("组结果句柄已离开主体作用域");
      return std::move(*slot_->outcome_);
    }
  };

  /** @brief 转交唯一消费权，暂未完成时等待子任务释放工作责任。 */
  Awaiter operator co_await() & { return wait({}); }

  /** @brief 右值等待也转交唯一消费权。 */
  Awaiter operator co_await() && { return this->operator co_await(); }

 private:
  template <class>
  friend class BasicTaskGroupContext;
  // GCC 16 合并仅声明的协程友元特化时会丢失协程标记，改由普通访问函数转交等待。
  friend class detail::GroupLifetimeAccess;

  /** @brief 领取唯一结果，支持固定窗口传入已预留的恢复目标。 */
  Awaiter wait(detail::BasicResumeTarget<S> prepared) {
    if (!slot_ || !slot_->body_active_->load(std::memory_order_acquire))
      throw std::logic_error("组结果句柄为空或已离开主体作用域");
    auto slot = std::move(slot_);
    auto ready = slot->ready_->wait(std::move(prepared));
    return {std::move(slot), std::move(ready)};
  }

  explicit ScopedJoinHandle(std::shared_ptr<detail::GroupValueSlot<T, S>> slot) noexcept
      : slot_(std::move(slot)) {}

  std::shared_ptr<detail::GroupValueSlot<T, S>> slot_;
};

namespace detail {
/**
 * @brief 在回收协程帧前保存输出，归还任务组计数后才唤醒结果领取者。
 * @details 归还任务组计数后，只有独立的通知事件继续存活，根协程包装器不再持有组或业务结果。
 */
template <class T, class S>
RootTask task_group_root_task_wrapper(Task<T, S> work,
                                      BasicTaskGroupState<S>* state,
                                      std::shared_ptr<group_child_result_t> metadata,
                                      std::weak_ptr<GroupValueSlot<T, S>> observer,
                                      std::shared_ptr<BasicCompletionEvent<S>> ready) {
  {
    std::optional<TaskOutcome<T>> captured;
    try {
      captured.emplace(co_await SettlingAwaiter<T, S>{std::move(work).operator co_await()});
    } catch (...) {
      captured.emplace(TaskOutcome<T>::from_error(std::current_exception()));
    }
    metadata->status_ = captured->status();
    metadata->exception_ = captured->exception();
    if (auto slot = observer.lock())
      slot->outcome_.emplace(std::move(*captured));
  }

  if (metadata->status_ == TaskOutcomeStatus::ERROR_VALUE)
    state->observe_error();
  metadata.reset();
  state->finish();
  ready->notify();
}

/** @brief 运行主体时沿用主体的静态调度，显式安装新组的停止源。 */
template <class T, class S>
class TaskGroupBodyAwaiter {
 public:
  using SchedulerType = S;

  SettlingAwaiter<T, S> work_;
  const std::shared_ptr<LinkedStopState>& stop_owner_;

  bool await_ready() const noexcept { return work_.await_ready(); }

  template <class Promise>
  std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> parent) {
    return work_.child_.await_suspend_impl(parent, stop_owner_);
  }

  TaskOutcome<T> await_resume() { return work_.await_resume(); }
};
}  // namespace detail

/** @brief 提供组主体词法范围内的任务接纳权限，引用仅在主体完成前有效。 */
template <class S = DefaultScheduler>
class BasicTaskGroupContext {
 public:
  using SchedulerType = S;

  explicit BasicTaskGroupContext(detail::BasicTaskGroupState<S>& state) noexcept : state_(state) {}

  BasicTaskGroupContext(const BasicTaskGroupContext&) = delete;
  BasicTaskGroupContext& operator=(const BasicTaskGroupContext&) = delete;

  /** @brief 接纳并立即投递一个子任务，提交失败抛出并完整回滚接纳。 */
  template <class T>
  ScopedJoinHandle<T, S> spawn_observed(Task<T, S> child) {
    return std::move(*spawn(child, false));
  }

  /** @brief 提前接纳共享工作，订阅等待不可单独取消。 */
  template <class T>
  auto spawn_shared_uncancellable(Task<T, S> child);

  /** @brief 关闭后拒绝新工作，现有句柄在主体退出前仍可领取。 */
  void close() { state_.close(); }

  /** @brief 向组内工作请求协作停止。 */
  void request_stop() noexcept { state_.request_stop(); }

  /** @brief 取得此组独立的停止令牌。 */
  std::stop_token stop_token() const noexcept { return state_.stop_owner_->source_.get_token(); }

 private:
  friend class detail::GroupLifetimeAccess;

  template <class T, class Scheduler>
  friend Task<std::vector<TaskOutcome<T>>, Scheduler> detail::join_limited_body(
      BasicTaskGroupContext<Scheduler>&, std::size_t, std::vector<Task<T, Scheduler>>);

  /** @brief 仅在组尚未收到停止请求时接纳，停止拒绝时保持输入任务所有权。 */
  template <class T>
  std::optional<ScopedJoinHandle<T, S>> try_spawn_observed(Task<T, S>& child) {
    return spawn(child, true);
  }

  template <class T>
  std::optional<ScopedJoinHandle<T, S>> spawn(Task<T, S>& child, bool stop_sensitive) {
    if (!detail::current_scheduler_matches(state_.scheduler_))
      throw std::logic_error("启动组子任务需要组所在的调度器");
    auto metadata = state_.admit(stop_sensitive);
    if (!metadata)
      return std::nullopt;
    try {
      auto result = std::make_shared<detail::GroupValueSlot<T, S>>(state_.body_active_);
      auto root = detail::task_group_root_task_wrapper<T, S>(
          std::move(child), &state_, metadata, std::weak_ptr{result}, result->ready_);
      auto context = state_.parent_;
      context.stop_token_ = stop_token();
      context.cancellation_owner_ = state_.stop_owner_;
      root.set_context(std::move(context));
      if (state_.parent_.scope_)
        state_.parent_.scope_->add();
      detail::schedule_task(
          std::move(root), state_.scheduler_, state_.parent_.scope_, state_.lifetime_);
      return ScopedJoinHandle<T, S>{std::move(result)};
    } catch (...) {
      state_.rollback(metadata);
      throw;
    }
  }

  detail::BasicTaskGroupState<S>& state_;
};

namespace detail {
/** @brief 为组合器提供任务组生命周期与结果领取的内部访问。 */
class GroupLifetimeAccess {
 public:
  template <class T, class S>
  static auto wait(ScopedJoinHandle<T, S>& handle, BasicResumeTarget<S>&& prepared) {
    return handle.wait(std::move(prepared));
  }

  template <class S>
  static BasicTaskGroupState<S>& state(BasicTaskGroupContext<S>& group) noexcept {
    return group.state_;
  }

  template <class S>
  static void schedule_task(BasicTaskGroupContext<S>& group,
                            RootTask root,
                            const std::shared_ptr<LinkedStopState>& stop) {
    auto& owner = group.state_;
    if (!current_scheduler_matches(owner.scheduler_))
      throw std::logic_error("启动组内竞速需要组所在的调度器");
    auto context = owner.parent_;
    context.stop_token_ = stop->source_.get_token();
    context.cancellation_owner_ = stop;
    root.set_context(std::move(context));
    owner.admit_lifetime();
    if (owner.parent_.scope_)
      owner.parent_.scope_->add();
    try {
      ::faio::detail::schedule_task(
          std::move(root), owner.scheduler_, owner.parent_.scope_, owner.lifetime_);
    } catch (...) {
      owner.finish();
      throw;
    }
  }
};
}  // namespace detail

using TaskGroupContext = BasicTaskGroupContext<>;

/**
 * @brief 惰性地启动主体，关闭接纳后排空所有已接纳任务，再交付结果。
 * @details 只有主体的词法范围可使用组视图与消费句柄。丢弃句柄不会停止工作或掩盖异常。
 * 主体应在组所在调度器内使用视图，并负责在主体结束前收回任何共享的视图引用。
 * 组内子任务不得借用在主体返回前已析构的局部值；组返回前持续有效的数据可在子任务中借用。
 * 若调用者把句柄存到主体之外，主体结束后拒绝领取；仍保存的句柄可延长其结果槽的寿命。
 */
template <class S = DefaultScheduler,
          class BodyType,
          class WorkType = std::invoke_result_t<BodyType&, BasicTaskGroupContext<S>&>,
          class T = typename WorkType::value_type>
  requires std::same_as<WorkType, Task<T, S>>
Task<group_result_t<T>, S> task_group(group_options_t options, BodyType body) {
  auto scheduler = co_await this_coro::scheduler();
  auto drain_target = detail::capture_current_resume_target<S>();
  detail::BasicTaskGroupState<S> state{scheduler, detail::capture_task_context(), options};
  BasicTaskGroupContext<S> context{state};
  std::optional<TaskOutcome<T>> result;
  try {
    auto work = std::invoke(body, context);
    result.emplace(co_await detail::TaskGroupBodyAwaiter<T, S>{
        {std::move(work).operator co_await()}, state.stop_owner_});
  } catch (...) {
    result.emplace(TaskOutcome<T>::from_error(std::current_exception()));
  }
  state.close_body();
  if (result->status() == TaskOutcomeStatus::ERROR_VALUE)
    state.observe_error();
  state.finish();
  co_await state.completion_.wait(std::move(drain_target));
  co_return group_result_t<T>{std::move(*result), state.collect()};
}

/** @brief 使用默认 fail-fast 策略运行组。 */
template <class S = DefaultScheduler, class BodyType>
auto task_group(BodyType body) {
  return task_group<S>(group_options_t{}, std::move(body));
}
}  // namespace faio
