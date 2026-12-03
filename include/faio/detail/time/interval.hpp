/**
 * @file faio/detail/time/interval.hpp
 * @brief 周期定时器。
 */
#ifndef FAIO_DETAIL_TIME_INTERVAL_HPP
#define FAIO_DETAIL_TIME_INTERVAL_HPP

#include "faio/detail/time/sleep.hpp"
#include <chrono>

namespace faio::time {
/** @brief 错过定时触发时的处理方式。 */
enum class MissedTickBehavior {
  BURST,
  DELAY,
  SKIP,
};
}  // namespace faio::time

namespace faio::time::detail {
/** @brief 周期定时器。 */
class IntervalTimer {
 public:
  /** @brief 构造周期定时器。 */
  IntervalTimer(std::chrono::steady_clock::time_point first_expired_time,
                std::chrono::nanoseconds period,
                MissedTickBehavior behavior = MissedTickBehavior::BURST)
      : deadline_{first_expired_time + period}, period_{period}, behavior_{behavior} {}

  /**
   * @brief 等待下一次定时触发。
   * 返回 SleepAwaiter 等待器，co_await 后在 deadline 到期时恢复。
   */
  auto tick() noexcept -> SleepAwaiter {
    auto expired_time = deadline_;
    deadline_ = next_timeout();
    return SleepAwaiter{expired_time};
  }

  /** @brief 取得当前周期。 */
  [[nodiscard]]
  auto period() const noexcept -> std::chrono::nanoseconds {
    return period_;
  }

  /** @brief 重置定时器，在一个 period 后再次触发。 */
  void reset() noexcept { deadline_ = std::chrono::steady_clock::now() + period_; }

  /** @brief 重置定时器，使下一次定时立即触发。 */
  void reset_immediately() noexcept { deadline_ = std::chrono::steady_clock::now(); }

  /** @brief 重置定时器，在指定时长后再次触发。 */
  void reset_after(std::chrono::nanoseconds after) noexcept {
    deadline_ = std::chrono::steady_clock::now() + after;
  }

  /** @brief 将定时器重置到指定的绝对时间点。 */
  void reset_at(std::chrono::steady_clock::time_point deadline) noexcept { deadline_ = deadline; }

  /** @brief 读取错过周期的处理策略。 */
  [[nodiscard]]
  auto missed_tick_behavior() const noexcept -> ::faio::time::MissedTickBehavior {
    return behavior_;
  }

  /** @brief 设置错过周期的处理策略。 */
  void set_missed_tick_behavior(::faio::time::MissedTickBehavior behavior) noexcept {
    behavior_ = behavior;
  }

 private:
  /** @brief 计算下一次触发的时间点。 */
  auto next_timeout() -> std::chrono::steady_clock::time_point {
    auto now = std::chrono::steady_clock::now();
    switch (behavior_) {
      case MissedTickBehavior::BURST:
        return deadline_ + period_;
      case MissedTickBehavior::DELAY:
        return now + period_;
      case MissedTickBehavior::SKIP: {
        if (deadline_ >= now) {
          return deadline_ + period_;
        }
        auto missed_ns = (now - deadline_).count();
        auto period_ns = period_.count();
        auto skip = missed_ns / period_ns + 1;
        return deadline_ + std::chrono::nanoseconds{skip * period_ns};
      }
    }
    std::unreachable();
  }

 private:
  std::chrono::steady_clock::time_point deadline_; /**< 下一次触发的单调时钟绝对时间点。 */
  std::chrono::nanoseconds period_;                /**< 周期定时器的固定触发间隔。 */
  ::faio::time::MissedTickBehavior behavior_;      /**< 错过触发时采用的策略：追赶、延迟或跳过。 */
};
}  // namespace faio::time::detail
#endif
