/**
 * @file faio/detail/coroutine/composition/race_in.hpp
 * @brief 返回最先发布的终态，由词法任务组负责排空。
 */
#pragma once

#include "faio/detail/coroutine/composition/task_group.hpp"
#include <array>
#include <tuple>
#include <variant>

namespace faio {
namespace detail {
/** @brief 每个分支只写自己的槽，发布后由结果持有者读取。 */
struct race_loser_error_t {
 public:
  std::exception_ptr error_;
  std::atomic<bool> ready_{};
};
}  // namespace detail

/** @brief 只持有胜出分支的终态；组结束后可通过诊断对象查看其他分支后来发布的错误。 */
template <class... Ts>
class RaceResult {
 public:
  std::size_t index_;
  std::variant<TaskOutcome<Ts>...> outcome_;
  std::shared_ptr<const std::array<detail::race_loser_error_t, sizeof...(Ts)>> diagnostics_;

  /** @brief 查询其他分支后来发布的错误；竞速完成时，未胜出的分支可能仍在执行。 */
  std::exception_ptr loser_error(std::size_t branch) const {
    const auto& slot = diagnostics_->at(branch);
    return slot.ready_.load(std::memory_order_acquire) ? slot.error_ : std::exception_ptr{};
  }
};

namespace detail {
template <class S, class... Ts>
class RaceState {
 public:
  using ErrorArray = std::array<race_loser_error_t, sizeof...(Ts)>;
  std::tuple<std::optional<TaskOutcome<Ts>>...> outcomes_;
  std::atomic<std::size_t> winner_{sizeof...(Ts)};
  ErrorArray errors_{};
  BasicCompletionEvent<S> ready_;
  std::shared_ptr<LinkedStopState> stop_;

  explicit RaceState(const std::shared_ptr<LinkedStopState>& parent)
      : stop_(std::make_shared<LinkedStopState>(parent->source_.get_token(), parent)) {}
};

template <std::size_t I, class T, class S, class... Ts>
RootTask race_root_task_wrapper(Task<T, S> work,
                                BasicTaskGroupState<S>* owner,
                                std::shared_ptr<RaceState<S, Ts...>> state) {
  auto& outcome = std::get<I>(state->outcomes_);
  try {
    outcome.emplace(co_await SettlingAwaiter<T, S>{std::move(work).operator co_await()});
  } catch (...) {
    outcome.emplace(TaskOutcome<T>::from_error(std::current_exception()));
  }
  std::size_t expected = sizeof...(Ts);
  if (state->winner_.compare_exchange_strong(expected, I, std::memory_order_acq_rel)) {
    state->stop_->source_.request_stop();
    state->ready_.notify();
  } else {
    if (outcome->status() == TaskOutcomeStatus::ERROR_VALUE) {
      auto& slot = state->errors_[I];
      slot.error_ = outcome->exception();
      slot.ready_.store(true, std::memory_order_release);
    }
    outcome.reset();
  }
  owner->finish();
}

template <std::size_t I = 0, class S, class... Ts>
RaceResult<Ts...> take_race(const std::shared_ptr<RaceState<S, Ts...>>& state, std::size_t index) {
  if constexpr (I < sizeof...(Ts)) {
    if (index == I)
      return {I,
              std::variant<TaskOutcome<Ts>...>{std::in_place_index<I>,
                                               std::move(*std::get<I>(state->outcomes_))},
              {state, &state->errors_}};
    return take_race<I + 1>(state, index);
  } else {
    std::terminate();
  }
}

template <class S, class... Ts, std::size_t... Is>
void schedule_race_tasks(BasicTaskGroupContext<S>& group,
                         const std::shared_ptr<RaceState<S, Ts...>>& state,
                         std::index_sequence<Is...>,
                         Task<Ts, S>... work) {
  auto* owner = &GroupLifetimeAccess::state(group);
  (GroupLifetimeAccess::schedule_task(
       group, race_root_task_wrapper<Is>(std::move(work), owner, state), state->stop_),
   ...);
}
}  // namespace detail

/**
 * @brief 等待最先发布的终态，再向竞速分支请求停止，由词法任务组负责排空。
 * @details 分支借用的调用方资源必须在整个组退出前保持有效；竞速必须在组主体完成前启动。
 */
template <class S, class... Ts>
  requires(sizeof...(Ts) != 0)
Task<RaceResult<Ts...>, S> race_in(BasicTaskGroupContext<S>& group, Task<Ts, S>... children) {
  auto target = detail::capture_current_resume_target<S>();
  auto state = std::make_shared<detail::RaceState<S, Ts...>>(
      detail::GroupLifetimeAccess::state(group).stop_owner_);
  try {
    detail::schedule_race_tasks(
        group, state, std::index_sequence_for<Ts...>{}, std::move(children)...);
  } catch (...) {
    state->stop_->source_.request_stop();
    throw;
  }
  co_await state->ready_.wait(std::move(target));
  co_return detail::take_race(state, state->winner_.load(std::memory_order_acquire));
}
}  // namespace faio
