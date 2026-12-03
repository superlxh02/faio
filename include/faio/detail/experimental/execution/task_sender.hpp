/**
 * @file faio/detail/experimental/execution/task_sender.hpp
 * @brief task 与发送器桥接。
 */
#ifndef FAIO_DETAIL_EXPERIMENTAL_EXECUTION_TASK_SENDER_HPP
#define FAIO_DETAIL_EXPERIMENTAL_EXECUTION_TASK_SENDER_HPP
#include "faio/detail/coroutine/context/thread_context.hpp"
#include "faio/detail/experimental/execution/environment.hpp"
#include "faio/detail/runtime/execution_adapter/task_completion_service.hpp"
#include "faio/detail/coroutine/launch/root_task.hpp"
#include <atomic>
#include <optional>

namespace faio::experimental::detail {
/** @brief 保存协程桥接成功值。 */
template <class T>
struct task_value_t {
  std::optional<T> value_; /**< 桥接协程保存的返回值，全部子任务结束后交付接收器。 */
};

/** @brief 无返回值协程的桥接值存储。 */
template <>
struct task_value_t<void> {};

/** @brief 桥接共享状态基类仅依赖 faio 结果类型，避免将后端接收器类型带入协程帧。 */
template <class T>
class TaskBridgeStateBase : public task_value_t<T>, public faio::detail::TaskCompletionService {
 public:
  /** @brief 为协程桥接结果接管所属任务图租约。 */
  explicit TaskBridgeStateBase(RootHandle graph)
      : faio::detail::TaskCompletionService(std::move(graph)) {}

  std::stop_source stop_; /**< 桥接任务的停止源，向已登记的等待者广播协作取消请求。 */
  faio::detail::TaskTracker
      tracker_; /**< 跟踪本任务及其派生任务的完成数量，计数归零后才允许排空操作返回。 */
  std::exception_ptr error_; /**< 跨异步边界保存异常，在领取结果时重新抛出。 */
  bool cancelled_{};         /**< 本次操作是否以取消原因结束。 */
};

/** @brief 桥接状态，持有 receiver 和停止回调连接，并负责交付终态。 */
template <class T, class Receiver>
class TaskBridgeState : public TaskBridgeStateBase<T> {
 public:
  using BaseType = TaskBridgeStateBase<T>; /**< 不依赖接收器类型的桥接共享状态基类。 */
  using BaseType::root_;
  using BaseType::stop_;
  using BaseType::tracker_;
  using BaseType::error_;
  using BaseType::cancelled_;
  using BaseType::body_done_;
  using BaseType::tracker_zero_;
  using BaseType::terminal_queued_;
  using BaseType::publishers_;
  using BaseType::terminal_keepalive_;
  using ReceiverToken = stdexec::stop_token_of_t<
      stdexec::env_of_t<Receiver>>; /**< 从接收器环境推导的停止令牌类型。 */

  class RequestStop {
   public:
    TaskBridgeState* state_; /**< 借用桥接共享状态，外部所有者须保证它在使用期间存活。 */

    /** @brief 向桥接协程转发停止请求。 */
    void operator()() const noexcept { state_->stop_.request_stop(); }
  };

  /** @brief 在外部任务宿主交付协程终态的节点。 */
  struct terminal_node_t : faio::detail::ExternalWorkNode {
    TaskBridgeState* state_; /**< 借用桥接共享状态，外部所有者须保证它在使用期间存活。 */
  } terminal_node_;          /**< 嵌入稳定状态的终态节点，在受控宿主上交付结果。 */

  faio::runtime::detail::RuntimeContext*
      context_;      /**< 借用运行时上下文，运行时必须在整个操作期间保持存活。 */
  bool independent_; /**< 本次操作是否独立持有根任务接纳责任。 */
  std::optional<Receiver>
      receiver_; /**< 接收操作结果的接收器，完成时将其移出，允许回调销毁当前操作。 */
  std::optional<StopCallback<ReceiverToken, RequestStop>>
      receiver_link_; /**< 停止源声明在回调之前，逆序析构使停止源存活到回调注销之后。 */
  std::optional<std::stop_callback<RequestStop>>
      root_link_; /**< 将根任务停止请求连接到桥接停止源的回调。 */
  std::atomic<bool> delivered_{false};

  /** @brief 创建桥接状态，并连接父级和 receiver_ 的停止请求。 */
  TaskBridgeState(faio::runtime::detail::RuntimeContext& target,
                  RootHandle graph,
                  bool owns,
                  Receiver consumer)
      : BaseType(std::move(graph)),
        context_(&target),
        independent_(owns),
        receiver_(std::move(consumer)) {
    root_->child_begin();
    try {
      terminal_node_.template bind<&deliver>(terminal_node_);
      terminal_node_.scope_ = {&root_->host(), root_.get()};
      terminal_node_.state_ = this;
      this->bind_terminal_node(terminal_node_);
      receiver_link_.emplace(stdexec::get_stop_token(stdexec::get_env(*receiver_)),
                             RequestStop{this});
      root_link_.emplace(root_->stop_token(), RequestStop{this});
      tracker_.bind_completion(faio::detail::TaskCompletionRef{*this});
    } catch (...) {
      root_->child_end();
      throw;
    }
  }

  /** @brief 归还尚未交付终态的根任务与子任务责任。 */
  ~TaskBridgeState() {
    if (!terminal_queued_.load(std::memory_order_relaxed)) {
      if (independent_)
        root_->terminal();
      root_->child_end();
    }
  }

  /** @brief 在所属宿主交付协程终态并归还任务图子计数。 */
  static void deliver(terminal_node_t* node) noexcept {
    auto* raw = node->state_;
    auto keepalive = std::move(raw->terminal_keepalive_);
    auto* state = static_cast<TaskBridgeState*>(keepalive.get());
    auto root = state->root_;
    state->delivered_.store(true, std::memory_order_release);
    auto receiver = std::move(*state->receiver_);
    state->receiver_.reset();
    state->receiver_link_.reset();
    state->root_link_.reset();
    if (state->independent_)
      root->terminal();
    if (state->error_)
      stdexec::set_error(std::move(receiver), state->error_);
    else if (state->cancelled_)
      stdexec::set_stopped(std::move(receiver));
    else if constexpr (std::is_void_v<T>)
      stdexec::set_value(std::move(receiver));
    else
      stdexec::set_value(std::move(receiver), std::move(*state->value_));
    root->child_end();
  }
};

/** @brief 等待原协程并保存其值、异常或协作取消。 */
template <class T>
auto task_sender_root_task_wrapper(std::shared_ptr<TaskBridgeStateBase<T>> state,
                                   faio::Task<T> child) -> faio::detail::RootTask {
  try {
    if constexpr (std::is_void_v<T>)
      co_await std::move(child);
    else
      state->value_.emplace(co_await std::move(child));
  } catch (const faio::OperationCancelled&) {
    if (state->stop_.stop_requested())
      state->cancelled_ = true;
    else
      state->error_ = std::current_exception();
  } catch (...) {
    state->error_ = std::current_exception();
  }
  state->body_done_.store(true, std::memory_order_release);
}

/** @brief 构造桥接根任务，并安装任务计数、停止令牌与外部任务图上下文。 */
template <class T>
auto make_task_sender_root_task(std::shared_ptr<TaskBridgeStateBase<T>> state, faio::Task<T> child)
    -> faio::detail::RootTask {
  faio::detail::task_context_t context{
      .scope_ = &state->tracker_,
      .stop_token_ = state->stop_.get_token(),
      .cancellation_policy_ = faio::detail::CancellationErrorPolicy::NORMAL_IF_STOP_REQUESTED,
      .external_scope_ = {&state->root_->host(), state->root_.get()}};
  auto root = task_sender_root_task_wrapper(std::move(state), std::move(child));
  root.set_context(std::move(context));
  return root;
}

/** @brief 将惰性协程提交到运行时的 sender 操作。 */
template <class T, class Receiver>
class TaskOperation {
  using StateType = TaskBridgeState<T, Receiver>; /**< 本桥接对象使用的稳定共享状态类型。 */

  struct start_node_t : faio::detail::ExternalWorkNode {
    TaskOperation* owner_; /**< 借用所属操作；该操作在回调或等待期间不得移动或销毁。 */
  } start_node_;           /**< 嵌入操作状态的启动节点，将执行转交到目标宿主。 */
 public:
  using operation_state_concept =
      stdexec::operation_state_tag; /**< 标记该类型为操作状态，连接后其地址必须保持不变。 */

  /** @brief 预留任务图接纳责任并创建待投递的桥接协程。 */
  TaskOperation(faio::runtime::detail::RuntimeContext& context,
                RootHandle bound,
                faio::Task<T> child,
                Receiver receiver)
      : state_(make_state(context, std::move(bound), std::move(receiver))),
        reservation_(context.external_host().reserve(state_->root_, state_->independent_)),
        wrapper_(make_task_sender_root_task<T>(state_, std::move(child))) {
    start_node_.owner_ = this;
    start_node_.template bind<&dispatch>(start_node_);
    start_node_.scope_ = {&context.external_host(), state_->root_.get()};
  }

  /** @brief 禁止复制或移动稳定操作状态。 */
  TaskOperation(const TaskOperation&) = delete;
  /** @brief 禁止复制或移动稳定操作状态。 */
  TaskOperation(TaskOperation&&) = delete;

  /** @brief 检查已启动的协程桥接是否交付终态。 */
  ~TaskOperation() {
    if (started_ && !state_->delivered_.load(std::memory_order_acquire))
      std::terminate();
  }

  /** @brief 按执行协议启动已连接的操作，此后只能交付一次终态。 */
  void start() noexcept {
    if (std::exchange(started_, true))
      std::terminate();
    auto reservation = std::move(reservation_);
    state_->root_->host().publish(start_node_);
    reservation.start();
  }

 private:
  /** @brief 选择所属任务图并创建协程桥接共享状态。 */
  static auto make_state(faio::runtime::detail::RuntimeContext& context,
                         RootHandle bound,
                         Receiver receiver) -> std::shared_ptr<StateType> {
    auto& host = context.external_host();
    bool independent = !(bound && bound->valid());
    if constexpr (requires { get_external_root(stdexec::get_env(receiver)); }) {
      auto visible = get_external_root(stdexec::get_env(receiver));
      if (visible && visible->valid() && &visible->host() == &host)
        independent = false;
    }
    if (current_root(host))
      independent = false;
    auto root = resolve_root(host, std::move(bound), stdexec::get_env(receiver));
    return std::make_shared<StateType>(context, std::move(root), independent, std::move(receiver));
  }

  /** @brief 在目标宿主启动桥接协程并登记子任务完成责任。 */
  static void dispatch(start_node_t* node) noexcept {
    auto& operation = *node->owner_;
    auto state = operation.state_;
    auto wrapper = std::move(operation.wrapper_);
    state->tracker_.add();
    wrapper.set_completion({}, &state->tracker_);
    try {
      auto scheduler = state->context_->scheduler_for_external_root(state->root_);
      auto lifetime = state->context_->task_lifetime_for_external_root(state->root_);
      faio::detail::schedule_task(std::move(wrapper), scheduler, &state->tracker_, lifetime);
    } catch (...) {
      state->error_ = std::current_exception();
      state->body_done_.store(true, std::memory_order_release);
      state->try_terminal();
    }
  }

  std::shared_ptr<StateType>
      state_; /**< 共享持有操作状态，保证其在异步执行和领取结果期间地址不变。 */
  faio::detail::ExternalReservation
      reservation_;                /**< 启动前预留的任务图接纳租约，发布成功后移交执行责任。 */
  faio::detail::RootTask wrapper_; /**< 承载桥接逻辑的根任务，启动时转交给运行时。 */
  bool started_{}; /**< 记录操作是否已启动，防止重复启动，或误将预留按未启动状态退还。 */
};

/** @brief 持有待桥接协程及目标运行时的 sender。 */
template <class T>
class TaskSender {
 public:
  using sender_concept = stdexec::sender_tag; /**< 标记该类型为 sender/receiver 协议中的发送器。 */

  /** @brief 捕获目标运行时、任务图与惰性协程。 */
  TaskSender(faio::runtime::detail::RuntimeContext& context, faio::Task<T> child)
      : context_(&context),
        root_(current_root(context.external_host())),
        child_(std::move(child)) {}

  /** @brief 移动待桥接协程的所有权。 */
  TaskSender(TaskSender&&) = default;
  /** @brief 禁止复制惰性协程所有权。 */
  TaskSender(const TaskSender&) = delete;

  /** @brief 声明 sender 在给定环境中的完成签名。 */
  template <class Self, class Environment = stdexec::env<>>
  static consteval auto get_completion_signatures() noexcept {
    if constexpr (std::is_void_v<T>)
      return stdexec::completion_signatures<stdexec::set_value_t(),
                                            stdexec::set_error_t(std::exception_ptr),
                                            stdexec::set_stopped_t()>{};
    else
      return stdexec::completion_signatures<stdexec::set_value_t(T),
                                            stdexec::set_error_t(std::exception_ptr),
                                            stdexec::set_stopped_t()>{};
  }

  /** @brief 连接 receiver，创建地址固定的异步操作。 */
  template <stdexec::receiver Receiver>
  auto connect(Receiver receiver) && -> TaskOperation<T, Receiver> {
    return {*context_, root_, std::move(child_), std::move(receiver)};
  }

 private:
  faio::runtime::detail::RuntimeContext*
      context_;         /**< 借用运行时上下文，运行时必须在整个操作期间保持存活。 */
  RootHandle root_;     /**< 持有任务图的根状态租约，维持接纳、取消及排空的归属。 */
  faio::Task<T> child_; /**< 尚未启动的子任务，提交或等待时移交协程帧所有权。 */
};
}  // namespace faio::experimental::detail

namespace faio::experimental {
/** @brief 将惰性协程的所有权交给 sender 桥接对象。 */
template <class T>
auto RuntimeRef::as_sender(faio::Task<T> child) const {
  return detail::TaskSender<T>{context(), std::move(child)};
}
}  // namespace faio::experimental
#endif
