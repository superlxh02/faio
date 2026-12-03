/**
 * @file faio/detail/experimental/execution/scheduler.hpp
 * @brief 调度接口。
 */
#ifndef FAIO_DETAIL_EXPERIMENTAL_EXECUTION_SCHEDULER_HPP
#define FAIO_DETAIL_EXPERIMENTAL_EXECUTION_SCHEDULER_HPP
#include "faio/detail/coroutine/context/current_context.hpp"
#include "faio/detail/experimental/runtime_facade.hpp"
#include "faio/detail/experimental/execution/backend.hpp"
#include "faio/detail/runtime/execution_adapter/external_work.hpp"
#include <concepts>
#include <memory>
#include <type_traits>

namespace faio::experimental {
namespace detail {
using ExternalHost = faio::detail::ExternalWorkHost;
using RootHandle = ExternalHost::RootHandle;

/** @brief 从 receiver 环境查询其所属的外部任务图。 */
class GetExternalRoot {
 public:
  /** @brief 标记任务图查询可随环境转发。 */
  static constexpr bool query(stdexec::forwarding_query_t) noexcept { return true; }

  /** @brief 读取环境提供的外部任务图租约。 */
  template <class Environment>
    requires requires(const Environment& env, const GetExternalRoot& query) { env.query(query); }
  auto operator()(const Environment& env) const noexcept {
    return env.query(*this);
  }
};

inline constexpr GetExternalRoot get_external_root{};

/** @brief 借用当前执行上下文中属于指定宿主的任务图。 */
inline auto current_root(ExternalHost& host) noexcept -> RootHandle {
  const auto scope = ::faio::detail::current_task_context().external_scope_;
  if (scope.host_ == &host && scope.root_state_ && scope.root_state_->valid())
    return scope.root_state_->weak_from_this().lock();
  return {};
}

/** @brief 验证绑定的任务图或向宿主申请独立根任务。 */
template <class Environment>
auto resolve_root(ExternalHost& host, RootHandle bound, const Environment& env) -> RootHandle {
  if (bound && bound->valid()) {
    if (&bound->host() != &host)
      throw std::logic_error("faio experimental: cross-runtime root binding");
    return bound;
  }
  if constexpr (requires { get_external_root(env); }) {
    auto root = get_external_root(env);
    if (root && root->valid() && &root->host() == &host) {
      return root;
    }
  }
  if (auto root = current_root(host))
    return root;
  return host.acquire_root();
}

/** @brief 将 receiver 的完成通知投递到目标运行时。 */
template <faio::runtime::Mode Mode, class Receiver>
class ScheduleOperation {
  using TokenType = stdexec::stop_token_of_t<
      stdexec::env_of_t<Receiver>>; /**< 从接收器环境推导的停止令牌类型。 */
 public:
  using operation_state_concept =
      stdexec::operation_state_tag; /**< 标记该类型为操作状态，连接后其地址必须保持不变。 */

  /** @brief 解析任务图并预留调度操作的接纳责任。 */
  ScheduleOperation(ExternalHost& host, RootHandle bound, Receiver receiver)
      : receiver_(std::move(receiver)),
        token_(stdexec::get_stop_token(stdexec::get_env(receiver_))),
        root_(resolve_root(host, bound, stdexec::get_env(receiver_))),
        owns_root_(!(bound && bound->valid())
                   && !bound_root_visible(host, stdexec::get_env(receiver_))),
        reservation_(host.reserve(root_, owns_root_)) {
    node_.template bind<&dispatch>(node_);
    node_.owner_ = this;
    node_.scope_ = {&host, root_.get()};
  }

  /** @brief 禁止复制或移动调度操作的稳定地址。 */
  ScheduleOperation(const ScheduleOperation&) = delete;
  /** @brief 禁止复制或移动调度操作的稳定地址。 */
  ScheduleOperation(ScheduleOperation&&) = delete;
  /** @brief 禁止复制独占的执行状态。 */
  ScheduleOperation& operator=(const ScheduleOperation&) = delete;
  /** @brief 禁止移动稳定操作状态。 */
  ScheduleOperation& operator=(ScheduleOperation&&) = delete;

  /** @brief 检查已启动调度操作的终态责任。 */
  ~ScheduleOperation() {
    if (started_ && !terminal_)
      std::terminate();
  }

  /** @brief 按执行协议启动已连接的操作，此后只能交付一次终态。 */
  void start() noexcept {
    if (std::exchange(started_, true))
      std::terminate();
    auto reservation = std::move(reservation_);
    root_->host().publish(node_);
    reservation.start();
  }

 private:
  /** @brief 检查环境或当前执行上下文是否已绑定任务图。 */
  template <class Environment>
  static bool bound_root_visible(ExternalHost& host, const Environment& env) noexcept {
    if constexpr (requires { get_external_root(env); }) {
      auto root = get_external_root(env);
      if (root && root->valid() && &root->host() == &host)
        return true;
    }
    return static_cast<bool>(current_root(host));
  }

  /** @brief 投递调度操作完成的稳定节点。 */
  struct ready_node_t : faio::detail::ExternalWorkNode {
    ScheduleOperation* owner_{}; /**< 借用所属调度操作；该操作在回调或等待期间不得移动或销毁。 */
  } node_;                       /**< 内嵌的调度完成节点，从入队到完成交接期间不得移动。 */

  /** @brief 在目标运行时交付调度完成或停止终态。 */
  static void dispatch(ready_node_t* node) noexcept {
    auto& operation = *node->owner_;
    auto root = operation.root_;
    const bool stopped = operation.token_.stop_requested() || root->stop_token().stop_requested();
    const bool own = operation.owns_root_;
    operation.terminal_ = true;
    auto receiver = std::move(operation.receiver_);
    if (own)
      root->terminal();
    if constexpr (!stdexec::unstoppable_token<TokenType>) {
      if (stopped) {
        stdexec::set_stopped(std::move(receiver));
        return;
      }
    }
    stdexec::set_value(std::move(receiver));
  }

  Receiver receiver_; /**< 接收操作结果的接收器，完成时将其移出，允许回调销毁当前操作。 */
  TokenType token_;   /**< 从接收器环境捕获的停止令牌，用于启动与结果交付前的取消检查。 */
  RootHandle root_;   /**< 持有任务图的根状态租约，维持接纳、取消及排空的归属。 */
  bool owns_root_;    /**< 标记本操作是否承担根任务的完成责任。 */
  faio::detail::ExternalReservation
      reservation_; /**< 启动前预留的任务图接纳租约，发布成功后移交执行责任。 */
  bool started_{};  /**< 记录操作是否已启动，防止重复启动，或误将预留按未启动状态退还。 */
  bool terminal_{}; /**< 记录是否已交付终态，析构时据此区分放弃操作与正常结束。 */
};
}  // namespace detail

/** @brief 在目标运行时交付完成通知的 sender。 */
template <faio::runtime::Mode Mode>
class ScheduleSender;

/** @brief 关联运行时与任务图的 sender 调度器。 */
template <faio::runtime::Mode Mode>
class ExecutionScheduler {
 public:
  using scheduler_concept =
      stdexec::scheduler_tag; /**< 标记该类型为 sender/receiver 协议中的调度器。 */

  /** @brief 借用运行时并捕获可选的任务图租约。 */
  explicit ExecutionScheduler(faio::runtime::detail::RuntimeContext& context,
                              detail::RootHandle root = {}) noexcept
      : context_(&context), root_(std::move(root)) {}

  /** @brief 创建在目标运行时完成的调度 sender。 */
  auto schedule() const noexcept -> ScheduleSender<Mode>;

  /** @brief 返回完成值与停止终态使用的调度器。 */
  template <class Completion>
    requires std::same_as<Completion, stdexec::set_value_t>
             || std::same_as<Completion, stdexec::set_stopped_t>
  auto query(stdexec::get_completion_scheduler_t<Completion>) const noexcept -> ExecutionScheduler {
    return *this;
  }

  /** @brief 返回完成域的默认定制入口。 */
  template <class Completion>
    requires std::same_as<Completion, stdexec::set_value_t>
             || std::same_as<Completion, stdexec::set_stopped_t>
  auto query(stdexec::get_completion_domain_t<Completion>) const noexcept
      -> stdexec::default_domain {
    return {};
  }

  /** @brief 返回 sender 的默认执行域。 */
  auto query(stdexec::get_domain_t) const noexcept -> stdexec::default_domain { return {}; }

  /** @brief 返回当前调度模式的前向进展保证。 */
  auto query(stdexec::get_forward_progress_guarantee_t) const noexcept
      -> stdexec::forward_progress_guarantee {
    return Mode == faio::runtime::Mode::CURRENT_THREAD
               ? stdexec::forward_progress_guarantee::weakly_parallel
               : stdexec::forward_progress_guarantee::parallel;
  }

  /** @brief 比较调度器是否引用同一运行时。 */
  bool operator==(const ExecutionScheduler& other) const noexcept {
    return context_ == other.context_;
  }

  /** @brief 取得关联运行时上下文的借用引用，不延长运行时生命期。 */
  auto context() const noexcept -> faio::runtime::detail::RuntimeContext& { return *context_; }

  /** @brief 返回关联任务图的根状态租约。 */
  auto root() const noexcept -> const detail::RootHandle& { return root_; }

 private:
  faio::runtime::detail::RuntimeContext*
      context_;             /**< 借用运行时上下文，运行时必须在整个操作期间保持存活。 */
  detail::RootHandle root_; /**< 持有任务图的根状态租约，维持接纳、取消及排空的归属。 */
};

/** @brief 在目标运行时交付完成通知的 sender。 */
template <faio::runtime::Mode Mode>
class ScheduleSender {
 public:
  using sender_concept = stdexec::sender_tag; /**< 标记该类型为 sender/receiver 协议中的发送器。 */

  /** @brief 捕获调度操作所需的运行时调度器。 */
  explicit ScheduleSender(ExecutionScheduler<Mode> scheduler) noexcept
      : scheduler_(std::move(scheduler)) {}

  /** @brief 以运行时调度器提供 sender 的环境查询。 */
  auto get_env() const noexcept -> ExecutionScheduler<Mode> { return scheduler_; }

  /** @brief 声明 sender 在给定环境中的完成签名。 */
  template <class Self, class Environment = stdexec::env<>>
  static consteval auto get_completion_signatures() noexcept {
    using Token = stdexec::stop_token_of_t<Environment>;
    if constexpr (stdexec::unstoppable_token<Token>)
      return stdexec::completion_signatures<stdexec::set_value_t()>{};
    else
      return stdexec::completion_signatures<stdexec::set_value_t(), stdexec::set_stopped_t()>{};
  }

  /** @brief 连接 receiver，创建地址固定的异步操作。 */
  template <stdexec::receiver Receiver>
  auto connect(Receiver receiver) const -> detail::ScheduleOperation<Mode, Receiver> {
    return {scheduler_.context().external_host(), scheduler_.root(), std::move(receiver)};
  }

 private:
  ExecutionScheduler<Mode>
      scheduler_; /**< 保存目标调度器，跨线程完成时用它将续体投递回所属运行时。 */
};

/** @brief 创建在目标运行时完成的调度 sender。 */
template <faio::runtime::Mode Mode>
auto ExecutionScheduler<Mode>::schedule() const noexcept -> ScheduleSender<Mode> {
  return ScheduleSender<Mode>{*this};
}

/** @brief 取得当前线程模式的调度器，模式不符时抛出异常。 */
inline auto RuntimeRef::get_current_thread_scheduler() const -> CurrentThreadScheduler {
  if (mode() != faio::runtime::Mode::CURRENT_THREAD)
    throw std::logic_error("faio experimental: current-thread scheduler unavailable");
  auto root = detail::current_root(context().external_host());
  if (!context().running() && !root)
    throw std::logic_error("faio experimental: current-thread scheduler unavailable");
  return CurrentThreadScheduler{context(), std::move(root)};
}

/** @brief 取得多工作线程模式的调度器；模式不符时抛出异常。 */
inline auto RuntimeRef::get_multi_thread_scheduler() const -> MultiThreadScheduler {
  if (mode() != faio::runtime::Mode::MULTI_THREAD)
    throw std::logic_error("faio experimental: multi-thread scheduler unavailable");
  auto root = detail::current_root(context().external_host());
  if (!context().running() && !root)
    throw std::logic_error("faio experimental: multi-thread scheduler unavailable");
  return MultiThreadScheduler{context(), std::move(root)};
}

/** @brief 返回与运行时固定模式匹配的调度器。 */
template <faio::runtime::Mode Mode>
auto detail::RuntimeOwner<Mode>::get_scheduler() noexcept -> ExecutionScheduler<Mode> {
  auto root = detail::current_root(context_.external_host());
  if (!context_.running() && !root) {
    std::fputs("faio experimental: get_scheduler on stopped runtime\n", stderr);
    std::terminate();
  }
  return ExecutionScheduler<Mode>{context_, std::move(root)};
}

static_assert(stdexec::scheduler<CurrentThreadScheduler>);
static_assert(stdexec::scheduler<MultiThreadScheduler>);
}  // namespace faio::experimental
#endif
