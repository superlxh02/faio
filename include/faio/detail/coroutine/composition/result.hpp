/**
 * @file faio/detail/coroutine/composition/result.hpp
 * @brief 协程并发组合的结果类型，保存各任务的状态。
 */
#pragma once

#include "faio/detail/common/cancellation.hpp"
#include <concepts>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

namespace faio::detail {
/** @brief 统一结果存储类型：void 用 monostate 表示正常完成，其余类型保存用户值。 */
template <class T>
using HandleValue = std::conditional_t<std::is_void_v<T>, std::monostate, T>;

/** @brief 并发组合的 void 分支以 monostate 保留参数位置。 */
template <class T>
using JoinedValue = std::conditional_t<std::is_void_v<T>, std::monostate, T>;
}  // namespace faio::detail

namespace faio {
/** @brief 工作发布的互斥终态，void 正常完成也使用 value。 */
enum class TaskOutcomeStatus { VALUE, ERROR_VALUE, STOPPED };

/** @brief 区分已运行任务的停止和因停止而从未接纳的任务。 */
enum class TaskStopReason { REQUESTED, NOT_STARTED };

/**
 * @brief 拥有任务的终态及单次值消费权。
 * @details 即使领取结果时移动 T 抛出异常，终态仍保持 value，消费权也视为已使用。
 * 值可无异常移动时直接保存。否则构造结果时单独分配 T，使发布后的结果转交不再移动 T。
 */
template <class T>
class [[nodiscard]] TaskOutcome {
  static_assert(std::is_void_v<T>
                    || (std::is_object_v<T> && !std::is_array_v<T>
                        && std::is_move_constructible_v<T>),
                "task_outcome<T> requires void or a move-constructible value type");

  using value_type = detail::HandleValue<T>;
  static constexpr bool stores_indirectly = !std::is_nothrow_move_constructible_v<value_type>;

  /** @brief 独立保存移动时可能抛出异常的值，转交结果时只移动其所有者。 */
  class OwnedValue {
   public:
    template <class U>
    explicit OwnedValue(U&& source) : value_(std::forward<U>(source)) {}

    value_type value_;
  };

  using StoredValue =
      std::conditional_t<stores_indirectly, std::unique_ptr<OwnedValue>, value_type>;

  class ValueSlot {
   public:
    template <class... Args>
      requires(!stores_indirectly)
    explicit ValueSlot(std::in_place_t, Args&&... args)
        : payload_(std::in_place, std::forward<Args>(args)...) {}

    template <class U>
      requires stores_indirectly
    explicit ValueSlot(std::in_place_t, U&& value)
        : payload_(std::in_place, std::make_unique<OwnedValue>(std::forward<U>(value))) {}

    ValueSlot(ValueSlot&& source) noexcept : consumed_(std::exchange(source.consumed_, true)) {
      if (!consumed_)
        payload_.emplace(std::move(*source.payload_));
    }

    std::optional<StoredValue> payload_{};
    bool consumed_{};
  };

  class FailureSlot {
   public:
    FailureSlot(TaskOutcomeStatus terminal, TaskStopReason stop, std::exception_ptr cause) noexcept
        : status_(terminal), reason_(stop), exception_(std::move(cause)) {}

    /** @brief 复制异常引用，使源结果在移动后仍可读取已发布的终态元数据。 */
    FailureSlot(const FailureSlot&) noexcept = default;

    TaskOutcomeStatus status_;
    TaskStopReason reason_;
    std::exception_ptr exception_;
  };

 public:
  /** @brief 构造成功结果，在发布前完成值的构造和可能的分配。 */
  template <class U>
    requires(!std::is_void_v<T> && std::constructible_from<T, U &&>)
  static TaskOutcome from_value(U&& value) {
    return TaskOutcome(std::in_place, std::forward<U>(value));
  }

  /** @brief 构造无值任务的正常终态，不分配存储。 */
  static TaskOutcome from_value() noexcept
    requires std::is_void_v<T>
  {
    return TaskOutcome(std::in_place);
  }

  /** @brief 保存已发布的失败异常。 */
  static TaskOutcome from_error(std::exception_ptr exception) {
    if (!exception)
      throw std::invalid_argument("task_outcome 的 error 终态需要异常");
    return TaskOutcome(
        TaskOutcomeStatus::ERROR_VALUE, TaskStopReason::REQUESTED, std::move(exception));
  }

  /** @brief 保存停止终态及可选的原异常。 */
  static TaskOutcome from_stopped(std::exception_ptr exception = {}) noexcept {
    return from_stopped(TaskStopReason::REQUESTED, std::move(exception));
  }

  /** @brief 保存显式停止原因及可选的原异常。 */
  template <class Reason>
    requires std::same_as<Reason, TaskStopReason>
  static TaskOutcome from_stopped(Reason reason, std::exception_ptr exception = {}) noexcept {
    return TaskOutcome(TaskOutcomeStatus::STOPPED, reason, std::move(exception));
  }

  /** @brief 转交结果及其唯一消费权，保留源结果的终态。 */
  TaskOutcome(TaskOutcome&&) noexcept = default;

  TaskOutcome(const TaskOutcome&) = delete;
  TaskOutcome& operator=(const TaskOutcome&) = delete;
  TaskOutcome& operator=(TaskOutcome&&) = delete;

  /** @brief 查询已发布的终态，领取值后仍可查询。 */
  TaskOutcomeStatus status() const noexcept {
    if (const auto* failure = std::get_if<FailureSlot>(&storage_))
      return failure->status_;
    return TaskOutcomeStatus::VALUE;
  }

  /** @brief 查询停止原因，成功和失败终态返回空。 */
  std::optional<TaskStopReason> stop_reason() const noexcept {
    const auto* failure = std::get_if<FailureSlot>(&storage_);
    if (failure && failure->status_ == TaskOutcomeStatus::STOPPED)
      return failure->reason_;
    return std::nullopt;
  }

  /** @brief 查询失败异常或停止附带的异常，成功和无原异常的停止返回空。 */
  std::exception_ptr exception() const noexcept {
    if (const auto* failure = std::get_if<FailureSlot>(&storage_))
      return failure->exception_;
    return {};
  }

  /** @brief 领取一次成功值；非成功终态或消费权已用完时抛出逻辑错误。 */
  T take_value() {
    auto* slot = std::get_if<ValueSlot>(&storage_);
    if (!slot || std::exchange(slot->consumed_, true))
      throw std::logic_error("task_outcome 没有可领取的成功值");
    if constexpr (!std::is_void_v<T>) {
      if constexpr (stores_indirectly)
        return std::move((*slot->payload_)->value_);
      else
        return std::move(*slot->payload_);
    }
  }

  /** @brief 领取成功值或重抛原异常；停止没有原异常时抛出 operation_cancelled。 */
  T value_or_throw() {
    if (status() == TaskOutcomeStatus::VALUE)
      return take_value();
    if (auto cause = exception())
      std::rethrow_exception(std::move(cause));
    throw OperationCancelled{};
  }

 private:
  template <class... Args>
  explicit TaskOutcome(std::in_place_t, Args&&... args)
      : storage_(std::in_place_type<ValueSlot>, std::in_place, std::forward<Args>(args)...) {}

  TaskOutcome(TaskOutcomeStatus status,
              TaskStopReason reason,
              std::exception_ptr exception) noexcept
      : storage_(std::in_place_type<FailureSlot>, status, reason, std::move(exception)) {}

  std::variant<ValueSlot, FailureSlot> storage_;
};
}  // namespace faio
