/**
 * @file faio/detail/io/awaiter/request.hpp
 * @brief 统一请求与协程注册者。
 */
#pragma once
#include "faio/detail/coroutine/context/thread_context.hpp"
#include "faio/detail/io/traits/request.hpp"
#include "faio/detail/common/error.hpp"
#include "faio/detail/coroutine/context/task_context.hpp"
#include "faio/detail/io/core/domain.hpp"
#include <atomic>
#include <concepts>
#include <coroutine>
#include <optional>
#include <stop_token>
#include <type_traits>
#include <utility>
#include "faio/detail/io/platform/error.hpp"

namespace faio::io::detail {
template <OperationKind Kind>
inline constexpr bool validates_construction =
    Kind == OperationKind::CONNECT || Kind == OperationKind::SENDTO
    || Kind == OperationKind::RECVMSG || Kind == OperationKind::SENDMSG
    || Kind == OperationKind::SENDMSG_ZC || Kind == OperationKind::READV
    || Kind == OperationKind::WRITEV || Kind == OperationKind::OPEN2
    || Kind == OperationKind::GETSOCKOPT || Kind == OperationKind::SETSOCKOPT;

/**
 * @brief 与后端无关的 I/O 协程桥接；构造时保存参数，在 await_suspend 中准备并提交稳定状态。
 * @details arming/suspended/completed 门闩保证立即完成和跨线程完成均只恢复一次协程。
 */
template <class IO, class Request, class Submission = BusinessSubmission<Request::kind>>
class IoRegistrantAwaiter : protected CompletionTicket<OperationResult<Request::kind>> {
  static_assert(is_typed_request_v<Request>);
  using ResultType = OperationResult<Request::kind>;
  using CompletionType = CompletionTicket<ResultType>;
  using CompletionType::arm;
  using CompletionType::discard_unaccepted;
  using CompletionType::gate_;

 public:
  using IoRegistrantBaseType =
      IoRegistrantAwaiter; /**< 公开所用的基类别名，供包装约束识别两种策略。 */

  /** @brief 构造注册 I/O 请求的协程等待器。 */
  explicit IoRegistrantAwaiter(Request request,
                               IoContext context = {},
                               bool cancellable = true) noexcept
      : request_(std::move(request)),
        operation_(request_, *this, submission_),
        context_(std::move(context)),
        cancellable_(cancellable) {}

  /**
   * @brief 由请求工厂直接构造 awaiter 持有的成员，避免将临时请求整体移动到成员中。
   * @details 工厂仅创建参数，不注册句柄或提交 I/O；返回的同类型纯右值直接初始化成员。
   * 原按值入口以及公开的请求、取消和选项接口均保留，仅内部单缓冲区构造使用此入口。
   */
  template <class RequestFactoryType>
    requires requires(RequestFactoryType&& factory) {
      { std::forward<RequestFactoryType>(factory)() } -> std::same_as<Request>;
    }
  explicit IoRegistrantAwaiter(
      RequestFactoryType&& factory,
      IoContext context = {},
      bool cancellable = true) noexcept(noexcept(std::forward<RequestFactoryType>(factory)()))
      : request_(std::forward<RequestFactoryType>(factory)()),
        operation_(request_, *this, submission_),
        context_(std::move(context)),
        cancellable_(cancellable) {}

  /** @brief 禁止复制构造注册 I/O 请求的协程等待器。 */
  IoRegistrantAwaiter(const IoRegistrantAwaiter&) = delete;

  /** @brief 禁止复制赋值。 */
  IoRegistrantAwaiter& operator=(const IoRegistrantAwaiter&) = delete;

  /** @brief 移动构造注册 I/O 请求的协程等待器。 */
  IoRegistrantAwaiter(IoRegistrantAwaiter&& other) noexcept
      : request_(std::move(other.request_)),
        submission_(std::move(other.submission_)),
        operation_(request_, *this, submission_),
        start_(other.start_),
        context_(std::move(other.context_)),
        cancellable_(other.cancellable_) {
    this->store_result(other.completion_result());
    operation_.resource_ = std::move(other.operation_.resource_);
  }

  /** @brief 禁止移动赋值。 */
  IoRegistrantAwaiter& operator=(IoRegistrantAwaiter&&) = delete;

  /** @brief 准备阶段不发起 I/O。 */
  bool await_ready() const noexcept { return false; }

  /** @brief 读取当前操作已经解码的具体值。 */
  const Expected<ResultType>& completion_result() const noexcept {
    return CompletionType::completion_result();
  }

  /** @brief 同步返回后区分真实执行完成与接纳前拒绝。 */
  StartDisposition start_disposition() const noexcept {
    switch (start_) {
      case AwaiterStartState::NOT_STARTED:
        return StartDisposition::NOT_STARTED;
      case AwaiterStartState::COMPLETED:
        return StartDisposition::COMPLETED;
      case AwaiterStartState::PENDING:
        return gate_.load(std::memory_order_acquire) == 2 ? StartDisposition::COMPLETED
                                                          : StartDisposition::PENDING;
      case AwaiterStartState::REJECTED:
      case AwaiterStartState::CONSTRUCTION_REJECTED:
        return StartDisposition::REJECTED;
    }
    std::terminate();
  }

  /**
   * @brief 保存恢复目标并提交稳定令牌；仅在门闩成功进入 suspended 状态时挂起。
   * @param handle 等待本次结果的协程；其数据缓冲区须始终有效，直到 await_resume。
   * @return false 表示立即完成或失败，true 表示稍后由调度器恢复一次。
   * @details 发布者可在 submit 内同步完成，也可从其他 worker 或阻塞通道完成。
   * 门闩的 release/acquire 保证 await_resume 能读取已写入的结果。
   */
  bool await_suspend(std::coroutine_handle<> handle) noexcept {
    try {
      return await_suspend_impl(
          handle,
          ::faio::detail::capture_resume_target(::faio::detail::current_scheduler(), false));
    } catch (const std::overflow_error&) {
      set_error(EAGAIN);
      return false;
    } catch (...) {
      set_error(ECANCELED);
      return false;
    }
  }

  /** @brief 按任务的静态调度器类型从注册线程捕获恢复目标。 */
  template <class Promise>
    requires ::faio::detail::has_task_scheduler_type<Promise>
  bool await_suspend(std::coroutine_handle<Promise> handle) {
    try {
      return await_suspend_impl(
          handle,
          ::faio::detail::capture_current_resume_target<typename Promise::SchedulerType>(false));
    } catch (const std::overflow_error&) {
      set_error(EAGAIN);
      return false;
    }
  }

 protected:
  /** @brief 原生句柄导出后关闭责任归调用方，不再占用服务的孤立结果额度。 */
  void release_result_cleanup() const noexcept { operation_.release_result_cleanup(); }

  void set_error(int error) noexcept {
    this->store_result(std::unexpected{decode_io_error(error)});
    if (start_ != AwaiterStartState::CONSTRUCTION_REJECTED)
      start_ = AwaiterStartState::REJECTED;
  }

  void set_construction_error(int error) noexcept
    requires validates_construction<Request::kind>
  {
    set_error(error);
    start_ = AwaiterStartState::CONSTRUCTION_REJECTED;
  }

 private:
  /** @brief 共享原请求、结果和 gate；调用方仅选择已有的完成消费者。 */
  template <class S>
  bool await_suspend_impl(std::coroutine_handle<> handle,
                          ::faio::detail::BasicResumeTarget<S> scheduler) noexcept {
    if (start_ == AwaiterStartState::CONSTRUCTION_REJECTED)
      return false;
    start_ = AwaiterStartState::REJECTED;
    auto* domain = operation_.resource_ ? operation_.resource_->owner_.get() : nullptr;
    IoContext context;
    if (!domain) {
      context = context_ ? context_ : IoContext::current();
      if (!context) {
        set_error(ECANCELED);
        return false;
      }
      domain = ::faio::io::detail::context_domain(context).get();
    }
    if (!operation_.resource_ && !operation_.bypass_resource_registration() && request_.fd_ >= 0
        && request_.kind != OperationKind::OPEN && request_.kind != OperationKind::OPEN2
        && request_.kind != OperationKind::SOCKET) {
      operation_.resource_ = domain->find_raw_resource(request_.fd_, !context_);
      if (operation_.resource_ && operation_.resource_->owner_)
        domain = operation_.resource_->owner_.get();
    }
    if (operation_.resource_ && !operation_.resource_->owner_) {
      try {
        domain->bind(operation_.resource_);
      } catch (const std::system_error& e) {
        if (e.code().value() != EXDEV || !operation_.resource_->owner_) {
          set_error(e.code().value());
          return false;
        }
      } catch (...) {
        set_error(ENOMEM);
        return false;
      }
    }
    if (operation_.resource_ && operation_.resource_->owner_)
      domain = operation_.resource_->owner_.get();
    const auto& stop = ::faio::detail::current_thread_context().task_ctx_.stop_token_;

    if (const auto immediate =
            domain->try_immediate(request_, operation_, cancellable_ && stop.stop_requested())) {
      this->store_result(OperationResultTraits<Request::kind>::decode(
          request_, immediate->result_, 0, operation_.resource_.get()));
      start_ = immediate->disposition_ == StartDisposition::REJECTED ? AwaiterStartState::REJECTED
                                                                     : AwaiterStartState::COMPLETED;
      if (immediate->disposition_ == StartDisposition::REJECTED)
        discard_unaccepted();
      else
        gate_.store(2, std::memory_order_release);
      return false;
    }
    if (!scheduler) {
      set_error(ECANCELED);
      return false;
    }
    try {
      scheduler.reserve();
      arm(scheduler, handle);
    } catch (const std::overflow_error&) {
      set_error(EAGAIN);
      return false;
    } catch (const std::logic_error&) {
      set_error(EALREADY);
      return false;
    } catch (...) {
      set_error(ENOMEM);
      return false;
    }
    const CompletionTarget completion{*this};

    domain_ = domain->shared_from_this();
    int error{};
    operation_.lifetime_.initiating_.store(true, std::memory_order_relaxed);
    const auto token =
        domain->prepare_submit(request_, operation_, completion, error, stop, cancellable_);
    if (!token.value_) {
      discard_unaccepted();
      set_error(error);
      return false;
    }
    start_ = AwaiterStartState::PENDING;
    if (gate_.load(std::memory_order_acquire) != 2 && cancellable_ && stop.stop_possible())
      stop_callback_.emplace(stop, cancel_callback{domain_, token});
    domain->release_initiating(operation_);
    unsigned char arming = 0;
    return gate_.compare_exchange_strong(arming, 1, std::memory_order_acq_rel);
  }

 public:
  /** @brief 保存单调时钟的绝对截止时间，由提交与驱动协议仲裁超时。 */
  auto set_timeout_at(std::chrono::steady_clock::time_point deadline) && noexcept -> IO {
    submission_.set_deadline(deadline);
    return std::move(*static_cast<IO*>(this));
  }

  /** @brief 保存单调时钟的绝对截止时间，由提交与驱动协议仲裁超时。 */
  auto set_timeout_at(std::chrono::steady_clock::time_point deadline) & noexcept -> IO& {
    submission_.set_deadline(deadline);
    return *static_cast<IO*>(this);
  }

  /** @brief 将相对时长转换为单调时钟截止时间，保存到本次等待中。 */
  auto set_timeout(std::chrono::milliseconds duration) && noexcept -> IO {
    return std::move(*this).set_timeout_at(std::chrono::steady_clock::now() + duration);
  }

  /** @brief 将相对时长转换为单调时钟截止时间，保存到本次等待中。 */
  auto set_timeout(std::chrono::milliseconds duration) & noexcept -> IO& {
    return set_timeout_at(std::chrono::steady_clock::now() + duration);
  }

  /** @brief 设置组合操作的稳定身份，后续请求据此核对方向预留。 */
  auto reservation(void* owner) && noexcept -> IO {
    submission_.reserve_direction(owner, false);
    return std::move(*static_cast<IO*>(this));
  }

  /** @brief 设置组合操作的稳定身份，后续请求据此核对方向预留。 */
  auto reservation(void* owner) & noexcept -> IO& {
    submission_.reserve_direction(owner, false);
    return *static_cast<IO*>(this);
  }

  /**
   * @brief 将取得组合操作方向租约与首个实际 I/O 合并，不增加协程或后台线程。
   * @param owner 地址稳定的组合帧身份，须由 direction_lease 在所有退出路径上释放。
   * @details 原生后端在 submit 的同一把锁内取得租约；就绪后端在即时尝试前取得。
   * EAGAIN 或短写后仍保持排他。本方法仅作声明，不直接取得执行权。
   */
  auto establish_reservation(void* owner) && noexcept -> IO {
    submission_.reserve_direction(owner, true);
    return std::move(*static_cast<IO*>(this));
  }

  /** @brief 声明在首个实际 I/O 的仲裁点取得组合操作的方向预留。 */
  auto establish_reservation(void* owner) & noexcept -> IO& {
    submission_.reserve_direction(owner, true);
    return *static_cast<IO*>(this);
  }

  /**
   *  @brief 为字节流声明空缓冲区是立即成功的无操作；datagram
   * 接口必须保持默认关闭。
   * @param enabled 是否应用流式空读写规则；真实非空请求始终执行原系统调用。
   */
  auto empty_success(bool enabled = true) && noexcept -> IO {
    submission_.allow_empty(enabled);
    return std::move(*static_cast<IO*>(this));
  }

  /** @brief 声明字节流空负载可立即成功；数据报不能隐式套用此规则。 */
  auto empty_success(bool enabled = true) & noexcept -> IO& {
    submission_.allow_empty(enabled);
    return *static_cast<IO*>(this);
  }

  /** @brief 为本次请求保存共享资源租约，保持句柄身份及所属 I/O 域不变。 */
  auto with_resource(ResourcePtr resource) && noexcept -> IO {
    operation_.resource_ = std::move(resource);
    return std::move(*static_cast<IO*>(this));
  }

  /** @brief 为本次请求保存共享资源租约，保持句柄身份及所属 I/O 域不变。 */
  auto with_resource(ResourcePtr resource) & noexcept -> IO& {
    operation_.resource_ = std::move(resource);
    return *static_cast<IO*>(this);
  }

  /** @brief 显式指定请求上下文；已经绑定资源的归属仍按资源协议校验。 */
  auto with_context(IoContext context) && noexcept -> IO {
    context_ = std::move(context);
    return std::move(*static_cast<IO*>(this));
  }

  /** @brief 显式指定请求上下文；已经绑定资源的归属仍按资源协议校验。 */
  auto with_context(IoContext context) & noexcept -> IO& {
    context_ = std::move(context);
    return *static_cast<IO*>(this);
  }

 protected:
  Request request_; /**< 具体参数在启动后保持地址稳定。 */
  Submission submission_;
  TypedOperation<Request> operation_;

 private:
  enum class AwaiterStartState : std::uint8_t {
    NOT_STARTED,
    COMPLETED,
    PENDING,
    REJECTED,
    CONSTRUCTION_REJECTED
  };
  AwaiterStartState start_{AwaiterStartState::NOT_STARTED};

  /** @brief 协作取消回调。 */
  class cancel_callback {
   public:
    std::shared_ptr<IoDomain>
        domain_;              /**< 共享持有所属 I/O 域，使其在取消回调和完成发布期间保持有效。 */
    operation_token_t token_; /**< 包含槽位和代际的操作身份，防止取消或完成事件命中过期操作。 */

    void operator()() const noexcept {
      auto service = domain_;
      const auto identity = token_;
      service->request_cancel(identity);
    }
  };

  IoContext context_;      /**< 持有所属 I/O 上下文租约，用于资源归属、服务选择与安全排空。 */
  bool cancellable_{true}; /**< 是否订阅任务取消；必须排空的清理请求可显式关闭取消。 */
  std::shared_ptr<IoDomain> domain_; /**< 取消回调不借用运行时 worker 的地址。 */
  std::optional<std::stop_callback<cancel_callback>>
      stop_callback_; /**< 按需就地保存的停止回调，析构时注销并等待在途回调结束。 */
};

}  // namespace faio::io::detail
