/**
 * @file faio/detail/time/sleep.hpp
 * @brief 可取消的异步休眠。
 */
#ifndef FAIO_DETAIL_TIME_SLEEP_HPP
#define FAIO_DETAIL_TIME_SLEEP_HPP

#include "faio/detail/coroutine/context/current_context.hpp"
#include "faio/detail/runtime/common/coroutine_integration.hpp"
#include "faio/detail/common/cancellation.hpp"
#include "faio/detail/coroutine/context/task_context.hpp"
#include "faio/detail/coroutine/scheduler/resume_target.hpp"
#include "faio/detail/runtime/timer/timer.hpp"
#include <atomic>
#include <chrono>
#include <coroutine>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>

namespace faio::time::detail {
/** @brief 支持取消的定时等待器。 */
template <class S = DefaultScheduler>
class BasicSleep {
 public:
  using SchedulerType = S;

  /** @brief 构造支持取消的定时等待器。 */
  explicit BasicSleep(std::chrono::steady_clock::time_point deadline,
                      SchedulerRefFor<S> scheduler = {})
      : deadline_(deadline), scheduler_(scheduler) {}

  /** @brief 移动构造支持取消的定时等待器。 */
  BasicSleep(BasicSleep&& other) noexcept
      : deadline_(other.deadline_),
        scheduler_(other.scheduler_),
        cancelled_immediate_(other.cancelled_immediate_) {}

  /** @brief 禁止复制支持取消的定时等待器。 */
  BasicSleep(const BasicSleep&) = delete;

  /** @brief 在登记定时任务前，根据 promise 的调度器类型设置取消后的恢复目标。 */
  template <class Target>
  auto rebind_scheduler(SchedulerRefFor<Target> scheduler) const {
    if (started_)
      throw std::logic_error("不能重新绑定已经登记的 sleep 等待器");
    return BasicSleep<Target>{deadline_, scheduler};
  }

  /** @brief 绑定等待器的静态恢复调度器。 */
  template <class Target>
  auto rebind_scheduler() const {
    return rebind_scheduler<Target>(::faio::detail::current_scheduler_for<Target>());
  }

 public:
  /** @brief 读取单调时钟的截止时间。 */
  [[nodiscard]]
  auto deadline() const noexcept -> std::chrono::steady_clock::time_point {
    return deadline_;
  }

  /** @brief deadline 已到达时无需挂起。 */
  auto await_ready() const noexcept -> bool {
    return deadline_ <= std::chrono::steady_clock::now();
  }

  /** @brief 将协程登记到定时器，在 deadline 到期时恢复。 */
  auto await_suspend(std::coroutine_handle<> handle) -> bool {
    auto* timer = ::faio::detail::current_thread_context().io_.timer_;
    if (!timer)
      throw std::logic_error("sleep 需要当前线程的定时器绑定");
    if (!scheduler_)
      scheduler_ = ::faio::detail::require_current_scheduler_for<S>();
    const auto target = ::faio::detail::capture_resume_target(scheduler_);
    started_ = true;
    auto token = ::faio::detail::current_task_context().stop_token_;
    if (!token.stop_possible()) {
      timer->add_task(deadline_, handle, {}, target);
      return true;
    }
    if (token.stop_requested()) {
      cancelled_immediate_ = true;
      return false;
    }
    claim_ = std::make_shared<std::atomic<unsigned char>>(0);
    callback_.emplace(token, cancel_callback{claim_, timer, handle, target});
    timer->add_task(deadline_, handle, claim_, target);
    unsigned char expected = 0;
    if (claim_->compare_exchange_strong(expected, 1, std::memory_order_acq_rel))
      return true;
    timer->request_prune();
    return false;
  }

  /**
   * @brief 到期时返回；若停止请求先获胜，则抛出 operation_cancelled，
   * 使 select 中未选中的分支不再执行 sleep 之后的用户代码。
   */
  auto await_resume() const -> void {
    if (cancelled_immediate_ || (claim_ && claim_->load(std::memory_order_acquire) == 2))
      throw OperationCancelled{};
  }

 private:
  /** @brief 协作取消回调。 */
  class cancel_callback {
   public:
    std::shared_ptr<std::atomic<unsigned char>>
        claim_; /**< 到期与取消共享的原子领取状态，确保协程只恢复一次。 */
    runtime::detail::timer::Timer*
        timer_;                      /**< 关联的时间轮管理器，登记和取消须遵循所属线程协议。 */
    std::coroutine_handle<> handle_; /**< 等待恢复的协程句柄，所有权由等待协议规定。 */
    ::faio::detail::BasicResumeTarget<S> scheduler_; /**< 到期和取消共用捕获的恢复目标。 */

    void operator()() const noexcept {
      unsigned char state = claim_->load(std::memory_order_acquire);
      while (state <= 1) {
        if (claim_->compare_exchange_weak(state, 2, std::memory_order_acq_rel)) {
          if (state == 1) {
            timer_->request_prune();
            scheduler_.schedule(handle_);
          }
          return;
        }
      }
    }
  };

  std::chrono::steady_clock::time_point deadline_; /**< 计划唤醒的单调时钟绝对时间点。 */
  bool started_{};
  SchedulerRefFor<S> scheduler_;
  bool cancelled_immediate_{}; /**< 挂起登记前是否已经观察到停止请求。 */
  std::shared_ptr<std::atomic<unsigned char>>
      claim_; /**< 到期与取消共享的原子领取状态，确保协程只恢复一次。 */
  std::optional<std::stop_callback<cancel_callback>>
      callback_; /**< 按需就地保存停止回调，析构时注销并等待仍在执行的回调结束。 */
};

using SleepAwaiter = BasicSleep<>;
}  // namespace faio::time::detail
#endif
