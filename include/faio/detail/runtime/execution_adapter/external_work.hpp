/**
 * @file faio/detail/runtime/execution_adapter/external_work.hpp
 * @brief 外部任务图接纳、分派与排空。
 */
#pragma once

#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
#include "faio/detail/coroutine/context/thread_context.hpp"
#include "faio/detail/runtime/common/completion_service.hpp"
#include "faio/detail/coroutine/context/execution_binding.hpp"
#include "faio/detail/runtime/execution_adapter/external_work_types.hpp"
#include "faio/detail/runtime/multi_thread/scheduler/domain_scheduler.hpp"
#include "faio/detail/runtime/common/worker_waker_ref.hpp"
#include <atomic>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <utility>
#include <vector>

namespace faio::runtime::detail {
/** @brief 运行时服务与调度上下文。 */
class RuntimeContext;
}  // namespace faio::runtime::detail

namespace faio::detail {
/** @brief 外部执行节点的终止与清理接口。 */
template <class Derived>
class ExternalWorkNodeApi {
 public:
  /** @brief 为指定目标绑定完成通知协程。 */
  template <auto Function, class Node>
  void bind(this Derived& self, Node& node) {
    self.template bind_notification<Function>(node);
  }

  /** @brief 检查是否持有可执行的通知协程。 */
  bool ready(this const Derived& self) noexcept { return static_cast<bool>(self.notification_); }

  /** @brief 先交出持有的协程帧，再执行恢复；目标可能销毁节点，此后不得再访问节点。 */
  void execute(this Derived& self) noexcept {
    auto notification = std::exchange(self.notification_, {});
    if (!notification)
      std::terminate();
    notification.resume();
  }
};

/** @brief 侵入式单次通知节点。异构目标在 bind 时生成具体通知协程，不保存手写分派回调。 */
class ExternalWorkNode : public ExternalWorkNodeApi<ExternalWorkNode> {
 public:
  /** @brief 构造外部执行图的生命周期节点。 */
  ExternalWorkNode() noexcept = default;
  /** @brief 禁止复制构造外部执行图的生命周期节点。 */
  ExternalWorkNode(const ExternalWorkNode&) = delete;
  /** @brief 禁止复制赋值。 */
  ExternalWorkNode& operator=(const ExternalWorkNode&) = delete;

  /** @brief 销毁外部执行图的生命周期节点。 */
  ~ExternalWorkNode() {
    if (notification_)
      notification_.destroy();
  }

  ExternalWorkNode* next_{}; /**< 侵入式任务队列后继，不拥有后继节点。 */
  ExternalScopeRef scope_{}; /**< 外部任务作用域身份，用于传播根任务归属与取消。 */

 private:
  friend class ExternalWorkNodeApi<ExternalWorkNode>;

  /** @brief 外部执行图的通知协程帧。 */
  class NotificationFrame {
   public:
    /** @brief 协程返回值与挂起协议。 */
    class promise_type {
     public:
      /** @brief 创建协程返回对象。 */
      NotificationFrame get_return_object() noexcept {
        return NotificationFrame{std::coroutine_handle<promise_type>::from_promise(*this)};
      }

      /** @brief 协程创建后保持挂起，等待显式启动。 */
      std::suspend_always initial_suspend() noexcept { return {}; }

      /** @brief 完成后直接销毁协程帧。 */
      std::suspend_never final_suspend() noexcept { return {}; }

      /** @brief 标记无返回值协程完成。 */
      void return_void() noexcept {}

      /** @brief 未捕获异常时终止进程。 */
      void unhandled_exception() noexcept { std::terminate(); }
    };

    /** @brief 构造外部执行图的通知协程帧。 */
    explicit NotificationFrame(std::coroutine_handle<promise_type> frame) noexcept
        : handle_(frame) {}

    /** @brief 禁止复制构造外部执行图的通知协程帧。 */
    NotificationFrame(const NotificationFrame&) = delete;
    /** @brief 禁止复制赋值。 */
    NotificationFrame& operator=(const NotificationFrame&) = delete;

    std::coroutine_handle<promise_type> handle_;

    /** @brief 转出持有的句柄或完成责任。 */
    std::coroutine_handle<> release() noexcept { return std::exchange(handle_, {}); }

    /** @brief 销毁外部执行图的通知协程帧。 */
    ~NotificationFrame() {
      if (handle_)
        handle_.destroy();
    }
  };

  /** @brief 构造完成通知帧。 */
  template <auto Function, class Node>
  static NotificationFrame make_notification(ExternalWorkNode* node) {
    Function(static_cast<Node*>(node));
    co_return;
  }

  /** @brief 绑定执行图终止通知节点。 */
  template <auto Function, class Node>
  void bind_notification(Node& node) {
    static_assert(std::derived_from<Node, ExternalWorkNode>);
    static_assert(requires {
      { Function(&node) } noexcept -> std::same_as<void>;
    });
    if (std::addressof(static_cast<ExternalWorkNode&>(node)) != this)
      throw std::invalid_argument("通知帧必须绑定所属节点");
    auto next_notification = make_notification<Function, Node>(std::addressof(node));
    auto previous = std::exchange(notification_, next_notification.release());
    if (previous)
      previous.destroy();
  }

  std::coroutine_handle<> notification_{}; /**< 拥有未提交或尚未领取的通知帧。 */
};

/** @brief 逻辑退出与共享元数据的生命周期分开管理；退出后的 scheduler 副本不再借用 host。 */
class ExternalRootState : public std::enable_shared_from_this<ExternalRootState> {
 public:
  /** @brief 销毁外部执行图根状态。 */
  ~ExternalRootState();

  /** @brief 取得所属任务或服务的协作停止令牌。 */
  std::stop_token stop_token() const noexcept { return stop_.get_token(); }

  /** @brief 向当前任务及其受控后代传播协作停止请求。 */
  void request_stop() noexcept { stop_.request_stop(); }

  /** @brief 登记子任务的完成责任。 */
  void child_begin() noexcept;
  /** @brief 归还子任务的完成责任。 */
  void child_end() noexcept;
  /** @brief 发布执行节点终止状态。 */
  void terminal() noexcept;
  /** @brief 处理执行图排空通知。 */
  void on_drained(ExternalWorkNode& node) noexcept;

  /** @brief 判断已接受的工作是否全部退出。 */
  bool drained() const noexcept { return retired_.load(std::memory_order_acquire); }

  /** @brief 检查根任务身份是否仍有效。 */
  bool valid() const noexcept { return !drained(); }

  /** @brief 取得外部执行宿主。 */
  ExternalWorkHost& host() const noexcept { return *host_; }

 private:
  friend class ExternalWorkHost;

  /** @brief 构造外部执行图根状态。 */
  explicit ExternalRootState(ExternalWorkHost* host) : host_(host) {}

  ExternalWorkHost* host_{};         /**< retired_ 为 true 后不再解引用此身份地址。 */
  ExternalRootState* next_{};        /**< 根任务侵入式登记链表中的后继，不拥有后继根。 */
  std::size_t identity_{};           /**< 宿主为根任务分配的唯一身份编号。 */
  std::size_t pending_{};            /**< 由 host admission mutex 保护。 */
  bool terminal_{};                  /**< 标记已交付终态，析构据此区分放弃与正常结束。 */
  bool registered_{};                /**< 当前对象是否已经登记到宿主，析构时据此成对撤销。 */
  bool drained_hook_installed_{};    /**< 是否已安装根任务排空钩子，禁止重复安装。 */
  ExternalWorkNode* drained_node_{}; /**< 排空后应交付的稳定分派节点。 */
  std::atomic<bool> retired_{false}; /**< 根任务身份是否已经退役，阻止再次登记或提交后代。 */
  std::stop_source stop_;            /**< 本操作或任务图的停止源，向已登记等待者广播协作取消。 */

  /** @brief 外部根任务停止请求转发器。 */
  class forward_stop {
   public:
    std::stop_source* target_; /**< 接收父级停止传播的目标停止源，回调期间保持有效。 */

    void operator()() const noexcept { target_->request_stop(); }
  };

  std::optional<std::stop_callback<forward_stop>>
      parent_stop_; /**< 向当前根停止源传播父级停止的回调连接。 */
};

/** @brief 外部执行图的生命周期宿主。 */
class ExternalWorkHost : public RuntimeCompletionService {
 public:
  using RootHandle = ExternalRootHandle; /**< 共享拥有外部根任务状态的租约类型。 */
  static constexpr std::size_t automatic_target =
      std::numeric_limits<std::size_t>::max(); /**< 自动选择目标工作线程的哨兵编号。 */
  enum class Phase { ACCEPTING, QUIESCING, DRAINING, STOPPED };

  /** @brief wake 接受已选定 worker 编号；current-thread 只有编号 0。 */
  explicit ExternalWorkHost(std::size_t workers = 1)
      : RuntimeCompletionService(workers), queues_(workers) {}

  /** @brief 禁止复制构造外部执行图的生命周期宿主。 */
  ExternalWorkHost(const ExternalWorkHost&) = delete;
  /** @brief 禁止复制赋值。 */
  ExternalWorkHost& operator=(const ExternalWorkHost&) = delete;

  /** @brief 销毁外部执行图的生命周期宿主。 */
  ~ExternalWorkHost() {
    if (!quiescent())
      std::terminate();
  }

  /** @brief 设置宿主所属的运行时与 I/O 服务上下文。 */
  void set_context(::faio::runtime::detail::RuntimeContext* context) noexcept {
    context_ = context;
  }

  /** @brief 取得关联运行时上下文的借用引用，不延长运行时生命期。 */
  ::faio::runtime::detail::RuntimeContext* context() const noexcept { return context_; }

  /** @brief 读取宿主当前的接纳与关闭阶段。 */
  Phase state() const noexcept { return phase_.load(std::memory_order_acquire); }

  /** @brief 取得外部执行根节点租约。 */
  RootHandle acquire_root() {
    RootHandle root{new ExternalRootState{this}};
    root->parent_stop_.emplace(stop_.get_token(), ExternalRootState::forward_stop{&root->stop_});
    {
      std::lock_guard lock(mutex_);
      if (state() != Phase::ACCEPTING)
        throw std::logic_error("external host is not accepting roots");
      root->identity_ = ++next_identity_;
      root->next_ = roots_head_;
      roots_head_ = root.get();
      root->registered_ = true;
      ++roots_;
    }
    return root;
  }

  /** @brief 判断有效的根任务是否属于本宿主。 */
  bool owns(const RootHandle& root) const noexcept {
    return root && std::addressof(root->host()) == this && root->valid();
  }

  /** @brief 取得指定作用域的根状态租约。 */
  RootHandle lease(ExternalScopeRef scope) const noexcept {
    if (scope.host_ != this || !scope.root_state_ || !scope.root_state_->valid())
      return {};
    return scope.root_state_->weak_from_this().lock();
  }

  /** @brief 取得外部执行子任务租约。 */
  ExternalChildLease acquire_child(ExternalScopeRef scope) const noexcept;

  /** @brief 外部执行通知容量预留。 */
  class Reservation {
   public:
    /** @brief 构造空的外部执行通知预留。 */
    Reservation() noexcept = default;
    /** @brief 禁止复制外部执行通知预留。 */
    Reservation(const Reservation&) = delete;
    /** @brief 禁止复制赋值。 */
    Reservation& operator=(const Reservation&) = delete;

    /** @brief 移动外部执行通知预留，清空源对象。 */
    Reservation(Reservation&& other) noexcept
        : host_(std::exchange(other.host_, nullptr)),
          root_(std::move(other.root_)),
          top_(other.top_) {}

    /** @brief 移动赋值。 */
    Reservation& operator=(Reservation&& other) noexcept {
      reset();
      host_ = std::exchange(other.host_, nullptr);
      root_ = std::move(other.root_);
      top_ = other.top_;
      return *this;
    }

    /** @brief 销毁外部执行通知容量预留。 */
    ~Reservation() { reset(); }

    /** @brief 开始执行后释放接纳预留。 */
    void start() noexcept { reset(); }

    /** @brief 归还宿主接纳预留并释放根状态引用；清空后重复调用不再归还计数。 */
    void reset() noexcept {
      if (auto* host = std::exchange(host_, nullptr))
        host->release_reservation(root_, top_);
      root_.reset();
    }

   private:
    friend class ExternalWorkHost;

    /** @brief 保存宿主、根状态和顶层接纳标志。 */
    Reservation(ExternalWorkHost& host, RootHandle root, bool top) noexcept
        : host_(&host), root_(std::move(root)), top_(top) {}

    ExternalWorkHost* host_{}; /**< 借用外部任务宿主，登记、发布和排空期间由运行时保持存活。 */
    RootHandle root_;          /**< 当前受控任务图的根状态租约，维持接纳、取消与排空归属。 */
    bool top_{};               /**< 是否为顶层接纳租约，停机时与后代接纳采用不同规则。 */
  };

  /** @brief 在宿主状态锁内为已接纳的根任务预留外部操作计数。 */
  Reservation reserve(const RootHandle& root, bool top_level = false) {
    std::lock_guard lock(mutex_);
    if (!owns(root) || state() == Phase::STOPPED || (top_level && state() != Phase::ACCEPTING))
      throw std::logic_error("external operation has no accepted root");
    ++reservations_;
    ++root->pending_;
    if (top_level)
      ++top_reservations_;
    return Reservation{*this, root, top_level};
  }

  /** @brief 完成结果发布者的生命周期保护。 */
  class PublisherGuard {
   public:
    /** @brief 构造完成结果发布者的生命周期保护。 */
    PublisherGuard() noexcept = default;

    /** @brief 构造完成结果发布者的生命周期保护。 */
    explicit PublisherGuard(RootHandle root) noexcept : root_(std::move(root)) {
      if (root_) {
        host_ = std::addressof(root_->host());
        host_->add_work(root_, true);
      }
    }

    /** @brief 禁止复制构造完成结果发布者的生命周期保护。 */
    PublisherGuard(const PublisherGuard&) = delete;
    /** @brief 禁止复制赋值。 */
    PublisherGuard& operator=(const PublisherGuard&) = delete;

    /** @brief 移动构造完成结果发布者的生命周期保护。 */
    PublisherGuard(PublisherGuard&& other) noexcept
        : host_(std::exchange(other.host_, nullptr)), root_(std::move(other.root_)) {}

    /** @brief 销毁完成结果发布者的生命周期保护。 */
    ~PublisherGuard() {
      if (host_)
        host_->release_work(root_, true);
    }

   private:
    ExternalWorkHost* host_{}; /**< 借用外部任务宿主，登记、发布和排空期间由运行时保持存活。 */
    RootHandle root_;          /**< 当前受控任务图的根状态租约，维持接纳、取消与排空归属。 */
  };

  /** @brief 外部执行节点的派发状态。 */
  class Dispatch {
   public:
    /** @brief 构造外部执行节点的派发状态。 */
    Dispatch() noexcept = default;
    /** @brief 禁止复制构造外部执行节点的派发状态。 */
    Dispatch(const Dispatch&) = delete;
    /** @brief 禁止复制赋值。 */
    Dispatch& operator=(const Dispatch&) = delete;

    /** @brief 移动构造外部执行节点的派发状态。 */
    Dispatch(Dispatch&& other) noexcept
        : host_(std::exchange(other.host_, nullptr)),
          node_(other.node_),
          root_(std::move(other.root_)) {}

    /** @brief 销毁外部执行节点的派发状态。 */
    ~Dispatch() {
      if (host_)
        host_->release_dispatch(root_);
    }

    /** @brief 判断是否持有有效状态。 */
    explicit operator bool() const noexcept { return node_ != nullptr; }

    /** @brief 取得执行图节点。 */
    ExternalWorkNode* node() const noexcept { return node_; }

    /** @brief 取得执行图根节点。 */
    const RootHandle& root() const noexcept { return root_; }

    /** @brief 取得结构化任务作用域。 */
    ExternalScopeRef scope() const noexcept { return {host_, root_.get()}; }

   private:
    friend class ExternalWorkHost;

    /** @brief 构造外部执行节点的派发状态。 */
    Dispatch(ExternalWorkHost& host, ExternalWorkNode* node, RootHandle root) noexcept
        : host_(&host), node_(node), root_(std::move(root)) {}

    ExternalWorkHost* host_{}; /**< 借用外部任务宿主，登记、发布和排空期间由运行时保持存活。 */
    ExternalWorkNode* node_{}; /**< 仅调用前读取；guard 析构绝不访问节点。 */
    RootHandle root_;          /**< 当前受控任务图的根状态租约，维持接纳、取消与排空归属。 */
  };

  /** @brief 在结果写入后发布完成握手，只有已经挂起的等待者才重新入队。 */
  void publish(ExternalWorkNode& node, std::size_t target = automatic_target) noexcept {
    publish_with(node, target, [this] { return waker_; });
  }

  /** @brief 自定义宿主可在本次发布中借用具体唤醒服务，不在 host 中擦除或保存它。 */
  template <class W>
  void publish(ExternalWorkNode& node,
               ::faio::runtime::detail::BasicTargetWakerRef<W> waker,
               std::size_t target = automatic_target) noexcept {
    publish_with(node, target, [waker] { return waker; });
  }

 private:
  /** @brief 发布携带结果的完成状态。 */
  template <class SelectWaker>
  void publish_with(ExternalWorkNode& node, std::size_t target, SelectWaker select_waker) noexcept {
    RootHandle root;
    decltype(select_waker()) waker;
    {
      std::lock_guard lock(mutex_);
      if (!node.ready() || state() == Phase::STOPPED)
        std::terminate();
      if (target == automatic_target) {
        const auto* binding = ::faio::detail::current_execution_binding();
        target = binding && binding->external_host() == this ? binding->worker_id()
                                                             : next_worker_++ % queues_.size();
      }
      if (target >= queues_.size())
        std::terminate();
      if (node.scope_.root_state_) {
        if (node.scope_.host_ != this || !node.scope_.root_state_->valid())
          std::terminate();
        root = node.scope_.root_state_->weak_from_this().lock();
        if (!root)
          std::terminate();
        root->pending_ += 2;
      }
      node.next_ = nullptr;
      auto& queue = queues_[target];
      if (queue.tail_)
        queue.tail_->next_ = &node;
      else
        queue.head_ = &node;
      queue.tail_ = &node;
      queue.ready_.store(true, std::memory_order_release);
      ++queued_;
      ++publishers_;
      ++wake_publishers_;
      waker = select_waker();
    }
    waker.wake_worker(target);
    {
      RetirementNotification notification;
      std::lock_guard lock(mutex_);
      --publishers_;
      --wake_publishers_;
      if (root) {
        --root->pending_;
        retire_if_ready_locked(*root, notification);
      }
      signal_locked();
    }
  }

 public:
  /** @brief 在结果写入后发布完成握手，只有已经挂起的等待者才重新入队。 */
  void publish(ExternalWorkNode* node, std::size_t target = automatic_target) noexcept {
    publish(*node, target);
  }

  /** @brief 尝试领取外部提交的条目。 */
  Dispatch try_pop_external(std::size_t worker) noexcept {
    std::lock_guard lock(mutex_);
    auto& queue = queues_[worker];
    auto* node = queue.head_;
    if (!node)
      return {};
    queue.head_ = node->next_;
    if (!queue.head_) {
      queue.tail_ = nullptr;
      queue.ready_.store(false, std::memory_order_release);
    }
    node->next_ = nullptr;
    RootHandle root;
    if (node->scope_.root_state_) {
      root = node->scope_.root_state_->weak_from_this().lock();
      if (!root)
        std::terminate();
    }
    --queued_;
    ++dispatches_;
    return Dispatch{*this, node, std::move(root)};
  }

  /** @brief 判断是否存在就绪任务。 */
  bool has_ready(std::size_t worker) const noexcept {
    return queues_[worker].ready_.load(std::memory_order_acquire);
  }

  /** @brief 停止接纳并等待外部工作静默。 */
  void begin_quiescing() {
    std::lock_guard lock(mutex_);
    if (state() == Phase::ACCEPTING) {
      if (top_reservations_)
        throw std::logic_error("external top-level operation is connected but not started");
      phase_.store(Phase::QUIESCING, std::memory_order_release);
    }
  }

  /** @brief 开始排空已接受的工作。 */
  void begin_draining() noexcept {
    std::lock_guard lock(mutex_);
    if (state() != Phase::STOPPED)
      phase_.store(Phase::DRAINING, std::memory_order_release);
  }

  /** @brief 向当前任务及其受控后代传播协作停止请求。 */
  void request_stop() noexcept {
    stop_.request_stop();
    notify_completion();
  }

  /** @brief 检查当前组件是否已经没有尚未归还的执行、内核引用与完成责任。 */
  bool quiescent() const noexcept {
    std::lock_guard lock(mutex_);
    return !roots_ && !reservations_ && !queued_ && !dispatches_ && !publishers_;
  }

  /** @brief 判断外部执行图是否静默。 */
  bool external_quiescent() const noexcept { return quiescent(); }

  /** @brief 通知外部线程检查完成条件。 */
  void notify_external_completion() noexcept { notify_completion(); }

  /** @brief 发布运行时停止状态。 */
  void mark_stopped() noexcept {
    std::lock_guard lock(mutex_);
    if (roots_ || reservations_ || queued_ || dispatches_ || publishers_)
      std::terminate();
    phase_.store(Phase::STOPPED, std::memory_order_release);
    waker_ = {};
    signal_locked();
  }

 private:
  friend class ExternalRootState;

  /** @brief 外部执行节点退出后的唤醒通知。 */
  class RetirementNotification {
   public:
    ExternalWorkHost* host_{}; /**< 借用外部任务宿主，登记、发布和排空期间由运行时保持存活。 */
    WakerRef waker_{};         /**< 具体调度域借用，唤醒发布尾部仍由 host 票据保护。 */
    std::size_t worker_{};     /**< 节点应在其上执行的工作线程编号。 */

    /** @brief 销毁外部执行节点退出后的唤醒通知。 */
    ~RetirementNotification() {
      if (host_) {
        waker_.wake_worker(worker_);
        std::lock_guard lock(host_->mutex_);
        --host_->publishers_;
        --host_->wake_publishers_;
        host_->signal_locked();
      }
    }
  };

  /** @brief 外部执行节点通知队列。 */
  struct queue_t {
    ExternalWorkNode* head_{};       /**< 最早待执行的外部节点。 */
    ExternalWorkNode* tail_{};       /**< 侵入式队列末节点，追加时无需遍历；空队列为 nullptr。 */
    std::atomic<bool> ready_{false}; /**< 无实验节点时 loop 只读此空提示。 */
  };

  /** @brief 在状态锁内排队执行图排空通知。 */
  void enqueue_drained_locked(ExternalRootState& root,
                              RetirementNotification& notification) noexcept {
    auto* node = std::exchange(root.drained_node_, nullptr);
    if (!node)
      return;
    if (!node->ready() || state() == Phase::STOPPED)
      std::terminate();
    node->scope_ = {};
    node->next_ = nullptr;
    const auto* binding = ::faio::detail::current_execution_binding();
    const auto target = binding && binding->external_host() == this
                            ? binding->worker_id()
                            : next_worker_++ % queues_.size();
    auto& queue = queues_[target];
    if (queue.tail_)
      queue.tail_->next_ = node;
    else
      queue.head_ = node;
    queue.tail_ = node;
    queue.ready_.store(true, std::memory_order_release);
    ++queued_;
    ++publishers_;
    ++wake_publishers_;
    notification.host_ = this;
    notification.waker_ = waker_;
    notification.worker_ = target;
  }

  /** @brief 在状态锁内移除根节点登记。 */
  void remove_root_locked(ExternalRootState& root, RetirementNotification& notification) noexcept {
    auto** link = &roots_head_;
    while (*link && *link != &root)
      link = &(*link)->next_;
    if (*link != &root)
      std::terminate();
    *link = root.next_;
    root.registered_ = false;
    --roots_;
    root.retired_.store(true, std::memory_order_release);
    if (root.terminal_)
      enqueue_drained_locked(root, notification);
    if (!notification.host_) {
      ++publishers_;
      ++wake_publishers_;
      notification.host_ = this;
      notification.waker_ = waker_;
      notification.worker_ = 0;
    }
    signal_locked();
  }

  /** @brief 完成条件满足后撤销根节点登记。 */
  void retire_if_ready_locked(ExternalRootState& root,
                              RetirementNotification& notification) noexcept {
    if (root.registered_ && root.terminal_ && !root.pending_)
      remove_root_locked(root, notification);
  }

  /** @brief 归还宿主的操作接纳预留。 */
  void release_reservation(const RootHandle& root, bool top) noexcept {
    RetirementNotification notification;
    std::lock_guard lock(mutex_);
    --reservations_;
    if (top)
      --top_reservations_;
    --root->pending_;
    retire_if_ready_locked(*root, notification);
    signal_locked();
  }

  /** @brief 登记外部工作计数。 */
  void add_work(const RootHandle& root, bool publisher) noexcept {
    std::lock_guard lock(mutex_);
    if (!owns(root))
      std::terminate();
    ++root->pending_;
    if (publisher)
      ++publishers_;
  }

  /** @brief 归还外部工作计数。 */
  void release_work(const RootHandle& root, bool publisher) noexcept {
    RetirementNotification notification;
    std::lock_guard lock(mutex_);
    --root->pending_;
    if (publisher)
      --publishers_;
    retire_if_ready_locked(*root, notification);
    signal_locked();
  }

  /** @brief 归还派发状态的引用。 */
  void release_dispatch(const RootHandle& root) noexcept {
    RetirementNotification notification;
    std::lock_guard lock(mutex_);
    --dispatches_;
    if (root) {
      --root->pending_;
      retire_if_ready_locked(*root, notification);
    }
    signal_locked();
  }

  /** @brief 登记根节点的子任务。 */
  void root_child(ExternalRootState& root, bool begin) noexcept {
    RetirementNotification notification;
    std::lock_guard lock(mutex_);
    if (!root.registered_)
      std::terminate();
    if (begin)
      ++root.pending_;
    else {
      if (!root.pending_)
        std::terminate();
      --root.pending_;
      retire_if_ready_locked(root, notification);
    }
    signal_locked();
  }

  /** @brief 发布根节点终止状态。 */
  void root_terminal(ExternalRootState& root) noexcept {
    RetirementNotification notification;
    std::lock_guard lock(mutex_);
    root.terminal_ = true;
    retire_if_ready_locked(root, notification);
    signal_locked();
  }

  /** @brief 根状态析构时检查未完成责任，并撤销根任务登记。 */
  void destroy_root(ExternalRootState& root) noexcept {
    RetirementNotification notification;
    std::lock_guard lock(mutex_);
    if (root.pending_)
      std::terminate();
    if (root.registered_)
      remove_root_locked(root, notification);
  }

  /** @brief 安装执行图排空通知节点。 */
  void install_drained_node(ExternalRootState& root, ExternalWorkNode& node) noexcept {
    RetirementNotification notification;
    std::lock_guard lock(mutex_);
    if (root.drained_hook_installed_)
      std::terminate();
    root.drained_hook_installed_ = true;
    root.drained_node_ = &node;
    if (root.retired_.load(std::memory_order_acquire))
      enqueue_drained_locked(root, notification);
  }

  std::vector<queue_t> queues_;                 /**< 每个工作线程独占消费的外部节点 FIFO 集合。 */
  ExternalRootState* roots_head_{};             /**< 宿主当前根任务的侵入式链表头。 */
  std::size_t next_identity_{}, next_worker_{}; /**< 自动分配外部工作目标线程时的轮转位置。 */
  std::size_t roots_{}, reservations_{}, top_reservations_{}, queued_{},
      dispatches_{};                           /**< 已领取且分派守卫尚未退出的外部节点数量。 */
  std::atomic<Phase> phase_{Phase::ACCEPTING}; /**< 宿主接纳、静默、排空与关闭阶段的原子状态。 */
  std::stop_source stop_; /**< 本操作或任务图的停止源，向已登记等待者广播协作取消。 */
  ::faio::runtime::detail::RuntimeContext*
      context_{}; /**< 借用运行时上下文，其生命期必须覆盖本操作。 */
};

/**
 * @brief 派生的原生根任务和阻塞任务可以不带 tracker；独立的子任务责任仍维持根任务的逻辑生命周期。
 * 共享元数据本身不延迟逻辑退出，最后一次 child_end 才归还责任。
 */
class ExternalChildLease {
 public:
  /** @brief 构造外部执行图子任务计数租约。 */
  ExternalChildLease() noexcept = default;

  /** @brief 构造外部执行图子任务计数租约。 */
  explicit ExternalChildLease(std::shared_ptr<ExternalRootState> root) noexcept
      : root_(std::move(root)) {
    if (root_)
      root_->child_begin();
  }

  /** @brief 禁止复制构造外部执行图子任务计数租约。 */
  ExternalChildLease(const ExternalChildLease&) = delete;
  /** @brief 禁止复制赋值。 */
  ExternalChildLease& operator=(const ExternalChildLease&) = delete;

  /** @brief 移动构造外部执行图子任务计数租约。 */
  ExternalChildLease(ExternalChildLease&& other) noexcept : root_(std::move(other.root_)) {}

  /** @brief 移动赋值。 */
  ExternalChildLease& operator=(ExternalChildLease&& other) noexcept {
    reset();
    root_ = std::move(other.root_);
    return *this;
  }

  /** @brief 销毁外部执行图子任务计数租约。 */
  ~ExternalChildLease() { reset(); }

  /** @brief 判断是否持有有效状态。 */
  explicit operator bool() const noexcept { return static_cast<bool>(root_); }

  /** @brief 归还一次子任务完成计数并清空根状态引用；空租约不执行任何操作。 */
  void reset() noexcept {
    if (auto root = std::move(root_))
      root->child_end();
  }

 private:
  std::shared_ptr<ExternalRootState>
      root_; /**< 当前受控任务图的根状态租约，维持接纳、取消与排空归属。 */
};

/** @brief 取得外部执行子任务租约。 */
inline ExternalChildLease ExternalWorkHost::acquire_child(ExternalScopeRef scope) const noexcept {
  return ExternalChildLease{lease(scope)};
}

/** @brief 销毁外部执行图根状态。 */
inline ExternalRootState::~ExternalRootState() {
  parent_stop_.reset();
  if (!retired_.load(std::memory_order_acquire))
    host_->destroy_root(*this);
}

/** @brief 登记子任务的完成责任。 */
inline void ExternalRootState::child_begin() noexcept {
  host_->root_child(*this, true);
}

/** @brief 归还子任务的完成责任。 */
inline void ExternalRootState::child_end() noexcept {
  host_->root_child(*this, false);
}

/** @brief 发布执行节点终止状态。 */
inline void ExternalRootState::terminal() noexcept {
  if (!drained())
    host_->root_terminal(*this);
}

/** @brief 处理执行图排空通知。 */
inline void ExternalRootState::on_drained(ExternalWorkNode& node) noexcept {
  host_->install_drained_node(*this, node);
}

/** @brief 检查根任务身份是否仍有效。 */
inline bool ExternalScopeRef::valid() const noexcept {
  return host_ && root_state_ && std::addressof(root_state_->host()) == host_
         && root_state_->valid();
}

/** @brief 判断是否持有有效状态。 */
inline ExternalScopeRef::operator bool() const noexcept {
  return valid();
}

using ExternalReservation = ExternalWorkHost::Reservation;
using ExternalDispatch = ExternalWorkHost::Dispatch;
using ExternalPublisherGuard = ExternalWorkHost::PublisherGuard;
}  // namespace faio::detail

#include "faio/detail/runtime/common/coroutine_integration.hpp"

#endif
