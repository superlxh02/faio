/**
 * @file faio/detail/io/service/start_options.hpp
 * @brief 窄服务启动的等待语义、责任交接及截止时间适配。
 */
#pragma once
#include "faio/detail/io/protocol/completion.hpp"
#include <chrono>
#include <optional>
#include <utility>

namespace faio::io::detail {
/** @brief 上层指定是否允许等待下一项，不选择具体执行后端。 */
enum class WaitMode { WAIT, NOWAIT };

/** @brief 同步服务入口明确区分无副作用拒绝和已经执行的最终结果。 */
template <class T>
struct service_result_t {
  StartDisposition disposition_{StartDisposition::REJECTED};
  Expected<T> result_;
};

/** @brief 同步完成或拒绝只保存独立结果，不留下节点和缓冲区借用。 */
template <class T>
class ImmediateServiceResult {
 public:
  explicit ImmediateServiceResult(service_result_t<T> value) noexcept : value_(std::move(value)) {}

  Expected<T> await_resume() const noexcept { return value_.result_; }

  StartDisposition start_disposition() const noexcept { return value_.disposition_; }

 private:
  service_result_t<T> value_;
};

/** @brief 保留既有原地 deadline 配置，在具体执行分支建立后才传入。 */
template <class Derived>
class ServiceDeadline {
 public:
  Derived& set_timeout_at(std::chrono::steady_clock::time_point deadline) & noexcept {
    deadline_ = deadline;
    return *static_cast<Derived*>(this);
  }

  Derived&& set_timeout_at(std::chrono::steady_clock::time_point deadline) && noexcept {
    deadline_ = deadline;
    return std::move(*static_cast<Derived*>(this));
  }

  template <class Rep, class Period>
  Derived& set_timeout(std::chrono::duration<Rep, Period> duration) & noexcept {
    return set_timeout_at(std::chrono::steady_clock::now() + duration);
  }

  template <class Rep, class Period>
  Derived&& set_timeout(std::chrono::duration<Rep, Period> duration) && noexcept {
    deadline_ = std::chrono::steady_clock::now() + duration;
    return std::move(*static_cast<Derived*>(this));
  }

 protected:
  template <class Operation>
  void apply_deadline(Operation& operation) const noexcept {
    if (deadline_)
      operation.set_timeout_at(*deadline_);
  }

  bool deadline_expired() const noexcept {
    return deadline_ && *deadline_ <= std::chrono::steady_clock::now();
  }

 private:
  std::optional<std::chrono::steady_clock::time_point> deadline_;
};
}  // namespace faio::io::detail
