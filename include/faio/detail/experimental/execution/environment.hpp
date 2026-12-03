/**
 * @file faio/detail/experimental/execution/environment.hpp
 * @brief 发送器环境与停止传播。
 */
#ifndef FAIO_DETAIL_EXPERIMENTAL_EXECUTION_ENVIRONMENT_HPP
#define FAIO_DETAIL_EXPERIMENTAL_EXECUTION_ENVIRONMENT_HPP
#include "faio/detail/experimental/execution/scheduler.hpp"

namespace faio::experimental::detail {
/** @brief 组合运行时调度器、停止令牌和原 receiver 环境。 */
template <faio::runtime::Mode Mode, class BaseType = stdexec::env<>>
class RootEnvironment {
 public:
  ExecutionScheduler<Mode>
      scheduler_;   /**< 保存目标调度器，跨线程完成时用它将续体投递回所属运行时。 */
  RootHandle root_; /**< 持有任务图的根状态租约，维持接纳、取消及排空的归属。 */
  BaseType base_{}; /**< 底层接收器环境，保留原环境的查询行为。 */

  /** @brief 返回任务图的启动调度器。 */
  auto query(stdexec::get_start_scheduler_t) const noexcept -> ExecutionScheduler<Mode> {
    return scheduler_;
  }

  /** @brief 返回任务图的运行时调度器。 */
  auto query(stdexec::get_scheduler_t) const noexcept -> ExecutionScheduler<Mode> {
    return scheduler_;
  }

  /** @brief 返回根任务图的停止令牌。 */
  auto query(stdexec::get_stop_token_t) const noexcept -> RootStopToken {
    return RootStopToken{root_->stop_token()};
  }

  /** @brief 返回当前环境持有的任务图租约。 */
  auto query(GetExternalRoot) const noexcept -> RootHandle { return root_; }

  /** @brief 将未覆盖的环境查询转发到底层环境。 */
  template <class Query>
    requires(!std::same_as<Query, stdexec::get_start_scheduler_t>
             && !std::same_as<Query, stdexec::get_scheduler_t>
             && !std::same_as<Query, stdexec::get_stop_token_t>
             && !std::same_as<Query, GetExternalRoot>
             && requires(Query q, const BaseType& b) { q(b); })
  decltype(auto) query(Query q) const noexcept(noexcept(q(base_))) {
    return q(base_);
  }
};

/** @brief 请求所属外部任务图协作停止。 */
class RequestRootStop {
 public:
  faio::detail::ExternalRootState*
      root_{}; /**< 持有任务图的根状态租约，维持接纳、取消及排空的归属。 */

  /** @brief 向所属根任务图转发停止请求。 */
  void operator()() const noexcept { root_->request_stop(); }
};
template <class Token, class Callback>
using StopCallback = stdexec::stop_callback_for_t<Token, Callback>;
}  // namespace faio::experimental::detail
#endif
