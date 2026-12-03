/**
 * @file faio/detail/coroutine/composition/with_cleanup.hpp
 * @brief 提供任务体与独立停止上下文中的异步清理组合。
 */
#pragma once

#include "faio/detail/common/cancellation.hpp"
#include "faio/detail/coroutine/composition/settle.hpp"
#include "faio/detail/coroutine/context/context_scope.hpp"
#include "faio/detail/coroutine/lifecycle/policy.hpp"
#include <concepts>
#include <coroutine>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <type_traits>
#include <utility>

namespace faio {
/** @brief 任务体退出和清理均产生异常，按发生阶段分别保留原异常。 */
class CleanupError : public std::exception {
 public:
  /** @brief 保存任务体与清理的原始异常。 */
  CleanupError(std::exception_ptr primary, std::exception_ptr secondary) noexcept
      : primary_(std::move(primary)), secondary_(std::move(secondary)) {}

  /** @brief 任务体的失败或协作取消异常。 */
  std::exception_ptr primary() const noexcept { return primary_; }

  /** @brief 清理工厂或清理任务的异常。 */
  std::exception_ptr secondary() const noexcept { return secondary_; }

  /** @brief 返回双失败的简要说明。 */
  const char* what() const noexcept override { return "任务体和清理均失败"; }

 private:
  std::exception_ptr primary_;    ///< 任务体的原始退出异常。
  std::exception_ptr secondary_;  ///< 清理的原始退出异常。
};

namespace detail {
/** @brief 等待清理任务，在交接续体前安装独立的停止状态。 */
template <class S>
class CleanupAwaiter {
 public:
  using SchedulerType = S;

  typename Task<void, S>::Awaiter child_;        ///< 清理帧的唯一所有者。
  std::shared_ptr<LinkedStopState> stop_owner_;  ///< 清理任务及其后代使用的停止源。

  /** @brief 沿用原生任务的就绪判定。 */
  bool await_ready() const noexcept { return child_.await_ready(); }

  /** @brief 保留父续体、原有调度策略和上下文，只替换清理子任务的停止状态。 */
  template <class Parent>
  std::coroutine_handle<> await_suspend(std::coroutine_handle<Parent> parent) {
    return child_.await_suspend_impl(parent, stop_owner_);
  }

  /** @brief 采用原生结果消费与清理帧回收协议，传播清理异常。 */
  void await_resume() { child_.await_resume(); }
};

/** @brief 将结果状态转换为退出记录，供清理回调在整个等待期间借用。 */
template <class T>
task_exit_t cleanup_body_exit(const TaskOutcome<T>& outcome) noexcept {
  switch (outcome.status()) {
    case TaskOutcomeStatus::VALUE:
      return {};
    case TaskOutcomeStatus::ERROR_VALUE:
      return {task_exit_t::Kind::FAILED, outcome.exception()};
    case TaskOutcomeStatus::STOPPED:
      return {task_exit_t::Kind::CANCELLED, outcome.exception()};
  }
  std::terminate();
}

/** @brief 同步调用清理工厂，在返回清理任务前销毁线程上下文守卫。 */
template <class Cleanup>
auto invoke_cleanup_factory(Cleanup& cleanup,
                            const task_exit_t& exit,
                            const std::shared_ptr<LinkedStopState>& stop_owner) {
  auto context = capture_task_context();
  context.stop_token_ = stop_owner->source_.get_token();
  context.cancellation_owner_ = stop_owner;
  ScopedTaskContext active{context};
  return std::invoke(cleanup, exit);
}
}  // namespace detail

/**
 * @brief 惰性执行任务体，并在同一任务边界内等待清理恰好执行一次。
 * @details 清理工厂及其任务使用新建的独立停止源。清理任务可以挂起和等待异步操作。
 * 发生双失败时抛 cleanup_error；只有一侧失败时传播该侧原异常。清理完成后才交付结果。
 * 清理完成后向等待方交付值时发生的移动异常按原生 task 规则传播，清理只观察已完成的任务体。
 * 同步主体工厂抛出 operation_cancelled 时，仅在主体有效令牌已收到请求时记录取消。
 * 清理工厂收到的退出记录只借用到清理任务退出，需排空借用该记录的后代。
 * @param body 启动时调用的任务体工厂。
 * @param cleanup 接收任务体退出记录并返回同静态调度器 task<void, S> 的清理工厂。
 */
template <class BodyType, class Cleanup, class WorkType = std::invoke_result_t<BodyType&>>
  requires std::same_as<WorkType,
                        Task<typename WorkType::value_type, typename WorkType::SchedulerType>>
           && std::same_as<std::invoke_result_t<Cleanup&, const task_exit_t&>,
                           Task<void, typename WorkType::SchedulerType>>
WorkType with_cleanup(BodyType body, Cleanup cleanup) {
  using T = typename WorkType::value_type;
  using S = typename WorkType::SchedulerType;
  const auto cleanup_stop = std::make_shared<detail::LinkedStopState>(std::stop_token{}, nullptr);

  const auto body_stop = co_await this_coro::stop_token();
  std::optional<TaskOutcome<T>> result;
  task_exit_t exit;
  try {
    auto work = std::invoke(body);
    result.emplace(co_await detail::SettlingAwaiter<T, S>{std::move(work).operator co_await()});
    exit = detail::cleanup_body_exit(*result);
  } catch (const OperationCancelled&) {
    const auto status =
        body_stop.stop_requested() ? task_exit_t::Kind::CANCELLED : task_exit_t::Kind::FAILED;
    exit = {status, std::current_exception()};
  } catch (...) {
    exit = {task_exit_t::Kind::FAILED, std::current_exception()};
  }

  try {
    auto work = detail::invoke_cleanup_factory(cleanup, std::as_const(exit), cleanup_stop);
    co_await detail::CleanupAwaiter<S>{std::move(work).operator co_await(), cleanup_stop};
  } catch (...) {
    if (exit.exception_)
      throw CleanupError(exit.exception_, std::current_exception());
    throw;
  }

  if (exit.exception_)
    std::rethrow_exception(exit.exception_);
  if constexpr (std::is_void_v<T>)
    co_return;
  else
    co_return result->take_value();
}
}  // namespace faio
