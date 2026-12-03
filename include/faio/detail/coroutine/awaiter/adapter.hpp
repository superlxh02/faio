/**
 * @file faio/detail/coroutine/awaiter/adapter.hpp
 * @brief 标准协程等待器、显式工厂和 CRTP 适配接口。
 */
#ifndef FAIO_DETAIL_COROUTINE_AWAITER_ADAPTER_HPP
#define FAIO_DETAIL_COROUTINE_AWAITER_ADAPTER_HPP

#include "faio/detail/coroutine/context/current_context.hpp"
#include "faio/detail/coroutine/awaiter/operation.hpp"
#include "faio/detail/coroutine/awaiter/completion.hpp"
#include "faio/detail/coroutine/context/task_context.hpp"
#include <stdexcept>

namespace faio {
/**
 * @brief 拥有用户操作的一次性等待器；构造、移动和调度器重绑定均不启动操作。
 * 挂起期间不得从外部销毁父协程。借用的资源必须从实际异步操作开始一直有效到 complete 调用。
 */
template <class Operation, class S = DefaultScheduler>
class CoroutineAwaiter {
  using StateType = detail::CustomAwaiterState<Operation>;

 public:
  using SchedulerType = S;
  using CompletionType = detail::AwaiterCompletion<Operation, S>;
  static_assert(await_operation_for<Operation, CompletionType>,
                "操作需要 noexcept void on_suspend(completion) 和返回 void/非引用值的 on_resume()");
  using ResultType = decltype(std::declval<Operation&&>().on_resume());

  /** @brief 构造等待器，接管操作状态。 */
  template <class O>
    requires std::constructible_from<Operation, O&&>
  explicit CoroutineAwaiter(O&& operation)
      : state_(std::make_shared<StateType>(std::forward<O>(operation))) {}

  /** @brief 禁止复制等待器。 */
  CoroutineAwaiter(const CoroutineAwaiter&) = delete;
  /** @brief 禁止复制赋值。 */
  CoroutineAwaiter& operator=(const CoroutineAwaiter&) = delete;
  /** @brief 移动等待器。 */
  CoroutineAwaiter(CoroutineAwaiter&&) noexcept = default;
  /** @brief 移动赋值。 */
  CoroutineAwaiter& operator=(CoroutineAwaiter&&) noexcept = default;

  /** @brief 绑定等待器的静态恢复调度器。 */
  template <class Target>
  auto rebind_scheduler(SchedulerRefFor<Target> scheduler) & {
    if (!state_ || state_->gate_.load(std::memory_order_acquire) != StateType::IDLE)
      throw std::logic_error("不能重新绑定已使用的用户等待器");
    return CoroutineAwaiter<Operation, Target>{std::exchange(state_, {}), scheduler};
  }

  /** @brief 绑定等待器的静态恢复调度器。 */
  template <class Target>
  auto rebind_scheduler(SchedulerRefFor<Target> scheduler) && {
    return this->template rebind_scheduler<Target>(scheduler);
  }

  /** @brief 检查等待条件是否已满足。 */
  bool await_ready() const noexcept { return false; }

  /** @brief 登记挂起协程的恢复路径。 */
  template <class Promise>
    requires detail::custom_awaiter_matching_scheduler<S, Promise>
  bool await_suspend(std::coroutine_handle<Promise> continuation) {
    auto state = state_;
    if (!state)
      throw std::logic_error("用户等待器只能等待一次");
    auto scheduler = scheduler_;
    if constexpr (detail::has_task_scheduler_type<Promise>)
      scheduler = detail::require_current_scheduler_for<S>();
    else if (!scheduler)
      scheduler = detail::current_scheduler_for<S>();
    if (!scheduler)
      throw std::logic_error("用户等待器需要有效的静态调度器");
    const auto target = detail::capture_resume_target(scheduler);

    unsigned char idle = StateType::IDLE;
    if (!state->gate_.compare_exchange_strong(
            idle, StateType::REGISTERING_AWAITER, std::memory_order_acq_rel))
      throw std::logic_error("用户等待器只能等待一次");

    const bool matching_thread = detail::current_scheduler_matches(scheduler);
    auto* scope = matching_thread ? ::faio::detail::current_task_context().scope_ : nullptr;
    state->stop_ =
        matching_thread ? ::faio::detail::current_task_context().stop_token_ : std::stop_token{};
    constexpr bool has_parent_context =
        requires {
          { continuation.promise().context_.scope_ } -> std::same_as<detail::TaskTracker*&>;
          { continuation.promise().context_.stop_token_ } -> std::same_as<std::stop_token&>;
        } && detail::has_task_scheduler_type<Promise>
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
        && detail::execution_awaiter_context<Promise>
#endif
        ;
    if constexpr (has_parent_context) {
      scope = continuation.promise().context_.scope_;
      state->stop_ = continuation.promise().context_.stop_token_;
    }
    state->lifetime_.capture(
        scope,
        matching_thread ? detail::current_task_lifetime() : TaskLifetimeRef{}
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
        ,
        detail::awaiter_execution_scope<has_parent_context>(continuation, matching_thread)
#endif
    );

    state->operation_.on_suspend(CompletionType{state, target, continuation});
    unsigned char registering = StateType::REGISTERING_AWAITER;
    return state->gate_.compare_exchange_strong(
        registering, StateType::SUSPENDED, std::memory_order_acq_rel);
  }

  /** @brief 取得等待结果。 */
  decltype(auto) await_resume() {
    auto state = std::exchange(state_, {});
    if (!state || state->gate_.load(std::memory_order_acquire) != StateType::COMPLETED)
      throw std::logic_error("用户等待器尚未完成或已经被消费");
    return std::move(state->operation_).on_resume();
  }

 private:
  template <class, class>
  friend class CoroutineAwaiter;

  /** @brief 构造等待器，接管操作状态。 */
  CoroutineAwaiter(std::shared_ptr<StateType> state, SchedulerRefFor<S> scheduler) noexcept
      : state_(std::move(state)), scheduler_(scheduler) {}

  std::shared_ptr<StateType> state_;
  SchedulerRefFor<S> scheduler_;
};

/** @brief 按值持有满足两阶段协议的用户类对象，结果类型由 on_resume 推导。 */
template <class Operation>
  requires await_operation<Operation>
           && std::constructible_from<std::remove_cvref_t<Operation>, Operation&&>
[[nodiscard]] auto make_awaiter(Operation&& operation) {
  return CoroutineAwaiter<std::remove_cvref_t<Operation>>{std::forward<Operation>(operation)};
}

/** @brief 可选的无状态 CRTP 适配接口；仅接受右值，所有路径共用 make_awaiter。 */
template <class Derived>
class AwaiterFacade {
 public:
  /** @brief 构造协程等待适配器。 */
  [[nodiscard]] auto awaiter(this Derived&& self) { return faio::make_awaiter(std::move(self)); }

  /** @brief 构造协程等待器。 */
  [[nodiscard]] auto operator co_await(this Derived&& self) {
    return faio::make_awaiter(std::move(self));
  }

  /** @brief task 在 operator co_await 转换之前选择调度器；直接等待派生类也必须保留 S。 */
  template <class Target>
  auto rebind_scheduler(this Derived&& self, SchedulerRefFor<Target> scheduler) {
    return faio::make_awaiter(std::move(self)).template rebind_scheduler<Target>(scheduler);
  }
};
}  // namespace faio

#endif
