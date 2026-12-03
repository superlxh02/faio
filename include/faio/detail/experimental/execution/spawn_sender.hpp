/**
 * @file faio/detail/experimental/execution/spawn_sender.hpp
 * @brief 发送器派生任务。
 */
#ifndef FAIO_DETAIL_EXPERIMENTAL_EXECUTION_SPAWN_SENDER_HPP
#define FAIO_DETAIL_EXPERIMENTAL_EXECUTION_SPAWN_SENDER_HPP
#include "faio/detail/coroutine/context/current_context.hpp"
#include "faio/detail/experimental/execution/sender_join_handle.hpp"

namespace faio::experimental::detail {
/** @brief 保存连接已提交 sender 与结果接收器的操作状态。 */
template <class Sender, class Tuple>
class SubmittedOperation final : public GraphOperationStorage {
 public:
  using OperationType = stdexec::connect_result_t<
      Sender,
      ResultReceiver<Tuple>>; /**< 连接发送器与接收器后得到的稳定操作状态类型。 */
  OperationType operation_;   /**< 地址固定的底层异步操作，由当前包装负责启动、等待和交付结果。 */

  /** @brief 将 sender 连接到提交结果的接收器。 */
  SubmittedOperation(Sender sender, SubmittedGraph<Tuple>& state)
      : operation_(stdexec::connect(std::move(sender), ResultReceiver<Tuple>{&state})) {}

  /** @brief 按执行协议启动已连接的操作，此后只能交付一次终态。 */
  void start() noexcept override { stdexec::start(operation_); }

  /** @brief 返回关联任务图的根状态租约。 */
  auto root() const noexcept -> RootHandle override { return operation_.root(); }
};
}  // namespace faio::experimental::detail

namespace faio::experimental {
/** @brief 立即提交 sender，并返回一次性结果观察句柄。 */
template <class Sender>
auto RuntimeRef::spawn_sender(Sender&& sender) const {
  auto bound = bind(std::forward<Sender>(sender));
  using Tuple = detail::ResultTuple<decltype(bound)>;
  auto state = std::make_shared<detail::SubmittedGraph<Tuple>>(context().external_host());
  state->operation_ = std::make_unique<detail::SubmittedOperation<decltype(bound), Tuple>>(
      std::move(bound), *state);
  state->root_ = state->operation_->root();
  if (faio::detail::current_external_host() == state->host_) {
    state->parent_tracker_ = ::faio::detail::current_task_context().scope_;
    state->parent_stop_ = ::faio::detail::current_task_context().stop_token_;
    state->parent_cancellation_owner_ = ::faio::detail::current_task_context().cancellation_owner_;
    state->cancellation_policy_ = ::faio::detail::current_task_context().cancellation_policy_;
    state->parent_link_.emplace(state->parent_stop_, detail::RequestRootStop{state->root_.get()});
  }
  state->root_->on_drained(state->cleanup_node_);
  state->execution_keepalive_ = state;
  if (state->parent_tracker_)
    state->parent_tracker_->add();
  state->operation_->start();
  return SenderJoinHandle<Tuple>{std::move(state)};
}
}  // namespace faio::experimental
#endif
