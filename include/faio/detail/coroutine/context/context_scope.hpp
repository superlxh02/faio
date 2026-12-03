/**
 * @file faio/detail/coroutine/context/context_scope.hpp
 * @brief 保存和恢复当前任务上下文的线程作用域守卫。
 */
#pragma once
#include "faio/detail/coroutine/context/current_context.hpp"

namespace faio::detail {
/** @brief 任务上下文的作用域绑定。 */
class ScopedTaskContext {
 public:
  /** @brief 保存原上下文，并安装本作用域的任务上下文。 */
  explicit ScopedTaskContext(const task_context_t& context) noexcept
      : previous_(capture_task_context()) {
    restore_task_context(context);
  }

  /** @brief 禁止复制上下文守卫。 */
  ScopedTaskContext(const ScopedTaskContext&) = delete;
  /** @brief 禁止复制赋值。 */
  ScopedTaskContext& operator=(const ScopedTaskContext&) = delete;

  /** @brief 退出作用域时恢复原任务上下文。 */
  ~ScopedTaskContext() {
    if (auto* context = try_current_thread_context())
      context->task_ctx_ = previous_;
  }

 private:
  task_context_t previous_; /**< 进入当前作用域前的任务上下文，析构时恢复。 */
};
}  // namespace faio::detail
