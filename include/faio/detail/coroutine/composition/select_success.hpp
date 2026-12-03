/**
 * @file faio/detail/coroutine/composition/select_success.hpp
 * @brief 选出最先发布成功终态的分支，排空后交付结果；全部失败时按输入顺序汇总。
 */
#pragma once

#include "faio/detail/coroutine/composition/settle.hpp"
#include "faio/detail/coroutine/launch/root_task.hpp"
#include "faio/detail/coroutine/wait/completion_event.hpp"
#include <atomic>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace faio {
/** @brief 未取得任何成功结果时，按输入位置保存单个分支的失败或停止。 */
struct branch_failure_t {
 public:
  std::size_t index_;                          ///< 分支在原始输入中的位置。
  TaskOutcomeStatus status_;                   ///< error 或 stopped。
  std::exception_ptr exception_;               ///< 原异常，停止可无原异常。
  std::optional<TaskStopReason> stop_reason_;  ///< 停止原因，错误时为空。
};

/** @brief 成功时同时保存赢家下标和值，否则保存按输入位置排列的失败和停止。 */
template <class... Ts>
struct select_success_result_t {
  using VariantType = std::variant<detail::JoinedValue<Ts>...>;

  std::optional<std::size_t> winner_index_;  ///< 成功分支在原始输入中的位置。
  std::optional<VariantType> value_;         ///< 用同一 variant 下标读取结果，void 用 monostate。
  std::vector<branch_failure_t> failures_;   ///< 只有所有分支均未成功时才填充。
};

namespace detail {
/** @brief 父协程拥有各分支槽和排空状态，子分支仅在承担工作责任期间借用。 */
template <class S, class... Ts>
class SelectSuccessState {
 public:
  std::tuple<std::optional<TaskOutcome<Ts>>...> outcomes_;  ///< 各分支独占构造自己的结果槽。
  std::atomic<std::size_t> winner_{sizeof...(Ts)};          ///< 哨兵表示尚无成功。
  std::atomic<std::size_t> pending_{1};                     ///< 启动过程额外占用一个计数。
  BasicCompletionEvent<S> drained_;                         ///< 已接纳的业务帧全部归还。
  std::shared_ptr<LinkedStopState> stop_;                   ///< 保留父子停止连接。

  /** @brief 沿用现有链接停止源，父请求只向分支传播。 */
  explicit SelectSuccessState(const task_context_t& parent)
      : stop_(std::make_shared<LinkedStopState>(parent.stop_token_, parent.cancellation_owner_)) {}

  /** @brief 归还一份工作计数，计数归零时通知已排空。 */
  void finish() {
    if (pending_.fetch_sub(1, std::memory_order_acq_rel) == 1)
      drained_.notify();
  }
};

/** @brief 原生等待协议回收业务协程帧后，对应的成功结果槽才能参与胜出竞争。 */
template <std::size_t I, class T, class S, class... Ts>
RootTask select_success_root_task_wrapper(Task<T, S> work, SelectSuccessState<S, Ts...>* state) {
  auto& outcome = std::get<I>(state->outcomes_);
  try {
    outcome.emplace(co_await SettlingAwaiter<T, S>{std::move(work).operator co_await()});
  } catch (...) {
    outcome.emplace(TaskOutcome<T>::from_error(std::current_exception()));
  }
  if (outcome->status() == TaskOutcomeStatus::VALUE) {
    std::size_t expected = sizeof...(Ts);
    if (state->winner_.compare_exchange_strong(expected, I, std::memory_order_acq_rel))
      state->stop_->source_.request_stop();
    else
      outcome.reset();
  }
  state->finish();
}

/** @brief 初始化分支根并复用已有的投递与失败回滚协议。 */
template <std::size_t I, class T, class S, class... Ts>
void schedule_select_success_task(Task<T, S> work, SelectSuccessState<S, Ts...>& state) {
  const auto scheduler = require_current_scheduler_for<S>();
  auto context = capture_task_context();
  auto* scope = context.scope_;
  context.stop_token_ = state.stop_->source_.get_token();
  context.cancellation_owner_ = state.stop_;
  auto root = select_success_root_task_wrapper<I>(std::move(work), &state);
  root.set_context(std::move(context));
  state.pending_.fetch_add(1, std::memory_order_relaxed);
  if (scope)
    scope->add();
  try {
    schedule_task(std::move(root), scheduler, scope);
  } catch (...) {
    state.finish();
    throw;
  }
}

/** @brief 按输入索引配对分支与结果槽。提交中断时，本函数销毁尚未接纳的参数。 */
template <class S, class... Ts, std::size_t... Is>
void schedule_select_success_tasks(SelectSuccessState<S, Ts...>& state,
                                   std::index_sequence<Is...>,
                                   Task<Ts, S>... work) {
  (schedule_select_success_task<Is>(std::move(work), state), ...);
}

/** @brief 只在已排空后将赢家值移入公开 variant。 */
template <std::size_t I, class T, class Variant>
void take_success_value(std::optional<Variant>& result, TaskOutcome<T>& outcome) {
  if constexpr (std::is_void_v<T>) {
    outcome.take_value();
    result.emplace(std::in_place_index<I>);
  } else {
    result.emplace(std::in_place_index<I>, outcome.take_value());
  }
}

/** @brief 排空后移出赢家结果，全部失败时按索引读取每项终态。 */
template <class S, class... Ts, std::size_t... Is>
select_success_result_t<Ts...> collect_success(SelectSuccessState<S, Ts...>& state,
                                               std::index_sequence<Is...>) {
  select_success_result_t<Ts...> result;
  const auto index = state.winner_.load(std::memory_order_acquire);
  if (index != sizeof...(Ts)) {
    result.winner_index_ = index;
    ((index == Is ? take_success_value<Is>(result.value_, *std::get<Is>(state.outcomes_)) : void()),
     ...);
  } else {
    result.failures_.reserve(sizeof...(Ts));
    (result.failures_.push_back(branch_failure_t{Is,
                                                 std::get<Is>(state.outcomes_)->status(),
                                                 std::get<Is>(state.outcomes_)->exception(),
                                                 std::get<Is>(state.outcomes_)->stop_reason()}),
     ...);
  }
  return result;
}
}  // namespace detail

/**
 * @brief 惰性启动候选，返回先发布成功结果的分支，或全部分支的失败与停止终态。
 * @details 只有成功构造结果槽的分支参加 CAS。分支胜出或父级请求停止时，均只发出协作停止请求，
 * 每个已接纳分支退出后才返回。胜出下标与 variant 对应原输入位置。
 * @param children 交给选择器的至少一个惰性任务。
 * @throws 提交失败时先排空已接纳的分支，再传播原异常。消费赢家值也可能抛出。
 */
template <class S = DefaultScheduler, class... Ts>
  requires(sizeof...(Ts) > 0)
Task<select_success_result_t<Ts...>, S> select_success(Task<Ts, S>... children) {
  auto drain_target = detail::capture_current_resume_target<S>();
  detail::SelectSuccessState<S, Ts...> state{detail::current_task_context()};
  std::exception_ptr launch_error;
  try {
    detail::schedule_select_success_tasks(
        state, std::index_sequence_for<Ts...>{}, std::move(children)...);
  } catch (...) {
    launch_error = std::current_exception();
    state.stop_->source_.request_stop();
  }
  state.finish();
  co_await state.drained_.wait(std::move(drain_target));
  if (launch_error)
    std::rethrow_exception(launch_error);
  co_return detail::collect_success(state, std::index_sequence_for<Ts...>{});
}
}  // namespace faio
