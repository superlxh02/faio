/**
 * @file faio/detail/runtime/execution_adapter/blocking_task.hpp
 * @brief 阻塞任务对 execution 外部任务图的作用域和子任务责任。
 */
#pragma once

#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
#include "faio/detail/coroutine/context/current_context.hpp"
#include "faio/detail/runtime/execution_adapter/external_work.hpp"
#include "faio/detail/coroutine/context/task_context.hpp"

namespace faio::runtime::detail {
/** @brief 执行图关联的阻塞任务上下文。 */
class BlockingTaskExecution {
 public:
  /** @brief 构造执行图关联的阻塞任务上下文。 */
  explicit BlockingTaskExecution(::faio::detail::ExternalWorkHost* owner) noexcept : host_(owner) {}

  /** @brief 继承父任务作用域。 */
  void inherit_scope(bool same_host) noexcept {
    external_scope_ =
        same_host && ::faio::detail::current_task_context().external_scope_.valid()
                && ::faio::detail::current_task_context().external_scope_.host_ == host_
            ? ::faio::detail::current_task_context().external_scope_
            : ::faio::detail::ExternalScopeRef{};
    external_child_ = external_scope_.valid() ? host_->acquire_child(external_scope_)
                                              : ::faio::detail::ExternalChildLease{};
  }

  ::faio::detail::ExternalWorkHost* host_;
  ::faio::detail::ExternalScopeRef external_scope_;
  ::faio::detail::ExternalChildLease external_child_;
};
}  // namespace faio::runtime::detail
#endif
