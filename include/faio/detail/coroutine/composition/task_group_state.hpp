/**
 * @file faio/detail/coroutine/composition/task_group_state.hpp
 * @brief 任务组的接纳、退出状态和独立子结果槽。
 */
#pragma once

#include "faio/detail/coroutine/composition/result.hpp"
#include "faio/detail/coroutine/launch/root_task.hpp"
#include "faio/detail/coroutine/wait/completion_event.hpp"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace faio {
/** @brief 子任务失败后是否对同组工作发出停止请求。 */
enum class GroupErrorPolicy { FAIL_FAST, COLLECT_ALL };

/** @brief 任务组策略，默认在首次观察到错误时发出停止请求。 */
struct group_options_t {
 public:
  GroupErrorPolicy errors_{GroupErrorPolicy::FAIL_FAST};
};

/** @brief 任务组接纳错误。 */
enum class TaskGroupErrc { CLOSED = 1 };

/** @brief 取得任务组错误码所属的类别。 */
inline const std::error_category& task_group_error_category() noexcept {
  class Category final : public std::error_category {
   public:
    const char* name() const noexcept override { return "faio.task_group"; }

    std::string message(int code) const override {
      return code == static_cast<int>(TaskGroupErrc::CLOSED) ? "任务组已关闭接纳"
                                                             : "未知任务组错误";
    }
  };

  static const Category value;
  return value;
}

/** @brief 将任务组接纳错误转换为可比较的错误码。 */
inline std::error_code make_error_code(TaskGroupErrc error) noexcept {
  return {static_cast<int>(error), task_group_error_category()};
}

/** @brief 子任务的终态摘要，按最终接纳顺序保存，不持有成功值。 */
struct group_child_result_t {
 public:
  std::size_t index_{};
  TaskOutcomeStatus status_{};
  std::exception_ptr exception_;
};

/** @brief 已排空的任务组结果，独立持有主体终态及子任务元数据。 */
template <class T>
struct group_result_t {
  TaskOutcome<T> body_;
  std::vector<group_child_result_t> children_;
};

namespace detail {
/** @brief 词法句柄独立持有的单次结果槽。组汇总不共享其业务值。 */
template <class T, class S>
class GroupValueSlot {
 public:
  explicit GroupValueSlot(std::shared_ptr<std::atomic<bool>> body_open)
      : body_active_(std::move(body_open)), ready_(std::make_shared<BasicCompletionEvent<S>>()) {}

  std::shared_ptr<std::atomic<bool>> body_active_;
  std::optional<TaskOutcome<T>> outcome_;
  std::shared_ptr<BasicCompletionEvent<S>> ready_;
};

/** @brief 仅在任务组退出前使用，最后一份工作责任归还后发布排空状态。 */
template <class S>
class BasicTaskGroupState {
 public:
  BasicTaskGroupState(SchedulerRefFor<S> scheduler, task_context_t parent, group_options_t options)
      : scheduler_(scheduler),
        lifetime_(current_task_lifetime()),
        parent_(std::move(parent)),
        stop_owner_(std::make_shared<LinkedStopState>(this->parent_.stop_token_,
                                                      this->parent_.cancellation_owner_)),
        body_active_(std::make_shared<std::atomic<bool>>(true)),
        options_(options) {}

  /** @brief 短暂持锁以登记工作；可选的停止检查仅用于限制并发时补充接纳任务。 */
  std::shared_ptr<group_child_result_t> admit(bool stop_sensitive) {
    std::lock_guard lock(mutex_);
    if (phase_ != Phase::OPEN)
      throw std::system_error(make_error_code(TaskGroupErrc::CLOSED));
    if (stop_sensitive && (stopping_ || stop_owner_->source_.stop_requested()))
      return {};
    auto record = std::make_shared<group_child_result_t>();
    records_.push_back(record);
    ++pending_;
    return record;
  }

  /** @brief 登记由组合自身观察终态的工作，不加入组结果列表。 */
  void admit_lifetime() {
    std::lock_guard lock(mutex_);
    if (phase_ != Phase::OPEN)
      throw std::system_error(make_error_code(TaskGroupErrc::CLOSED));
    ++pending_;
  }

  /** @brief 未发布或提交失败时，从接纳序列中删除记录并归还对应计数。 */
  void rollback(const std::shared_ptr<group_child_result_t>& record) {
    const bool drained = [&] {
      std::lock_guard lock(mutex_);
      const auto found = std::ranges::find(records_, record);
      records_.erase(found);
      return release_locked();
    }();
    if (drained)
      completion_.notify();
  }

  /** @brief 由词法范围内的主体关闭接纳，已登记任务继续排空。 */
  void close() {
    const bool drained = [&] {
      std::lock_guard lock(mutex_);
      if (phase_ == Phase::OPEN)
        phase_ = Phase::CLOSING;
      return mark_drained_locked();
    }();
    if (drained)
      completion_.notify();
  }

  /** @brief 在锁外发出请求，允许停止回调重新进入本组。 */
  void request_stop() noexcept { stop_owner_->source_.request_stop(); }

  /** @brief 记录首个错误后，在锁外广播停止请求。 */
  void observe_error() {
    bool request = false;
    if (options_.errors_ == GroupErrorPolicy::FAIL_FAST) {
      std::lock_guard lock(mutex_);
      request = !std::exchange(stopping_, true);
    }
    if (request)
      request_stop();
  }

  /** @brief 主体退出时撤销接纳及消费权限，主体所占计数保留到退出处理完成。 */
  void close_body() {
    body_active_->store(false, std::memory_order_release);
    close();
  }

  /** @brief 结束此工作持有的业务和组访问责任，并归还计数。 */
  void finish() {
    const bool drained = [&] {
      std::lock_guard lock(mutex_);
      return release_locked();
    }();
    if (drained)
      completion_.notify();
  }

  /** @brief 排空后按接纳顺序取出元数据，压缩未发布的接纳项。 */
  std::vector<group_child_result_t> collect() {
    std::vector<group_child_result_t> results;
    results.reserve(records_.size());
    for (auto& record : records_) {
      record->index_ = results.size();
      results.push_back(std::move(*record));
    }
    return results;
  }

  const SchedulerRefFor<S> scheduler_;
  const TaskLifetimeRef lifetime_;
  const task_context_t parent_;
  const std::shared_ptr<LinkedStopState> stop_owner_;
  const std::shared_ptr<std::atomic<bool>> body_active_;
  BasicCompletionEvent<S> completion_;

 private:
  enum class Phase { OPEN, CLOSING, DRAINED };

  bool release_locked() noexcept {
    --pending_;
    return mark_drained_locked();
  }

  bool mark_drained_locked() noexcept {
    if (phase_ != Phase::CLOSING || pending_ != 0)
      return false;
    phase_ = Phase::DRAINED;
    return true;
  }

  const group_options_t options_;
  std::mutex mutex_;
  Phase phase_{Phase::OPEN};
  std::size_t pending_{1};  ///< 主体占用初始计数，确保其返回前任务组不会被视为已排空。
  bool stopping_{};
  std::vector<std::shared_ptr<group_child_result_t>> records_;
};
}  // namespace detail
}  // namespace faio
