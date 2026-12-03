/**
 * @file faio/detail/coroutine/composition/complete_before.hpp
 * @brief 通过惰性触发任务决定是否截止，并等待工作任务和触发任务全部退出。
 */
#pragma once

#include "faio/detail/coroutine/composition/task_group.hpp"
#include "faio/detail/coroutine/composition/with_stop_token.hpp"
#include <atomic>
#include <cstddef>
#include <exception>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <utility>
#include <variant>

namespace faio {
/** @brief 截止组合的互斥终态，分别记录工作和触发器的错误。 */
enum class DeadlineStatus { VALUE, WORK_ERROR, TRIGGER_ERROR, DEADLINE, STOPPED };

namespace detail {
template <class T>
class DeadlineRace;
}

/** @brief 拥有截止组合的唯一结果消费权。 */
template <class T>
class [[nodiscard]] DeadlineOutcome {
 public:
  DeadlineOutcome(DeadlineOutcome&&) noexcept = default;

  DeadlineOutcome(const DeadlineOutcome&) = delete;
  DeadlineOutcome& operator=(const DeadlineOutcome&) = delete;
  DeadlineOutcome& operator=(DeadlineOutcome&&) = delete;

  /** @brief 根据胜出分支及其实际终态查询结果，领取值后仍可查询。 */
  DeadlineStatus status() const noexcept {
    if (const auto* work = std::get_if<0>(&winner_)) {
      if (work->status() == TaskOutcomeStatus::VALUE)
        return DeadlineStatus::VALUE;
      if (work->status() == TaskOutcomeStatus::ERROR_VALUE)
        return DeadlineStatus::WORK_ERROR;
    } else {
      const auto& trigger = std::get<1>(winner_);
      if (trigger.status() == TaskOutcomeStatus::VALUE)
        return DeadlineStatus::DEADLINE;
      if (trigger.status() == TaskOutcomeStatus::ERROR_VALUE)
        return DeadlineStatus::TRIGGER_ERROR;
    }
    return DeadlineStatus::STOPPED;
  }

  /** @brief 返回错误或停止关联的异常，工作成功或截止时为空。 */
  std::exception_ptr exception() const noexcept {
    return std::visit([](const auto& outcome) { return outcome.exception(); }, winner_);
  }

  /** @brief 领取一次成功的工作结果。 */
  T take_value() {
    auto* work = std::get_if<0>(&winner_);
    if (!work)
      throw std::logic_error("截止组合没有可领取的工作结果");
    return work->take_value();
  }

 private:
  friend class detail::DeadlineRace<T>;

  template <std::size_t I, class U>
  explicit DeadlineOutcome(std::in_place_index_t<I> index, TaskOutcome<U>&& outcome) noexcept
      : winner_(index, std::move(outcome)) {}

  std::variant<TaskOutcome<T>, TaskOutcome<void>> winner_;
};

namespace detail {
enum class DeadlineBranchId { NONE, WORK, TRIGGER };

/** @brief 两条分支使用独立输出槽，排空后由调用方领取胜出结果。 */
template <class T>
class DeadlineRace {
 public:
  std::stop_source stop_;
  std::atomic<DeadlineBranchId> winner_{DeadlineBranchId::NONE};
  std::optional<TaskOutcome<T>> work_;
  std::optional<TaskOutcome<void>> trigger_;

  /** @brief 终态构造完成后竞争胜出权，仅胜出分支请求同组停止。 */
  void publish(DeadlineBranchId branch) noexcept {
    auto expected = DeadlineBranchId::NONE;
    if (winner_.compare_exchange_strong(expected, branch, std::memory_order_acq_rel))
      stop_.request_stop();
  }

  /** @brief 只在两个分支均已退出后移动胜出槽。 */
  DeadlineOutcome<T> take_winner() {
    switch (winner_.load(std::memory_order_acquire)) {
      case DeadlineBranchId::WORK:
        return DeadlineOutcome<T>{std::in_place_index<0>, std::move(*work_)};
      case DeadlineBranchId::TRIGGER:
        return DeadlineOutcome<T>{std::in_place_index<1>, std::move(*trigger_)};
      case DeadlineBranchId::NONE:
        throw std::logic_error("截止组合结束时没有已发布的分支终态");
    }
    std::terminate();
  }
};

/** @brief 观察并发布任务的实际终态；连接停止源或取得值时发生的失败记为当前分支的错误。 */
template <class U, class S, class T>
Task<void, S> run_deadline_branch(Task<U, S> work,
                                  std::optional<TaskOutcome<U>>& outcome,
                                  DeadlineRace<T>& race,
                                  DeadlineBranchId branch) {
  try {
    outcome.emplace(co_await WithStopTokenAwaiter<U, S, true>{{std::move(work).operator co_await()},
                                                              race.stop_.get_token()});
  } catch (...) {
    outcome.emplace(TaskOutcome<U>::from_error(std::current_exception()));
  }
  race.publish(branch);
}
}  // namespace detail

/**
 * @brief 等待工作或触发任务的首个终态，并在排空双方后交付结果。
 * @details 触发任务先成功完成时返回 deadline，先抛出异常时返回 trigger_error。
 * 任一分支先以协作停止结束时返回 stopped。父级停止请求转发给双方，最先实际发布的终态决定结果。
 * 分支胜出后向双方请求停止；其余分支仍须完成自身清理，双方全部退出后才向调用者交付结果。
 * @param work 需要等待并判断是否截止的工作任务。
 * @param trigger 成功完成时触发截止的惰性任务。
 * @details 建立任务组或接纳分支失败时，排空已接纳工作后传播原异常。
 */
template <class T, class S>
Task<DeadlineOutcome<T>, S> complete_before(Task<T, S> work, Task<void, S> trigger) {
  detail::DeadlineRace<T> race;
  auto summary = co_await task_group<S>(
      group_options_t{GroupErrorPolicy::COLLECT_ALL},
      [&race, work = std::move(work), trigger = std::move(trigger)](
          BasicTaskGroupContext<S>& group) mutable -> Task<void, S> {
        try {
          (void)group.spawn_observed(detail::run_deadline_branch(
              std::move(work), race.work_, race, detail::DeadlineBranchId::WORK));
          (void)group.spawn_observed(detail::run_deadline_branch(
              std::move(trigger), race.trigger_, race, detail::DeadlineBranchId::TRIGGER));
        } catch (...) {
          race.stop_.request_stop();
          throw;
        }
        co_return;
      });
  summary.body_.value_or_throw();
  co_return race.take_winner();
}
}  // namespace faio
