/**
 * @file thread_context.hpp
 * @brief 当前执行线程的服务借用、任务镜像与执行状态。
 */
#ifndef FAIO_DETAIL_COROUTINE_THREAD_CONTEXT_HPP
#define FAIO_DETAIL_COROUTINE_THREAD_CONTEXT_HPP

#include "faio/detail/coroutine/context/task_context.hpp"
#include "faio/detail/coroutine/memory/large_frame_pool.hpp"
#include <optional>
#include <cstdint>

namespace faio::io::detail {
/** @brief I/O 资源与操作的归属域。 */
class IoDomain;
}  // namespace faio::io::detail

namespace faio::runtime::detail {
/** @brief I/O 提交与驱动引擎。 */
class IoEngine;

namespace timer {
/** @brief 运行时定时器。 */
class Timer;
}  // namespace timer
}  // namespace faio::runtime::detail

namespace faio::detail {
/** @brief 执行线程服务绑定基类。 */
class ExecutionThreadBindingBase;
/** @brief 外部提交服务绑定基类。 */
class SubmissionBindingBase;
/** @brief 线程本地协程帧缓存。 */
class CoroutineFrameCache;

inline constexpr std::uint16_t cooperative_budget_limit = 64;

/** @brief 执行线程上下文。 */
class ThreadContext;
/** @brief 线程上下文的作用域绑定。 */
class ScopedThreadContext;
/** @brief 取得当前执行线程上下文。 */
inline ThreadContext& current_thread_context() noexcept;

/** @brief 通过平凡 TLS 指针标记上下文是否存活；任务上下文析构后的协程帧回收只能查询此借用指针。 */
inline ThreadContext*& thread_context_instance_slot() noexcept {
  static thread_local ThreadContext* instance{};
  return instance;
}

/**
 * @brief 统一保存执行上下文的 TLS；服务指针均为借用，task_ctx 保存活跃任务上下文的值副本。
 * @details 各分区分别由所属入口安装和恢复，不能整体回滚此对象。
 *          挂起任务属性以 promise 为准；预算只属于本轮执行链，不随任务继承。
 */
class ThreadContext {
 private:
  /** @brief 线程上下文激活凭证。 */
  class ActivationKey {
   private:
    /** @brief 取得当前执行线程上下文。 */
    friend ThreadContext& current_thread_context() noexcept;
    friend class ScopedThreadContext;
    /** @brief 构造线程上下文激活凭证。 */
    ActivationKey() noexcept = default;
  };

  /** @brief 取得当前执行线程上下文。 */
  friend ThreadContext& current_thread_context() noexcept;
  friend class ScopedThreadContext;

 public:
  /** @brief 只有持有内部构造凭证的常规 TLS 和同步清理作用域可以登记实例。 */
  explicit ThreadContext(ActivationKey) noexcept { thread_context_instance_slot() = this; }

  /** @brief 禁止复制构造执行线程上下文。 */
  ThreadContext(const ThreadContext&) = delete;
  /** @brief 禁止复制赋值。 */
  ThreadContext& operator=(const ThreadContext&) = delete;

  /** @brief 先撤销存活标记，再由 task_ctx 成员释放停止状态和取消链。 */
  ~ThreadContext() {
    if (thread_context_instance_slot() == this)
      thread_context_instance_slot() = nullptr;
  }

  /** @brief 线程服务引用集合。 */
  struct service_bindings_t {
   public:
    const ExecutionThreadBindingBase* execution_{};
    const SubmissionBindingBase* submission_{};
  } services_;

  /** @brief 线程的 I/O 服务引用集合。 */
  struct io_bindings_t {
   public:
    ::faio::runtime::detail::IoEngine* engine_{};
    ::faio::io::detail::IoDomain* domain_{};
    ::faio::runtime::detail::timer::Timer* timer_{};
    ::faio::io::detail::IoDomain* driver_domain_{};
  } io_;

  /** @brief 线程协程帧分配服务引用集合。 */
  struct frame_bindings_t {
   public:
    CoroutineFrameCache* cache_{};
    LargeFramePool* large_pool_{};
  } frames_;

  task_context_t task_ctx_{};

  /** @brief 协作轮询状态。 */
  struct poll_state_t {
   public:
    std::uint16_t remaining_{cooperative_budget_limit};
  } poll_;
};

/** @brief 查询活跃上下文，未找到时返回空，不构造新上下文，也不访问已析构的任务上下文。 */
inline ThreadContext* try_current_thread_context() noexcept {
  return thread_context_instance_slot();
}

/**
 * @brief 无活跃线程上下文时，临时安装栈上的实例，支持常规 TLS 析构后的同步清理。
 * @details 已有上下文时不构造实例或切换任何分区；不能跨 co_await 保存此守卫。
 */
class ScopedThreadContext {
 public:
  /** @brief 构造线程上下文的作用域绑定。 */
  ScopedThreadContext() noexcept {
    if (!try_current_thread_context())
      context_.emplace(ThreadContext::ActivationKey{});
  }

  /** @brief 禁止复制构造线程上下文的作用域绑定。 */
  ScopedThreadContext(const ScopedThreadContext&) = delete;
  /** @brief 禁止复制赋值。 */
  ScopedThreadContext& operator=(const ScopedThreadContext&) = delete;

 private:
  std::optional<ThreadContext> context_;
};

/** @brief 仅算法私有轮转游标保留各自的 TLS，执行上下文从此入口访问。 */
inline ThreadContext& current_thread_context() noexcept {
  if (auto* context = try_current_thread_context())
    return *context;
  static thread_local ThreadContext context{ThreadContext::ActivationKey{}};
  return context;
}
}  // namespace faio::detail
#endif
