/**
 * @file faio/detail/coroutine/awaiter/state.hpp
 * @brief 异步操作的稳定状态及完成发布期间的生命周期责任。
 */
#ifndef FAIO_DETAIL_COROUTINE_AWAITER_STATE_HPP
#define FAIO_DETAIL_COROUTINE_AWAITER_STATE_HPP

#include "faio/detail/coroutine/lifetime/reference.hpp"
#include "faio/detail/coroutine/lifetime/tracker.hpp"
#include "faio/detail/coroutine/context/execution_binding.hpp"
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
#include "faio/detail/coroutine/execution_adapter/child_lifetime.hpp"
#endif
#include <atomic>
#include <stop_token>
#include <utility>

namespace faio::detail {
/**
 * @brief 维持外部完成发布、操作析构和调度器入队这几个收尾步骤所需的生命周期。
 * 必须先销毁 Operation，再释放此生命周期责任；未开始的操作无需登记。
 */
class CustomAwaiterLifetime
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
    : private ExecutionChildLifetime
#endif
{
 public:
  void capture(TaskTracker* scope,
               TaskLifetimeRef lifetime
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
               ,
               ExternalScopeRef external
#endif
               ) noexcept {
    scope_ = scope;
    lifetime_ = lifetime;
    if (scope_)
      scope_->add();
    lifetime_.register_task();
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
    capture_execution_child(external);
#endif
  }

  /** @brief 创建尚未登记的生命周期对象。 */
  CustomAwaiterLifetime() = default;
  /** @brief 禁止复制生命周期责任。 */
  CustomAwaiterLifetime(const CustomAwaiterLifetime&) = delete;
  /** @brief 禁止复制赋值。 */
  CustomAwaiterLifetime& operator=(const CustomAwaiterLifetime&) = delete;

  /** @brief 销毁自定义等待器生命周期租约。 */
  ~CustomAwaiterLifetime() {
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
    auto completion = scope_ ? scope_->done() : TaskTracker::CompletionGuard{};
#else
    if (scope_)
      scope_->done();
#endif
    lifetime_.finish_task();
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
    finish_execution_child();
#endif
  }

 private:
  TaskTracker* scope_{};
  TaskLifetimeRef lifetime_{};
};

/** @brief 状态不依赖调度器类型；重绑定只转交所有权，既不移动 Operation，也不创建通知帧。 */
template <class Operation>
class CustomAwaiterState {
 public:
  enum Phase : unsigned char { IDLE, REGISTERING_AWAITER, SUSPENDED, COMPLETED };

  /** @brief 构造自定义等待器的结果与生命周期状态。 */
  template <class O>
  explicit CustomAwaiterState(O&& value) : operation_(std::forward<O>(value)) {}

  CustomAwaiterLifetime lifetime_; /**< 最后析构，确保 operation 清理期间仍然有效。 */
  Operation operation_;
  std::stop_token stop_;
  std::atomic<unsigned char> gate_{IDLE};
};

}  // namespace faio::detail

#endif
