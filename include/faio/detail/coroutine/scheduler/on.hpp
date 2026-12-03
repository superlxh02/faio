/**
 * @file faio/detail/coroutine/scheduler/on.hpp
 * @brief 结构化跨运行时任务入口与关闭握手。
 */
#pragma once

#include "faio/detail/coroutine/awaiter.hpp"
#include "faio/detail/coroutine/composition/with_stop_token.hpp"
#include "faio/detail/runtime/context.hpp"
#include <concepts>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <type_traits>
#include <utility>

namespace faio::experimental {

template <class S>
class BasicRuntimeAnchor;
template <class S, class T>
Task<T, S> on(BasicRuntimeAnchor<S> target, Task<T, S> child);

namespace detail {
using ::faio::detail::AdditionalStopState;
using ::faio::detail::capture_task_context;
using ::faio::detail::current_task_context;
using ::faio::detail::RootTask;
using ::faio::detail::schedule_task;
using ContextType = ::faio::runtime::detail::RuntimeContext;

/** @brief wrapper 独占运行时；anchor 共享此准入锁和只能关闭一次的准入状态。 */
struct runtime_anchor_state_t {
 public:
  std::mutex mutex_;
  ContextType* active_{};
};

/** @brief 在准入锁内登记目标根任务的生命周期责任，确保目标调度器在提交结束前有效。 */
class TargetAdmission {
 public:
  explicit TargetAdmission(runtime_anchor_state_t& target) {
    const std::lock_guard lock{target.mutex_};
    auto* runtime = target.active_;
    if (!runtime)
      throw std::logic_error("on target is closed");
    scheduler_ = runtime->scheduler();
    lifetime_ = runtime->task_lifetime();
    stop_ = runtime->stop_token();
    lifetime_.register_task();
  }

  TargetAdmission(const TargetAdmission&) = delete;
  TargetAdmission& operator=(const TargetAdmission&) = delete;

  ~TargetAdmission() { lifetime_.finish_task(); }

  SchedulerRef scheduler_;
  TaskLifetimeRef lifetime_;
  std::stop_token stop_;
};

/** @brief 复用普通 task 的值与异常语义，以及来源 make_awaiter 维持生命周期的协议。 */
template <class T, class S>
class OnOperation {
 public:
  using StoredType = std::conditional_t<std::is_void_v<T>, bool, T>;
  using CompletionType = ::faio::detail::AwaiterCompletion<OnOperation, S>;

  std::shared_ptr<runtime_anchor_state_t> target_;
  Task<T, S> child_;
  std::optional<StoredType> result_;
  std::exception_ptr exception_;

  /** @brief 构造惰性迁移操作，由 make_awaiter 持有共享稳定状态。 */
  OnOperation(std::shared_ptr<runtime_anchor_state_t> destination, Task<T, S> work)
      : target_(std::move(destination)), child_(std::move(work)) {}

  /** @brief 避免编译时要求 T 可移动；结果只在稳定状态已启动后构造。 */
  OnOperation(OnOperation&& other) noexcept
      : target_(std::move(other.target_)), child_(std::move(other.child_)) {}

  /** @brief 跨运行时根协程包装：在目标上下文等待子任务，保存值或异常后发布完成。 */
  static RootTask root_task_wrapper(OnOperation* operation,
                                    std::shared_ptr<CompletionType> completion,
                                    Task<T, S> work) {
    try {
      if constexpr (std::is_void_v<T>) {
        co_await std::move(work);
        operation->result_.emplace(true);
      } else {
        operation->result_.emplace(co_await std::move(work));
      }
    } catch (...) {
      operation->exception_ = std::current_exception();
    }
    std::move(*completion).complete();
  }

  /** @brief 检查准入与登记在同一锁内完成；拒绝也恰好完成一次。 */
  void on_suspend(CompletionType completion) noexcept {
    std::shared_ptr<CompletionType> owned;
    try {
      owned = std::make_shared<CompletionType>(std::move(completion));
      const auto parent = capture_task_context();
      const TargetAdmission admitted{*target_};
      auto stop = std::make_shared<AdditionalStopState>(admitted.stop_, parent);
      ::faio::detail::task_context_t context{};
      context.stop_token_ = stop->source_.get_token();
      context.cancellation_owner_ = std::move(stop);
      context.cancellation_policy_ = parent.cancellation_policy_;
      auto root = root_task_wrapper(this, owned, std::move(child_));
      root.set_context(std::move(context));
      schedule_task(std::move(root), admitted.scheduler_, nullptr, admitted.lifetime_);
    } catch (...) {
      exception_ = std::current_exception();
      if (owned)
        std::move(*owned).complete();
      else
        std::move(completion).complete();
    }
  }

  /** @brief 沿用普通结果路径的异常处理和移动消费语义。 */
  T on_resume() && {
    if (exception_)
      std::rethrow_exception(exception_);
    if constexpr (!std::is_void_v<T>)
      return std::move(result_.value());
  }
};
}  // namespace detail

/** @brief 目标准入凭据，关停以后仍可安全检测拒绝。 */
template <class S = DefaultScheduler>
class BasicRuntimeAnchor {
  static_assert(std::same_as<S, DefaultScheduler>);
  friend class AnchoredRuntime;
  template <class U, class T>
  friend Task<T, U> on(BasicRuntimeAnchor<U>, Task<T, U>);

 public:
  /** @brief 创建暂未绑定目标的凭据；on 启动时会拒绝。 */
  BasicRuntimeAnchor() = default;

 private:
  explicit BasicRuntimeAnchor(std::shared_ptr<detail::runtime_anchor_state_t> state)
      : state_(std::move(state)) {}

  std::shared_ptr<detail::runtime_anchor_state_t> state_;
};

/** @brief 显式运行时所有者，只接受有独立驱动线程的目标。 */
class AnchoredRuntime {
 public:
  /** @brief 构造独立运行的多工作线程目标，并允许通过 anchor 提交任务。 */
  explicit AnchoredRuntime(::faio::runtime::Config cfg = {})
      : context_(fixed_mode(std::move(cfg))) {
    anchor_state_->active_ = &context_;
  }

  AnchoredRuntime(const AnchoredRuntime&) = delete;
  AnchoredRuntime& operator=(const AnchoredRuntime&) = delete;

  /** @brief 在正常 runtime 析构排空前关闭准入。 */
  ~AnchoredRuntime() {
    const std::lock_guard lock{anchor_state_->mutex_};
    anchor_state_->active_ = nullptr;
  }

  /** @brief 获取可传入 on 的凭据。持有凭据不会阻止已经开始的关闭。 */
  BasicRuntimeAnchor<> anchor() const noexcept { return BasicRuntimeAnchor<>{anchor_state_}; }

  /** @brief 启动并阻塞等待当前 runtime 内的用户任务。 */
  template <class T>
  T block_on(Task<T> work) {
    return context_.block_on(std::move(work));
  }

  /** @brief 关闭跨域准入，然后按现有运行时协议请求停止或排空。 */
  void stop(io::ShutdownPolicy policy = io::ShutdownPolicy::DRAIN) {
    if (::faio::detail::on_runtime_worker())
      throw std::logic_error("anchored runtime cannot be stopped synchronously from a worker");
    {
      const std::lock_guard lock{anchor_state_->mutex_};
      anchor_state_->active_ = nullptr;
    }
    context_.stop(policy);
  }

 private:
  /** @brief 固定使用多工作线程模式，保留调用方的其他配置。 */
  static ::faio::runtime::Config fixed_mode(::faio::runtime::Config cfg) {
    cfg.mode_ = ::faio::runtime::Mode::MULTI_THREAD;
    return cfg;
  }

  std::shared_ptr<detail::runtime_anchor_state_t> anchor_state_{
      std::make_shared<detail::runtime_anchor_state_t>()};
  detail::ContextType context_;
};

/** @brief 在有独立驱动线程的目标运行子任务，值或异常在来源协程交付。 */
template <class S, class T>
Task<T, S> on(BasicRuntimeAnchor<S> target, Task<T, S> child) {
  if (!target.state_)
    throw std::logic_error("on requires a runtime anchor");
  const auto source = co_await this_coro::scheduler();
  bool same{};
  {
    const std::lock_guard lock{target.state_->mutex_};
    if (!target.state_->active_)
      throw std::logic_error("on target is closed");
    same = target.state_->active_->scheduler() == source;
  }
  if (same) {
    if constexpr (std::is_void_v<T>) {
      co_await std::move(child);
      co_return;
    } else {
      co_return co_await std::move(child);
    }
  }
  const auto policy = ::faio::detail::current_task_context().scheduling_;
  if (policy.binds_core() || policy.no_stealing_)
    throw std::logic_error("on cannot cross runtime with a restricted source task");
  if constexpr (std::is_void_v<T>) {
    co_await faio::make_awaiter(
        detail::OnOperation<T, S>{std::move(target.state_), std::move(child)});
  } else {
    co_return co_await faio::make_awaiter(
        detail::OnOperation<T, S>{std::move(target.state_), std::move(child)});
  }
}
}  // namespace faio::experimental

namespace faio {
using experimental::AnchoredRuntime;
using experimental::BasicRuntimeAnchor;
using experimental::on;
}  // namespace faio
