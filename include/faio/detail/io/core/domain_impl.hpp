/**
 * @file faio/detail/io/core/domain_impl.hpp
 * @brief 资源与操作状态域。
 */
#pragma once
#include "faio/detail/coroutine/context/thread_context.hpp"
#include "faio/detail/common/error.hpp"
#include "faio/detail/io/backend/factory.hpp"
#include "faio/detail/io/core/capabilities.hpp"
#include "faio/detail/io/core/config.hpp"
#include "faio/detail/io/core/deadline_heap.hpp"
#include "faio/detail/io/core/context.hpp"
#include "faio/detail/io/core/operation_state.hpp"
#include "faio/detail/io/core/operation_registry.hpp"
#include "faio/detail/io/core/placement.hpp"
#include "faio/detail/io/core/session.hpp"
#include "faio/detail/io/core/request_rules.hpp"
#include "faio/detail/io/core/resource_state.hpp"
#include "faio/detail/io/core/operation_dispatch.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <functional>
#include <mutex>
#include <span>
#include <stop_token>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace faio::io::detail {
/** @brief 同一域中仍须归还捕获或执行尾声的工作，由独立票据持有。 */
class CallbackReturnState {
 public:
  explicit CallbackReturnState(IoDomain* value) noexcept : owner_(value) {}

  IoDomain* owner_;
  std::atomic<std::size_t> pending_{};
  std::mutex mutex_;
  std::condition_variable changed_;
};

/**
 * @brief 管理资源归属、带代际身份、方向执行权和完成交付。
 * @details 单资源操作由资源锁串行化，无资源操作使用节点锁；条带锁只保护身份查找借用。
 * 身份分片保护接纳容量，资源索引锁只处理控制面；driver_mutex_ 保证单一事件消费者。
 * 原生引用排空后先撤销身份，消费者在锁外执行，发布返回后归还业务容量。
 */
class IoDomain : public std::enable_shared_from_this<IoDomain> {
  friend class DescriptorService;
  friend class BlockingJobLease;
  using EventBuffer = std::array<backend_event_t, 256>;

  /** @brief 暂存 epoll 已返回的事件值；驱动锁独占缓冲和游标。 */
  class RetainedEventBatch {
   public:
    /** @brief 判断批次是否还有未交付事件。 */
    bool has_pending() const noexcept { return next_ < end_; }

    /** @brief 交付一片事件，同时遵守调用方的事件预算。 */
    std::span<const backend_event_t> take(std::size_t budget) noexcept {
      const auto count = std::min({std::size_t{8}, budget, end_ - next_});
      const auto result = std::span<const backend_event_t>{events_}.subspan(next_, count);
      next_ += count;
      return result;
    }

    EventBuffer events_;
    std::size_t next_{};
    std::size_t end_{};
  };

  /** @brief 唤醒与尾部责任归还同锁完成，归零后不再访问域。 */
  static void finish_callback_return(CallbackReturnState& state) noexcept {
    {
      std::lock_guard lock(state.mutex_);
      if (!state.pending_.load(std::memory_order_relaxed))
        std::terminate();
      state.owner_->wake();
      state.pending_.fetch_sub(1, std::memory_order_acq_rel);
    }
    state.changed_.notify_all();
  }

  /** @brief 首次登记在停机栅栏内取得执行期，最后唤醒完成后才归还。 */
  class ResourceBindingGuard {
   public:
    explicit ResourceBindingGuard(std::shared_ptr<IoDomain> owner) : owner_(std::move(owner)) {
      std::lock_guard index_lock(owner_->mutex_);
      if (owner_->stopped())
        throw std::system_error(ECANCELED, std::generic_category());
      owner_->bindings_active_.fetch_add(1, std::memory_order_relaxed);
    }

    ResourceBindingGuard(const ResourceBindingGuard&) = delete;
    ResourceBindingGuard& operator=(const ResourceBindingGuard&) = delete;

    ~ResourceBindingGuard() {
      owner_->wake();
      owner_->bindings_active_.fetch_sub(1, std::memory_order_acq_rel);
    }

   private:
    std::shared_ptr<IoDomain> owner_;
  };

  class OperationPin {
   public:
    OperationPin() = default;

    OperationPin(std::shared_ptr<IoDomain> service, OperationState* operation) noexcept
        : service_(std::move(service)),
          operation_(operation),
          token_(operation ? operation->token_ : operation_token_t{}) {}

    OperationPin(const OperationPin&) = delete;
    OperationPin& operator=(const OperationPin&) = delete;

    OperationPin(OperationPin&& other) noexcept
        : service_(std::move(other.service_)),
          operation_(std::exchange(other.operation_, nullptr)),
          token_(other.token_) {}

    ~OperationPin() {
      if (operation_)
        service_->release_pin(*operation_, token_);
    }

    OperationState* get() const noexcept { return operation_; }

    explicit operator bool() const noexcept { return operation_ != nullptr; }

   private:
    std::shared_ptr<IoDomain> service_;
    OperationState* operation_{};
    operation_token_t token_{};
  };

  OperationPin pin(operation_token_t token) noexcept {
    const auto index = static_cast<std::uint32_t>(token.value_);
    if (index != UINT32_MAX)
      return {shared_from_this(), registry_.pin(token)};
    std::lock_guard lock(controls_mutex_);
    const auto found = native_controls_.find(token.value_);
    auto* operation = found == native_controls_.end() ? nullptr : found->second.operation_;
    if (operation)
      operation->lifetime_.borrowers_.fetch_add(1, std::memory_order_relaxed);
    return {shared_from_this(), operation};
  }

  void release_pin(OperationState& operation, [[maybe_unused]] operation_token_t token) noexcept {
    auto borrowers = operation.lifetime_.borrowers_.load(std::memory_order_relaxed);
    while (borrowers > 2) {
      if (operation.lifetime_.borrowers_.compare_exchange_weak(
              borrowers, borrowers - 1, std::memory_order_acq_rel))
        return;
    }
    claimed_completion_t delivery;
    {
      std::lock_guard lock(completed_mutex_);
      const auto previous = operation.lifetime_.borrowers_.fetch_sub(1, std::memory_order_acq_rel);
      if (previous < 2)
        std::terminate();
      const auto* thread = ::faio::detail::try_current_thread_context();
      if (previous == 2 && (!thread || thread->io_.driver_domain_ != this))
        delivery = claim_completed_locked(operation);
    }
    if (delivery.operation_)
      publish_claimed(std::move(delivery));
  }

  static std::mutex& operation_mutex(OperationState& operation) noexcept {
    return operation.resource_ ? operation.resource_->mutex_ : operation.gate_;
  }

  static native_registration_t registration(NativeDescriptor descriptor,
                                            const ResourceState& resource) noexcept {
#if defined(_WIN32)
    return {static_cast<std::uintptr_t>(descriptor), resource.native_kind_};
#else
    (void)resource;
    return {static_cast<std::uintptr_t>(descriptor), NativeHandleKind::POSIX_DESCRIPTOR};
#endif
  }

  void resolve_resource(OperationState& operation) {
    auto& request = operation.request_;
    if (operation.resource_ || operation.bypass_resource_registration() || request.fd_ < 0
        || operation.dispatch_->creates_unbound_handle_)
      return;
    operation.resource_ = borrow(request.fd_);
  }

  /** @brief 资源接纳成功前按实际规模预留停机快照容量。 */
  void reserve_shutdown_resource_snapshot(std::size_t required) {
    const auto capacity = shutdown_resources_.capacity();
    if (capacity >= required)
      return;
    const auto grown = capacity ? (capacity <= max_resources_ / 2 ? capacity * 2 : max_resources_)
                                : std::min<std::size_t>(8, max_resources_);
    shutdown_resources_.reserve(std::max(required, grown));
  }

  void release_control_reservation(operation_token_t token) noexcept {
    std::lock_guard lock(controls_mutex_);
    const auto found = native_controls_.find(token.value_);
    if (found != native_controls_.end() && !found->second.operation_)
      native_controls_.erase(found);
  }

  OperationOwner make_close_record() {
    TypedRequest<OperationKind::CLOSE> parameters;
    auto record = std::make_unique<CloseOperation>(std::move(parameters));
    if (!supports_native(OperationKind::CLOSE))
      record->prepare_cleanup(cleanup_);
    record->dispatch_ = &dispatch_for<TypedRequest<OperationKind::CLOSE>>();
    ControlRegistration registration;
    registration.owner_ = shared_from_this();
    registration.release_ = [](IoDomain& service, operation_token_t token) noexcept {
      service.release_control_reservation(token);
    };
    {
      std::lock_guard lock(controls_mutex_);
      if (native_controls_.size() >= max_resources_ + registry_.capacity()
          || next_control_ == UINT32_MAX)
        throw std::system_error(EAGAIN, std::generic_category());
      record->slot_ = UINT32_MAX;
      record->token_ = {(static_cast<std::uint64_t>(++next_control_) << 32) | UINT32_MAX};
      native_controls_.try_emplace(record->token_.value_);
    }
    registration.token_ = record->token_;
    record->set_control_registration(std::move(registration));
    return record;
  }

  void reserve_result_cleanup(OperationState& operation) {
    if (auto* slot = operation.dispatch_->cleanup_slot_(operation); slot && !*slot)
      *slot = make_close_record();
#if defined(_WIN32)
    if (auto* slot = operation.dispatch_->cleanup_slot_(operation); slot && *slot)
      (*slot)->request_.native_kind_ = operation.request_.native_kind_;
#endif
    if (operation.dispatch_->close_ && !operation.resource_
        && !supports_native(OperationKind::CLOSE))
      operation.dispatch_->prepare_cleanup_(operation, cleanup_);
    if (operation.dispatch_->close_ && operation.resource_) {
      auto& resource = *operation.resource_;
      bool missing;
      {
        std::lock_guard lock(resource.mutex_);
        missing = !resource.close_record_ && !resource.closing_ && resource.fd() >= 0;
      }
      if (missing) {
        auto prepared = make_close_record();
        {
          std::lock_guard lock(resource.mutex_);
          if (!resource.close_record_ && !resource.closing_ && resource.fd() >= 0)
            resource.close_record_ = std::move(prepared);
        }
      }
    }
  }

  operation_token_t prepare_control(OperationOwner record,
                                    CompletionTarget target,
                                    int& error) noexcept {
    std::lock_guard lock(controls_mutex_);
    const auto token = prepare_operation(*record, target, error);
    if (token.value_)
      native_controls_.find(token.value_)->second.owned_.reset(record.release());
    return token;
  }

 public:
  /** @brief 构造 I/O 资源与操作的归属域。 */
  explicit IoDomain(engine_config_t config)
      : backend_(make_platform_backend(
#if defined(__linux__)
            config.requested_backend_,
#endif
            config.native_queue_entries_)),
        max_resources_(config.max_resources_),
        registry_(config.max_operations_),
        deadlines_(config.max_operations_),
        fs_(config.filesystem_service_
                ? config.filesystem_service_
                : std::make_shared<blocking::Service>(config.filesystem_threads_,
                                                      config.blocking_queue_limit_,
                                                      1,
                                                      backend_.native()
                                                          ? blocking::StartupPolicy::ON_DEMAND
                                                          : blocking::StartupPolicy::PREHEATED)),
        dns_(config.resolver_service_
                 ? config.resolver_service_
                 : std::make_shared<blocking::Service>(config.resolver_threads_,
                                                       config.blocking_queue_limit_,
                                                       1,
                                                       backend_.native()
                                                           ? blocking::StartupPolicy::ON_DEMAND
                                                           : blocking::StartupPolicy::PREHEATED)),
        cleanup_(config.cleanup_service_
                     ? config.cleanup_service_
                     : std::make_shared<blocking::Service>(
                           1,
                           config.blocking_queue_limit_,
                           1,
                           backend_.native() ? blocking::StartupPolicy::ON_DEMAND
                                             : blocking::StartupPolicy::PREHEATED)),
        own_fs_(!config.filesystem_service_),
        own_dns_(!config.resolver_service_),
        own_cleanup_(!config.cleanup_service_),
#if defined(__linux__) && (!defined(FAIO_HAS_IO_URING) || !FAIO_HAS_IO_URING)
        current_thread_submissions_(config.current_thread_submissions_),
        retained_events_(current_thread_submissions_ ? std::make_unique<RetainedEventBatch>()
                                                     : nullptr),
#endif
        placement_(std::move(config.placement_service_)) {
    if (!config.max_operations_ || !max_resources_ || config.max_operations_ >= UINT32_MAX
        || max_resources_ > SIZE_MAX - config.max_operations_)
      throw std::invalid_argument("IO 容量无效或超出稳定token范围");
    backend_.configure_operation_limit(config.max_operations_);
  }

  /** @brief 销毁 I/O 资源与操作的归属域。 */
  ~IoDomain() {
    if (own_fs_)
      fs_->close();
    if (own_dns_)
      dns_->close();
    if (own_cleanup_)
      cleanup_->close();
  }

  /** @brief 禁止复制构造 I/O 资源与操作的归属域。 */
  IoDomain(const IoDomain&) = delete;

  /** @brief 读取当前组件是否已进入停止状态。 */
  bool stopped() const noexcept { return stopped_.load(std::memory_order_acquire); }

  /** @brief 保留永久驱动故障首因；未知原生访问仍可继续排空。 */
  int failure_error() const noexcept { return fatal_error_.load(std::memory_order_acquire); }

  /** @brief 取得所属任务或服务的协作停止令牌。 */
  std::stop_token stop_token() const noexcept { return stop_.get_token(); }

  /** @brief 取得文件或通用阻塞执行服务引用，具体服务归属由上下文决定。 */
  blocking::ServiceRef blocking() const noexcept { return blocking::ServiceRef{fs_}; }

  /** @brief 取得专门执行不可丢弃关闭工作的清理服务引用。 */
  blocking::ServiceRef cleanup() const noexcept { return blocking::ServiceRef{cleanup_}; }

  /** @brief 取得隔离地址解析阻塞调用的执行服务引用。 */
  blocking::ServiceRef resolver() const noexcept { return blocking::ServiceRef{dns_}; }

  /** @brief 返回实际已初始化后端提供的能力快照。 */
  io_capabilities_t capabilities() const noexcept {
    io_capabilities_t c;
    c.backend_ = backend_.name();
    c.native_filesystem_ = backend_.native() && supports_native(OperationKind::READ)
                           && supports_native(OperationKind::WRITE)
                           && supports_native(OperationKind::OPEN)
                           && supports_native(OperationKind::FSYNC);
    c.zero_copy_ = supports_native(OperationKind::SEND_ZC);
    c.native_accept_nowait_ = supports_native(OperationKind::ACCEPT_NOWAIT);
    return c;
  }

  /** @brief 查询初始化时固定的原生能力，避免普通请求热路径重复探测平台。 */
  bool supports_native(OperationKind kind) const noexcept {
    return backend_.native() && backend_.supports(static_cast<std::uint32_t>(kind));
  }

  /** @brief 读取后端累计的提交、完成和控制事件统计。 */
  backend_statistics_t statistics() const noexcept { return backend_.statistics(); }

  /** @brief 通过独立控制通知唤醒底层等待，处理已发布的工作。 */
  void wake() const noexcept { backend_.wake(); }

  /** @brief 从运行时放置服务选择 IO 域，未配置放置服务时沿用当前域。 */
  IoContext balanced_context() noexcept {
    if (placement_)
      return IoContext{placement_->select()};
    return stopped() ? IoContext{} : IoContext{shared_from_this()};
  }

  /**
   *  @brief 只读取本域已经登记的 fd 身份；查找不会执行系统调用或借用注册。
   * @details 只在资源索引锁内提升弱引用；句柄核对和拒绝结果的租约释放均在锁外进行。
   */
  ResourcePtr find_registered_resource(NativeDescriptor fd) noexcept {
    ResourcePtr resource;
    {
      std::lock_guard lock(mutex_);
      if (const auto found = descriptors_.find(fd); found != descriptors_.end())
        resource = found->second.lock();
    }
    return resource && resource->fd() == fd ? std::move(resource) : ResourcePtr{};
  }

 private:
  /** @brief 只移除属于同一资源身份的索引，提升的强引用在控制锁外释放。 */
  void erase_resource_indexes(ResourceState& resource, NativeDescriptor descriptor) noexcept {
    ResourcePtr indexed;
    {
      std::lock_guard index_lock(mutex_);
      resources_.erase(resource.id_);
      if (const auto found = descriptors_.find(descriptor); found != descriptors_.end()) {
        indexed = found->second.lock();
        if (!indexed || indexed.get() == &resource)
          descriptors_.erase(found);
      }
    }
  }

 public:
  /**
   * @brief 直接描述符操作复用已有归属；携带 resource 的操作不调用此接口。
   * @param include_runtime 是否允许查询本运行时的其他分片；显式 context 只查询本域。
   * @details 释放资源索引锁后才读取分片弱引用表，任何时候都不会同时持有这两种控制面锁。
   */
  ResourcePtr find_raw_resource(NativeDescriptor fd, bool include_runtime) noexcept {
    if (auto resource = find_registered_resource(fd))
      return resource;
    return include_runtime && placement_ ? placement_->find_resource(fd, this) : ResourcePtr{};
  }

  /** @brief 登记控制面索引；后端和关闭预留均在索引锁外准备。 */
  ResourcePtr adopt(NativeDescriptor fd,
                    bool owns = true,
                    bool regular = false,
                    NativeHandleKind kind =
#if defined(_WIN32)
                        NativeHandleKind::WINDOWS_SOCKET
#else
                        NativeHandleKind::POSIX_DESCRIPTOR
#endif
  ) {
    if (fd < 0)
      throw std::system_error(EBADF, std::generic_category());
    ResourceBindingGuard returning{shared_from_this()};
    ResourcePtr old = find_registered_resource(fd);
    ResourcePtr superseded;
    ResourcePtr created;
    if (!old) {
      created = std::make_shared<ResourceState>(regular);
      std::unique_lock binding_lock(created->binding_mutex_);
      created->handle_.store(fd, std::memory_order_relaxed);
#if defined(_WIN32)
      created->native_kind_ = regular ? NativeHandleKind::WINDOWS_HANDLE : kind;
#else
      (void)kind;
#endif
      if (!regular)
        created->set_socket_family(platform_operations::query_socket_family(fd));
      if (owns)
        created->close_record_ = make_close_record();
      {
        std::lock_guard index_lock(mutex_);
        if (stopped())
          throw std::system_error(ECANCELED, std::generic_category());
        if (const auto found = descriptors_.find(fd); found != descriptors_.end())
          old = found->second.lock();
        if (old && old->fd() != fd)
          superseded = std::move(old);
        if (!old) {
          if (resources_.size() + pending_resources_ >= max_resources_)
            throw std::system_error(ENFILE, std::generic_category());
          if (next_resource_ == UINT64_MAX)
            throw std::overflow_error("IO resource token exhausted");
          created->id_ = ++next_resource_;
          created->indexed_descriptor_ = fd;
          descriptors_.insert_or_assign(fd, created);
          ++pending_resources_;
        }
      }
      if (!old) {
        try {
#if defined(_WIN32)
          if (const auto error =
                  backend_.register_resource(registration(fd, *created), created->id_);
              error)
            throw std::system_error(-error, std::generic_category());
          created->registered_ = true;
#endif
          {
            std::lock_guard index_lock(mutex_);
            if (stopped())
              throw std::system_error(ECANCELED, std::generic_category());
            reserve_shutdown_resource_snapshot(resources_.size() + 1);
            resources_.emplace(created->id_, created);
            created->owns_handle_ = owns;
            created->owner_ = shared_from_this();
            --pending_resources_;
          }
          return created;
        } catch (...) {
          if (created->registered_)
            backend_.unregister_resource(registration(fd, *created));
          created->registered_ = false;
          created->handle_.store(-1, std::memory_order_release);
          erase_resource_indexes(*created, fd);
          {
            std::lock_guard index_lock(mutex_);
            --pending_resources_;
          }
          created->id_ = 0;
          created->indexed_descriptor_ = -1;
          throw;
        }
      }
    }
    OperationOwner prepared_close;
    OperationOwner previous_close;
    std::unique_lock binding_lock(old->binding_mutex_);
    if (!old->owner_) {
      binding_lock.unlock();
      return adopt(fd, owns, regular, kind);
    }
    if (owns)
      prepared_close = make_close_record();
    std::lock_guard resource_lock(old->mutex_);
    if (stopped() || old->closing_ || old->fd() != fd)
      throw std::system_error(ECANCELED, std::generic_category());
    if (owns && old->owns_handle_)
      throw std::system_error(EBUSY, std::generic_category(), "fd 已有拥有者");
    if (owns) {
      previous_close = std::move(old->close_record_);
      old->close_record_ = std::move(prepared_close);
    }
    old->owns_handle_ |= owns;
    return old;
  }

  /** @brief 直接描述符操作复用已有资源身份，或登记非拥有型借用。 */
  ResourcePtr borrow(NativeDescriptor fd) {
    if (auto resource = find_registered_resource(fd))
      return resource;
    const bool regular = platform_operations::prepare_borrowed_descriptor(fd);
    return adopt(fd, false, regular);
  }

  /** @brief 首次绑定先预留索引额度，后端准备完毕后才发布归属。 */
  void bind(const ResourcePtr& resource) {
    std::optional<ResourceBindingGuard> returning;
    OperationOwner close_record;
    ResourcePtr existing;
    std::lock_guard binding_lock(resource->binding_mutex_);
    if (resource->owner_) {
      if (resource->owner_.get() != this)
        throw std::system_error(EXDEV, std::generic_category());
      return;
    }
    returning.emplace(shared_from_this());
    const auto fd = resource->fd();
    if (fd < 0 || resource->wrapper_close_requested_)
      throw std::system_error(EBADF, std::generic_category());
    if (resource->owns_handle_ && !resource->close_record_)
      close_record = make_close_record();
    const auto family = resource->regular_file_ ? 0 : platform_operations::query_socket_family(fd);
    {
      std::lock_guard index_lock(mutex_);
      if (stopped())
        throw std::system_error(ECANCELED, std::generic_category());
      if (resources_.size() + pending_resources_ >= max_resources_)
        throw std::system_error(ENFILE, std::generic_category());
      if (const auto found = descriptors_.find(fd); found != descriptors_.end())
        existing = found->second.lock();
      if (existing && existing.get() != resource.get() && existing->fd() == fd)
        throw std::system_error(EBUSY, std::generic_category());
      if (next_resource_ == UINT64_MAX)
        throw std::overflow_error("IO resource token exhausted");
      resource->id_ = ++next_resource_;
      resource->indexed_descriptor_ = fd;
      descriptors_.insert_or_assign(fd, resource);
      ++pending_resources_;
    }
    try {
#if defined(_WIN32)
      if (const auto error = backend_.register_resource(registration(fd, *resource), resource->id_);
          error)
        throw std::system_error(-error, std::generic_category());
      resource->registered_ = true;
#endif
      {
        std::lock_guard index_lock(mutex_);
        if (stopped())
          throw std::system_error(ECANCELED, std::generic_category());
        reserve_shutdown_resource_snapshot(resources_.size() + 1);
        resources_.emplace(resource->id_, resource);
        if (close_record)
          resource->close_record_ = std::move(close_record);
        resource->set_socket_family(family);
        resource->owner_ = shared_from_this();
        --pending_resources_;
      }
    } catch (...) {
      if (resource->registered_)
        backend_.unregister_resource(registration(fd, *resource));
      resource->registered_ = false;
      erase_resource_indexes(*resource, fd);
      {
        std::lock_guard index_lock(mutex_);
        --pending_resources_;
      }
      resource->id_ = 0;
      resource->indexed_descriptor_ = -1;
      throw;
    }
  }

  /** @brief 在资源状态锁内取得指定方向的组合操作预留。 */
  Expected<void> reserve(ResourceState& resource, Interest interest, void* owner) noexcept {
    std::lock_guard lock(resource.mutex_);
    const auto bits = static_cast<unsigned>(interest);
    if (!owner || !bits || bits > 3)
      return std::unexpected{make_error(EINVAL)};
    if (stopped() || resource.closing_ || resource.fd() < 0)
      return std::unexpected{make_error(EBADF)};
    if ((bits & 1 && (resource.reader() || resource.read_reservation()))
        || (bits & 2 && (resource.writer() || resource.write_reservation())))
      return std::unexpected{make_error(EBUSY)};
    if (bits & 1)
      resource.set_read_reservation(owner);
    if (bits & 2)
      resource.set_write_reservation(owner);
    return {};
  }

  /** @brief 只释放由同一稳定身份持有的方向预留，并推进等待关闭的资源。 */
  void unreserve(ResourceState& resource, Interest interest, void* owner) noexcept {
    std::lock_guard lock(resource.mutex_);
    const auto bits = static_cast<unsigned>(interest);
    if (bits & 1 && resource.read_reservation() == owner)
      resource.set_read_reservation(nullptr);
    if (bits & 2 && resource.write_reservation() == owner) {
      resource.set_write_reservation(nullptr);
      if (resource.write_shutdown() && !resource.writer() && resource.fd() >= 0)
        issue_shutdown_write(resource);
    }
  }

  /** @brief 最后一个控制块独占注销；索引锁不覆盖后端调用。 */
  void release_resource(ResourceState& resource) noexcept {
    const NativeDescriptor fd = resource.handle_.exchange(-1, std::memory_order_acq_rel);
    if (resource.registered_ && fd >= 0)
      backend_.unregister_resource(registration(fd, resource));
    resource.registered_ = false;
    erase_resource_indexes(resource, resource.indexed_descriptor_);
    if (!resource.owns_handle_ || fd < 0)
      return;
    auto record = std::move(resource.close_record_);
    if (!record)
      std::terminate();
    record->request_.fd_ = fd;
#if defined(_WIN32)
    record->request_.native_kind_ = resource.native_kind_;
#endif
    int error{};
    const auto token = prepare_control(std::move(record), {}, error);
    if (!token.value_)
      std::terminate();
    submit(token);
  }

  /** @brief 导出在资源锁内封闭访问，在锁外移除控制面索引。 */
  Expected<NativeDescriptor> detach(ResourceState& resource,
                                    [[maybe_unused]] bool preserve_association = false) noexcept {
    NativeDescriptor fd;
    OperationOwner released_close;
    {
      std::lock_guard resource_lock(resource.mutex_);
      if (resource.active_ || resource.close_waiter_ || resource.read_reservation()
          || resource.write_reservation())
        return std::unexpected{make_error(EBUSY)};
      fd = resource.handle_.exchange(-1, std::memory_order_acq_rel);
      if (fd < 0)
        return std::unexpected{make_error(EBADF)};
      if (resource.registered_ && !preserve_association)
        backend_.unregister_resource(registration(fd, resource));
      resource.registered_ = false;
      resource.closing_ = true;
      resource.owns_handle_ = false;
      released_close = std::move(resource.close_record_);
    }
    erase_resource_indexes(resource, fd);
    return fd;
  }

  /**
   * @brief 在短锁内尝试非阻塞 I/O；完成后不留下内核、队列或消费者引用。
   * @details 仅用于单缓冲区的流或数据报 I/O；资源租约与方向门闩校验和正常 submit 相同。
   * EAGAIN 时回退到稳定的 prepare/submit；已注册且无新事件时，复用本次 EAGAIN。
   * 新注册或新的就绪代际仍须实际尝试系统调用，保证 ET 事件不丢失。
   * 普通文件不进入此路径；取消、close 与系统调用在同一锁内完成线性化。
   */
  template <class Request>
  std::optional<immediate_result_t> try_immediate(Request& request,
                                                  OperationState& operation,
                                                  bool already_stopped = false) noexcept {
    if constexpr (Request::kind != OperationKind::RECV && Request::kind != OperationKind::SEND
                  && Request::kind != OperationKind::READ && Request::kind != OperationKind::WRITE)
      return {};
    else {
      if (backend_.native())
        return {};
      const auto& resource = operation.resource_;
      if (!resource || resource->regular_file_)
        return {};
      std::lock_guard lock(resource->mutex_);
      if (already_stopped || stopped())
        return immediate_result_t{-ECANCELED, StartDisposition::REJECTED};
      if (resource->owner_.get() != this)
        return immediate_result_t{-EXDEV, StartDisposition::REJECTED};
      if (resource->closing_ || resource->fd() < 0)
        return immediate_result_t{-EBADF, StartDisposition::REJECTED};
      if (operation.deadline() && *operation.deadline() <= std::chrono::steady_clock::now())
        return immediate_result_t{-ETIMEDOUT, StartDisposition::REJECTED};
      const auto direction = direction_of(request.kind);
      if (operation.establishes_reservation()
          && (!operation.reservation() || (direction != 1 && direction != 2)))
        return immediate_result_t{-EINVAL, StartDisposition::REJECTED};
      if ((direction & 1
           && (resource->reader()
               || (resource->read_reservation()
                   && resource->read_reservation() != operation.reservation())))
          || (direction & 2
              && (resource->writer()
                  || (resource->write_reservation()
                      && resource->write_reservation() != operation.reservation()))))
        return immediate_result_t{-EBUSY, StartDisposition::REJECTED};
      if (operation.establishes_reservation()) {
        if (direction == 1)
          resource->set_read_reservation(operation.reservation());
        else
          resource->set_write_reservation(operation.reservation());
        operation.consume_reservation();
      }
      request.fd_ = resource->fd();
      bool connecting = false;
      const auto result = empty_stream_request(request, operation.empty_success())
                              ? std::int64_t{0}
                              : platform_operations::perform(request, connecting, resource.get());
      if (result == -EAGAIN || result == -EWOULDBLOCK) {
        resource->clear_readiness(direction);
        if (!dispatch_for<Request>().may_wait_(request))
          return immediate_result_t{result};
        operation.record_would_block(resource->readiness_generation());
        return {};
      }
      return immediate_result_t{result};
    }
  }

 public:
  /**
   * @brief 接受槽位并尝试一次非阻塞操作，最终状态由统一完成链交付。
   * @param token prepare 返回的 token；旧代际和重复提交均无副作用。
   * @details 在同一短锁内取得所有资源门闩；文件请求交给隔离执行器。
   * 同步完成也通过发布协议交付，协程桥根据门闩状态决定不挂起。
   */
  void submit(operation_token_t token) noexcept {
    auto held = pin(token);
    if (!held)
      return;
    auto& operation = *held.get();
    bool wake_needed = false, native_completion_opportunity = false;
    {
      std::lock_guard lock(operation_mutex(operation));
      submit_locked(operation, wake_needed, native_completion_opportunity);
    }
    if (native_completion_opportunity)
      try_complete_local_native();
    if (wake_needed)
      wake();
  }

  /**
   * @brief 协程桥先登记具体节点，再在资源同步范围内接受请求。
   * @param stop 仅在本次调用中观察停止状态，不保存借用的 token 地址，也不注册回调。
   * @param cancellable false 表示不订阅任务停止；已接管的 CLOSE 仍由 uncancellable 决定。
   * @details 身份登记、方向接纳和后端提交各自使用明确的短临界区。
   * 接纳前再次检查已经记录的取消；发布和唤醒在资源锁外进行。
   * target 可能在本函数返回前完成，调用方须预先建立 arming 门闩并持有租约。
   * 当前线程 epoll 的同域挂起读写交由后续驱动交付，外部取消会唤醒驱动。
   */
  template <class Request>
  operation_token_t prepare_submit(Request& request,
                                   OperationState& operation,
                                   CompletionTarget target,
                                   int& error,
                                   const std::stop_token& stop = {},
                                   bool cancellable = true) noexcept {
    operation.dispatch_ = &dispatch_for<Request>();
    const auto reject = [&](int failure) noexcept -> operation_token_t {
      error = failure;
      if (auto* cleanup = operation.dispatch_->cleanup_slot_(operation))
        cleanup->reset();
      return {};
    };
    if (!operation.uncancellable() && (stopped() || (cancellable && stop.stop_requested()))) {
      return reject(ECANCELED);
    }
    if (const auto validation = operation.dispatch_->validate_(request); validation)
      return reject(validation);
    if (!operation.dispatch_->close_ && operation.deadline()
        && *operation.deadline() <= std::chrono::steady_clock::now()) {
      return reject(ETIMEDOUT);
    }
    try {
      resolve_resource(operation);
      reserve_result_cleanup(operation);
    } catch (const std::system_error& failure) {
      return reject(failure.code().value());
    } catch (...) {
      return reject(ENOMEM);
    }
    const bool timed = operation.deadline().has_value() && !operation.dispatch_->close_;
    if (timed && !deadlines_.reserve()) {
      return reject(EAGAIN);
    }
    const auto token = prepare_operation(operation, target, error);
    if (!token.value_) {
      if (timed)
        deadlines_.release_reservation();
      return reject(error);
    }
    if (timed)
      deadlines_.activate(token, *operation.deadline());
    if (cancellable && stop.stop_requested() && !operation.uncancellable())
      request_cancel(token);
    submit(token);
    return token;
  }

  /** @brief 启动者退出后才允许节点进入交付阶段。 */
  void release_initiating(OperationState& operation) noexcept {
    claimed_completion_t delivery;
    {
      std::lock_guard lock(completed_mutex_);
      operation.lifetime_.initiating_.store(false, std::memory_order_release);
      delivery = claim_completed_locked(operation);
    }
    if (delivery.operation_)
      publish_claimed(std::move(delivery));
  }

  /**  @brief 仅按代际 token 查找取消目标；Prepared 阶段收到的取消也会持续保留。 */
  void request_cancel(operation_token_t token, CancelReason reason = CancelReason::USER) noexcept {
    auto held = pin(token);
    if (!held)
      return;
    {
      auto& operation = *held.get();
      std::lock_guard lock(operation_mutex(operation));
      if (!operation.terminal() && !operation.uncancellable()) {
        operation.record_cancellation(reason == CancelReason::DEADLINE ? ETIMEDOUT : ECANCELED);
        if (operation.accepted())
          cancel_operation(operation);
      }
    }
    wake();
  }

  /**  @brief 最后一个包装对象析构时请求 close，不等待完成，也不依赖当前线程 TLS。 */
  void request_close(const ResourcePtr& resource) noexcept {
    {
      std::lock_guard lock(resource->mutex_);
      begin_close(*resource, nullptr);
    }
    wake();
  }

  /**  @brief 请求写半关闭；单次写和组合写方向租约全部排空后才发 SHUT_WR。 */
  void request_shutdown_write(ResourceState& resource) noexcept {
    std::lock_guard lock(resource.mutex_);
    resource.request_write_shutdown();
    if (!resource.writer() && !resource.write_reservation() && resource.fd() >= 0)
      issue_shutdown_write(resource);
  }

#if defined(_WIN32)
  ResourcePtr adopt_pipe(NativeDescriptor descriptor) {
    return adopt(descriptor, true, false, NativeHandleKind::WINDOWS_PIPE);
  }

  void forget_native_handle(NativeDescriptor descriptor, NativeHandleKind kind) noexcept {
    backend_.unregister_resource({static_cast<std::uintptr_t>(descriptor), kind});
  }
#endif

  /** @brief 文件建立前预留唯一关闭执行节点。 */
  OperationOwner reserve_file_close(NativeHandleKind kind) {
    auto record = make_close_record();
#if defined(_WIN32)
    record->request_.native_kind_ = kind;
#else
    (void)kind;
#endif
    return record;
  }

  /** @brief 在目录或其他资源产生前保留清理工作节点。 */
  OperationOwner reserve_cleanup_work() {
    auto record = make_close_record();
    record->prepare_cleanup(cleanup_);
    return record;
  }

  /** @brief 把已预留节点与实际清理动作一次交给服务。 */
  void submit_reserved_cleanup(OperationOwner record,
                               ::faio::MoveOnlyFunction<void()> action) noexcept {
    if (!record)
      std::terminate();
    record->set_cleanup_action(std::move(action));
    int error{};
    const auto token = prepare_control(std::move(record), {}, error);
    if (!token.value_)
      std::terminate();
    submit(token);
  }

  /** @brief 接管预留记录和原生句柄，完成后调用独立回调。 */
  void submit_reserved_file_close(OperationOwner record,
                                  NativeDescriptor descriptor,
                                  ::faio::MoveOnlyFunction<void(int)> completion = {}) noexcept {
    if (!record)
      std::terminate();
    record->request_.fd_ = descriptor;
#if defined(_WIN32)
    forget_native_handle(descriptor, record->request_.native_kind_);
#endif
    if (completion)
      record->set_control_completion(std::move(completion));
    int error{};
    const auto token = prepare_control(std::move(record), {}, error);
    if (!token.value_)
      std::terminate();
    submit(token);
  }

  /**
   * @brief 按预算公平推进驱动；批量内核事件、取消、截止时间和完成共用状态协议。
   * @details 当前线程 epoll 每次处理一片已收取事件。驱动交接或停机时仍先消费余量。
   */
  drive_result_t drive(drive_budget_t budget = {}, std::optional<int> wait = 0) noexcept {
    ::faio::detail::ScopedThreadContext cleanup_context;
    if (::faio::detail::current_thread_context().io_.driver_domain_)
      return {0, false, false, EBUSY};
    std::unique_lock driver_lock(driver_mutex_, std::try_to_lock);
    if (!driver_lock.owns_lock())
      return {0, false, false, EBUSY};
    DriverSessionGuard session{this};
#if defined(__linux__) && (!defined(FAIO_HAS_IO_URING) || !FAIO_HAS_IO_URING)
    if (auto* retained = retained_events_.get();
        retained
        && (retained->has_pending()
            || ::faio::detail::current_thread_context().io_.domain_ == this))
      return drive_batch<true>(budget, wait, retained->events_, retained);
#endif
    EventBuffer events;
    return drive_batch<false>(budget, wait, events);
  }

 private:
  /** @brief 执行后端轮询，统一处理需要显式冲刷的后端及永久错误。 */
  int poll_events(std::span<backend_event_t> events, std::optional<int> wait) noexcept {
    int flush_error{};
    if (!backend_.poll_flushes_submissions()) {
      if (!fatal_error_)
        flush_error = backend_.flush().error_;
    }
    if (flush_error)
      enter_failure(flush_error);
    const int count = backend_.poll(events, wait);
    if (const auto failure = backend_.failure_error())
      enter_failure(failure);
    return count;
  }

  /** @brief 在同一驱动会话内推进一批事件，再按原有预算发布完成。 */
  template <bool SliceEvents>
  drive_result_t drive_batch(drive_budget_t budget,
                             std::optional<int> wait,
                             std::span<backend_event_t> events,
                             RetainedEventBatch* retained = nullptr) noexcept {
    pump_native_pending();
    expire_deadlines();
    {
      std::lock_guard lock(completed_mutex_);
      if (completed_head_)
        wait = 0;
    }
    if (const auto deadline = next_deadline(); deadline && (!wait || *deadline < *wait))
      wait = deadline;
    const auto limit = std::clamp<std::size_t>(budget.max_events_, 1, events.size());
    std::span<const backend_event_t> ready;
    int count{};
    if constexpr (SliceEvents) {
      if (!retained->has_pending()) {
        count = poll_events(events.first(limit), wait);
        if (count >= 0) {
          retained->next_ = 0;
          retained->end_ = static_cast<std::size_t>(count);
        }
      }
      if (count >= 0)
        ready = retained->take(limit);
    } else {
      count = poll_events(events.first(limit), wait);
      if (count >= 0)
        ready = events.first(static_cast<std::size_t>(count));
    }
    if (count < 0)
      enter_failure(-count);
    else
      for (const auto event : ready) {
        if (!event.key_)
          continue;
        if (event.kind_ != BackendEventKind::READINESS) {
          complete_native(event);
          continue;
        }
        ResourcePtr resource;
        {
          std::lock_guard lock(mutex_);
          if (const auto found = resources_.find(event.key_); found != resources_.end())
            resource = found->second.lock();
        }
        if (!resource)
          continue;
        std::lock_guard lock(resource->mutex_);
        if (resource->closing_)
          continue;
        resource->advance_readiness_generation();
        resource->add_readiness(event.flags_);
        if (resource->reader() && event.flags_ & (READABLE_BIT | ERROR_BIT))
          attempt(*resource->reader());
        if (resource->writer() && event.flags_ & (WRITABLE_BIT | ERROR_BIT))
          attempt(*resource->writer());
        auto* observer = resource->observers();
        while (observer) {
          auto* next = observer->observer_next();
          attempt(*observer);
          observer = next;
        }
      }
    expire_deadlines();
    pump_native_pending();
    const auto published = publish_completed(std::max<std::size_t>(budget.max_completions_, 1));
    bool more = false;
    if constexpr (SliceEvents)
      more = retained->has_pending();
    {
      std::lock_guard lock(completed_mutex_);
      more = more || completed_head_;
    }
    {
      std::lock_guard lock(pending_mutex_);
      more = more || native_pending_head_ != nullptr;
    }
    {
      std::lock_guard lock(cleanup_mutex_);
      more = more || !deferred_cleanup_.empty();
    }
    if (quiescent())
      quiescent_cv_.notify_all();
    return {published,
            published != 0 || !ready.empty(),
            more,
            fatal_error_.load(std::memory_order_acquire)};
  }

 public:
  /** @brief 计算到最近截止时间的非负毫秒数，作为底层等待上限。 */
  std::optional<int> next_deadline() noexcept {
    const auto next = deadlines_.next();
    if (!next)
      return {};
    const auto duration =
        std::chrono::ceil<std::chrono::milliseconds>(*next - std::chrono::steady_clock::now())
            .count();
    return static_cast<int>(std::clamp<std::int64_t>(duration, 0, INT_MAX));
  }

  /** @brief 检查执行、内核引用和完成责任是否均已归还。 */
  bool quiescent() const noexcept {
    for (;;) {
      if (!registry_.empty() || controls_active_.load(std::memory_order_acquire) != 0
          || publishers_.load(std::memory_order_acquire) != 0
          || bindings_active_.load(std::memory_order_acquire) != 0 || !backend_.quiescent())
        return false;
      if (returns_->pending_.load(std::memory_order_acquire) == 0)
        return true;
      std::lock_guard return_lock(returns_->mutex_);
      if (returns_->pending_.load(std::memory_order_acquire) != 0)
        return false;
    }
  }

  /**  @brief 控制线程等待驱动器排空，避免 CPU 忙轮询，也不争用轮询会话。 */
  void wait_quiescent() noexcept {
    auto returns = returns_;
    while (!quiescent()) {
      std::unique_lock lock(returns->mutex_);
      returns->changed_.wait_for(lock, std::chrono::milliseconds(10));
    }
  }

  /**  @brief 停机先拒绝提交，随后取消、关闭、排空；清理通道保持可用。 */
  void begin_shutdown(ShutdownPolicy policy = ShutdownPolicy::CANCEL_ALL) noexcept {
    if (stopped_.exchange(true, std::memory_order_acq_rel))
      return;
    draining_.store(policy == ShutdownPolicy::DRAIN, std::memory_order_release);
    if (policy == ShutdownPolicy::CANCEL_ALL)
      stop_.request_stop();
    backend_.begin_shutdown();
    std::unordered_map<std::uint64_t, ::faio::MoveOnlyFunction<void()>> cleanups;
    {
      std::lock_guard lock(mutex_);
      for (auto& [identity, scanned] : owned_cleanup_tickets_) {
        scanned = true;
        retain_cleanup_wait();
      }
      cleanups.swap(shutdown_cleanups_);
      for (const auto& [identity, weak] : resources_)
        if (auto resource = weak.lock())
          shutdown_resources_.push_back(std::move(resource));
    }
    if (policy == ShutdownPolicy::CANCEL_ALL) {
      std::array<operation_token_t, 256> tokens;
      for (std::size_t begin = 0; begin < registry_.capacity(); begin += tokens.size()) {
        const auto count = registry_.snapshot(begin, tokens);
        for (std::size_t index = 0; index < count; ++index)
          request_cancel(tokens[index], CancelReason::SHUTDOWN);
      }
    }
    for (const auto& resource : shutdown_resources_) {
      std::lock_guard lock(resource->mutex_);
      if (policy == ShutdownPolicy::CANCEL_ALL || !resource->active_)
        begin_close(*resource, nullptr);
    }
    for (auto& [identity, cleanup] : cleanups) {
      try {
        cleanup();
      } catch (...) {
        std::terminate();
      }
    }
    shutdown_resources_.clear();
    wake();
  }

  /**
   * @brief 控制线程同步停止并排空，再关闭本域拥有的执行服务。
   * @details 完成发布和执行服务回调只能请求 begin_shutdown，不能同步等待自身退出。
   */
  void shutdown() noexcept {
    ::faio::detail::ScopedThreadContext cleanup_context;
    begin_shutdown();
    while (!quiescent())
      (void)drive({}, 10);
    if (own_fs_)
      fs_->close();
    if (own_dns_)
      dns_->close();
    if (own_cleanup_)
      cleanup_->close();
  }

  /** @brief 登记持有自身状态的停机清理回调，使服务关闭时仍能归还长期资源。 */
  std::uint64_t register_shutdown_cleanup(::faio::MoveOnlyFunction<void()> callback) {
    decltype(shutdown_cleanups_) staged;
    staged.emplace(0, std::move(callback));
    auto node = staged.extract(0);
    std::uint64_t token{};
    {
      std::lock_guard lock(mutex_);
      if (!stopped()) {
        if (next_cleanup_ == UINT64_MAX)
          throw std::overflow_error("shutdown cleanup token exhausted");
        token = ++next_cleanup_;
        node.key() = token;
        shutdown_cleanups_.insert(std::move(node));
      }
    }
    if (!token)
      node.mapped()();
    return token;
  }

  /** @brief 发布需由资源关闭方确认移交的停机回调及其身份。 */
  void register_owned_shutdown_cleanup(std::uint64_t& registration,
                                       ::faio::MoveOnlyFunction<void()> callback) {
    decltype(shutdown_cleanups_) staged;
    staged.emplace(0, std::move(callback));
    auto node = staged.extract(0);
    registration = 0;
    {
      std::lock_guard lock(mutex_);
      if (!stopped()) {
        if (next_cleanup_ == UINT64_MAX)
          throw std::overflow_error("shutdown cleanup token exhausted");
        const auto token = ++next_cleanup_;
        owned_cleanup_tickets_.emplace(token, false);
        try {
          node.key() = token;
          shutdown_cleanups_.insert(std::move(node));
        } catch (...) {
          owned_cleanup_tickets_.erase(token);
          throw;
        }
        registration = token;
        return;
      }
    }
    node.mapped()();
  }

  /** @brief 撤销回调，确认关闭方已经持有独立的排空责任。 */
  void unregister_shutdown_cleanup(std::uint64_t token) noexcept {
    bool release = false;
    ::faio::MoveOnlyFunction<void()> removed;
    {
      std::lock_guard lock(mutex_);
      if (const auto found = shutdown_cleanups_.find(token); found != shutdown_cleanups_.end()) {
        removed = std::move(found->second);
        shutdown_cleanups_.erase(found);
      }
      if (const auto found = owned_cleanup_tickets_.find(token);
          found != owned_cleanup_tickets_.end()) {
        release = found->second;
        owned_cleanup_tickets_.erase(found);
      }
    }
    if (release)
      release_cleanup_wait();
  }

  /** @brief 在停机准入栅栏内为尚未产生资源的任务保留清理责任。 */
  bool try_retain_cleanup_wait() noexcept {
    std::lock_guard lock(mutex_);
    if (stopped())
      return false;
    retain_cleanup_wait();
    return true;
  }

  /** @brief 停止发布与工作接纳共用索引栅栏，排空包含共享服务中的本域工作。 */
  BlockingJobLease try_acquire_blocking_job() noexcept {
    std::lock_guard lock(mutex_);
    if (stopped())
      return {};
    if (returns_->pending_.fetch_add(1, std::memory_order_release) == SIZE_MAX)
      std::terminate();
    return {shared_from_this(), returns_};
  }

  /** @brief 已取得关闭责任的任务增加一份排空票据。 */
  void retain_cleanup_wait() noexcept {
    if (publishers_.fetch_add(1, std::memory_order_acq_rel) == SIZE_MAX)
      std::terminate();
  }

  /** @brief 归还配对的清理等待责任，并在最后责任解除时通知排空方。 */
  void release_cleanup_wait() noexcept {
    const auto previous = publishers_.fetch_sub(1, std::memory_order_acq_rel);
    if (!previous)
      std::terminate();
    if (previous == 1)
      quiescent_cv_.notify_all();
    wake();
  }

  /**  @brief 清理任务交由专属通道执行；通道满载时保存在清理链中，不阻塞 worker。 */
  auto cleanup_job(const std::shared_ptr<::faio::MoveOnlyFunction<void()>>& job) {
    auto returns = returns_;
    return [self = shared_from_this(), job = job, returns]() mutable {
      (*job)();
      self->publishers_.fetch_sub(1, std::memory_order_acq_rel);
      self->quiescent_cv_.notify_all();
      self->wake();
      job.reset();
      self.reset();
      finish_callback_return(*returns);
    };
  }

  void defer_cleanup(::faio::MoveOnlyFunction<void()> function) noexcept {
    try {
      auto job = std::make_shared<::faio::MoveOnlyFunction<void()>>(std::move(function));
      publishers_.fetch_add(1, std::memory_order_release);
      returns_->pending_.fetch_add(1, std::memory_order_relaxed);
      if (auto result = cleanup_->try_submit(cleanup_job(job)); !result) {
        returns_->pending_.fetch_sub(1, std::memory_order_acq_rel);
        std::lock_guard lock(cleanup_mutex_);
        deferred_cleanup_.push_back(std::move(job));
        wake();
      }
    } catch (...) {
      std::terminate();
    }
  }

  /** @brief 读取资源就绪位与观察代际，供就绪守卫安全消费提示。 */
  std::pair<Readiness, std::uint64_t> snapshot_readiness(
      const ResourceState& resource) const noexcept {
    std::lock_guard lock(resource.mutex_);
    return {Readiness{resource.readiness(), resource.readiness_generation()},
            resource.readiness_generation()};
  }

  /** @brief 仅清除当前观察代际的指定就绪方向，不能抹掉后来收到的新事件。 */
  void clear_readiness(ResourceState& resource,
                       Interest interest,
                       std::uint64_t generation) noexcept {
    std::lock_guard lock(resource.mutex_);
    if (resource.readiness_generation() == generation)
      resource.clear_readiness(static_cast<std::uint32_t>(interest));
  }

  /** @brief 读取资源就绪位与观察代际，供就绪守卫安全消费提示。 */
  std::pair<Readiness, std::uint64_t> snapshot_readiness(
      const ResourcePtr& resource) const noexcept {
    if (!resource)
      return {};
    std::lock_guard lock(resource->mutex_);
    return {Readiness{resource ? resource->readiness() : 0,
                      resource ? resource->readiness_generation() : 0},
            resource ? resource->readiness_generation() : 0};
  }

  /**  @brief 只清除同一代际的观察结果，保留 guard 之后到达的新事件。 */
  void clear_readiness(const ResourcePtr& resource,
                       Interest interest,
                       std::uint64_t generation) noexcept {
    if (!resource)
      return;
    std::lock_guard lock(resource->mutex_);
    if (resource && resource->readiness_generation() == generation)
      resource->clear_readiness(static_cast<std::uint32_t>(interest));
  }

  /**  @brief try_* 与异步方向执行权共用同一 gate，EAGAIN 清除相应缓存。 */
  template <class F>
  auto with_resource(const ResourcePtr& resource,
                     Interest interest,
                     F&& function,
                     void* reservation = nullptr) -> std::invoke_result_t<F> {
    using ResultType = std::invoke_result_t<F>;
    std::lock_guard lock(resource->mutex_);
    const auto bits = static_cast<std::uint32_t>(interest);
    if (bits > 3)
      return ResultType{std::unexpected{make_error(EINVAL)}};
    if (stopped() || resource->closing_ || resource->fd() < 0)
      return ResultType{std::unexpected{make_error(EBADF)}};
    if ((bits & 1
         && (resource->reader()
             || (resource->read_reservation() && resource->read_reservation() != reservation)))
        || (bits & 2
            && (resource->writer()
                || (resource->write_reservation()
                    && resource->write_reservation() != reservation))))
      return ResultType{std::unexpected{make_error(EBUSY)}};
    auto result = std::invoke(std::forward<F>(function));
    if (!result && (result.error().value() == EAGAIN || result.error().value() == EWOULDBLOCK))
      resource->clear_readiness(bits);
    return result;
  }

 private:
  /**
   *  @brief 从完成链中独占领取的当前 token 结果快照；回调返回前，稳定槽仍保持已分配状态。
   * @details 只复制独立通知入口、控制错误和服务 token；具体结果已经写入 ticket，
   * 通知返回前不允许下一代复用槽位。
   */
  struct claimed_completion_t {
   public:
    OperationState* operation_{}; /**< 空指针表示尚未领取。 */
    operation_token_t token_{};
    std::unique_ptr<OperationState> owned_;
    ::faio::MoveOnlyFunction<void(int)> control_;
    CompletionTarget target_{}; /**< 在回调前复制；发布后不再访问消费者地址。 */
    int error_{};               /**< 拥有型控制通知在节点回收前复制的结果。 */
  };

  /** @brief 初始化帧内节点，在身份分片的准入栅栏内发布稳定身份。 */
  operation_token_t prepare_operation(OperationState& operation,
                                      CompletionTarget target,
                                      int& error) noexcept {
    operation.owner_ = this;
    operation.target_ = target;
    operation.admission_ = AdmissionPhase::PREPARED;
    operation.execution_ = ExecutionPhase::IDLE;
    operation.completed_previous_ = nullptr;
    operation.reset_cancellation();
    operation.next_ = nullptr;
    operation.reset_observer();
    if (operation.slot_ == UINT32_MAX && operation.token_.value_) {
      const auto found = native_controls_.find(operation.token_.value_);
      if (found == native_controls_.end() || found->second.operation_)
        std::terminate();
      operation.lifetime_.borrowers_.store(1, std::memory_order_relaxed);
      operation.lifetime_.retired_.store(false, std::memory_order_relaxed);
      found->second.operation_ = &operation;
      controls_active_.fetch_add(1, std::memory_order_release);
      return operation.token_;
    }
    const auto token = registry_.insert(operation, stopped_, operation.uncancellable(), error);
    if (!token.value_)
      operation.admission_ = AdmissionPhase::IDLE;
    return token;
  }

  /**
   * @brief 在资源锁或独立操作 gate 内接受请求。
   * @return false 表示旧代际或已接受的 token；true 表示本次接管了请求完成责任。
   * @details 参数错误、截止时间、关闭、方向预留、原生提交和背压均由此入口处理。
   */
  bool submit_locked(OperationState& operation,
                     bool& wake_needed,
                     bool& native_completion_opportunity) noexcept {
    auto* op = &operation;
    if (op->accepted())
      return false;
    op->admission_ = AdmissionPhase::ACTIVE;
    if (stopped() && !op->dispatch_->close_ && !op->uncancellable())
      finish(*op, -ECANCELED);
    else if (op->cancellation_reason())
      finish(*op, -op->cancellation_reason());
    else if (const auto validation = op->dispatch_->validate_(op->request_); validation)
      finish(*op, -validation);
    else {
      try {
        auto& req = op->request_;
        const auto& r = op->resource_;
        if (r && r->owner_.get() != this)
          finish(*op, -EXDEV);
        else if (r && !op->dispatch_->close_ && (r->fd() < 0 || r->closing_))
          finish(*op, -EBADF);
        else if (op->establishes_reservation() && !r)
          finish(*op, -EBADF);
        else {
          if (r) {
            req.fd_ = r->fd();
#if defined(_WIN32)
            req.native_kind_ = r->native_kind_;
#endif
          }
          if (op->deadline() && *op->deadline() <= std::chrono::steady_clock::now())
            finish(*op, -ETIMEDOUT);
          else if (DescriptorService service{*this}; !op->dispatch_->start_(*op, service)) {
            if (r) {
              const auto direction = op->dispatch_->direction_;
              if (op->establishes_reservation()
                  && (!op->reservation() || (direction != 1 && direction != 2)))
                finish(*op, -EINVAL);
              else if ((direction & 1
                        && (r->reader()
                            || (r->read_reservation()
                                && r->read_reservation() != op->reservation())))
                       || (direction & 2
                           && (r->writer()
                               || (r->write_reservation()
                                   && r->write_reservation() != op->reservation()))))
                finish(*op, -EBUSY);
              else {
                if (op->establishes_reservation()) {
                  if (direction == 1)
                    r->set_read_reservation(op->reservation());
                  else
                    r->set_write_reservation(op->reservation());
                  op->consume_reservation();
                }
                if (direction & 1) {
                  r->set_reader(op);
                }
                if (direction & 2) {
                  r->set_writer(op);
                }
                ++r->active_;
                op->resource_previous_ = nullptr;
                op->resource_next_ = r->active_head_;
                if (r->active_head_)
                  r->active_head_->resource_previous_ = op;
                r->active_head_ = op;
                op->dispatch_->attach_resource_(*op, *r);
              }
            }
            if (!op->terminal()) {
              if (can_native_request(*op))
                submit_native(*op);
              else if (op->dispatch_->file_request_(*op))
                submit_file(*op);
              else if (!op->dispatch_->reuse_would_block_(*op))
                attempt(*op);
            }
          }
        }
      } catch (const std::system_error& e) {
        finish(*op, -e.code().value());
      } catch (const std::bad_alloc&) {
        finish(*op, -ENOMEM);
      } catch (...) {
        finish(*op, -EIO);
      }
    }
    const auto* thread = ::faio::detail::try_current_thread_context();
    wake_needed = !thread || thread->io_.domain_ != this;
    native_completion_opportunity = thread && thread->io_.domain_ == this && op->in_native()
                                    && op->slot_ != UINT32_MAX && static_cast<bool>(op->target_);
    return true;
  }

  /** @brief 写方向排空后执行非阻塞半关闭，不申请操作或控制存储。 */
  void issue_shutdown_write(ResourceState& resource) noexcept {
    if (!resource.descriptor_state() || resource.write_shutdown_issued() || resource.closing_
        || resource.fd() < 0)
      return;
    resource.mark_write_shutdown_issued();
    platform_operations::shutdown_write(resource.fd());
  }

  bool can_native_request(const OperationState& op) const noexcept {
    const auto& request = op.request_;
    return supports_native(op.dispatch_->native_opcode_(request))
           && op.dispatch_->native_allowed_(op);
  }

  /** @brief 同域低负载提交在驱动锁内尝试一次非等待的原生收割。 */
  void try_complete_local_native() noexcept {
    const auto* thread = ::faio::detail::try_current_thread_context();
    if (!thread || thread->io_.domain_ != this || thread->io_.driver_domain_ || !backend_.native())
      return;
    std::unique_lock driver_lock(driver_mutex_, std::try_to_lock);
    if (!driver_lock.owns_lock())
      return;
    DriverSessionGuard session{this};
    if (registry_.active() > 8 || controls_active_.load(std::memory_order_acquire) || fatal_error_
        || stopped())
      return;
    {
      std::lock_guard lock(pending_mutex_);
      if (native_pending_head_)
        return;
    }
    {
      std::lock_guard lock(completed_mutex_);
      if (completed_head_)
        return;
    }
    std::array<backend_event_t, 8> events;
    const int count = poll_events(events, 0);
    if (count < 0) {
      enter_failure(-count);
      return;
    }
    for (int index = 0; index < count; ++index)
      complete_native(events[static_cast<std::size_t>(index)]);
  }

  /** @brief 记录永久故障并停止接纳；既有原生借用仍由真实完成事件归还。 */
  void enter_failure(int error) noexcept {
    int empty = 0;
    if (!fatal_error_.compare_exchange_strong(empty, error, std::memory_order_acq_rel))
      return;
    (void)backend_.begin_failure(error);
    begin_shutdown();
  }

  /**
   *  @brief native accepted 与内核引用分离；SQ 满不会丢请求，也不在 worker
   * 阻塞。
   * @details pending 链受接纳容量约束；具体参数由帧内节点或拥有型控制节点保存，
   * 路径与 iovec 描述符在原生借用期间保持稳定。
   */
  void submit_native(OperationState& op) noexcept {
    if (op.dispatch_->empty_(op)) {
      finish(op, 0);
      return;
    }
    const auto result =
        fatal_error_ && !op.dispatch_->close_
            ? backend_submit_result_t{BackendSubmitStatus::REJECTED, fatal_error_}
            : backend_.try_submit(
                  {op.token_.value_, &op.request_, op.native_key_address(), op.resource_.get()});
    if (result.status_ == BackendSubmitStatus::ACCEPTED) {
      op.mark_native(true);
      op.mark_execution(ExecutionPhase::NATIVE_PENDING, false);
    } else if (result.status_ == BackendSubmitStatus::WOULD_QUEUE
               || (op.dispatch_->close_ && result.error_ == ENOMEM)) {
      if (op.execution_ != ExecutionPhase::NATIVE_PENDING) {
        op.mark_execution(ExecutionPhase::NATIVE_PENDING, true);
        std::lock_guard pending_lock(pending_mutex_);
        op.set_native_pending_previous(native_pending_tail_);
        op.set_native_pending_next(nullptr);
        if (native_pending_tail_)
          native_pending_tail_->set_native_pending_next(&op);
        else
          native_pending_head_ = &op;
        native_pending_tail_ = &op;
      }
    } else {
      op.mark_execution(ExecutionPhase::NATIVE_PENDING, false);
      if (op.dispatch_->close_) {
        std::terminate();
      } else
        finish(op, -result.error_);
    }
  }

  /**  @brief 按预算重试一批请求；CQ 消费后释放 SQ 容量，再把排队请求交给后端。 */
  void remove_native_pending_locked(OperationState& operation) noexcept {
    auto* previous = operation.native_pending_previous();
    auto* next = operation.native_pending_next();
    if (!previous && !next && native_pending_head_ != &operation)
      return;
    if (previous)
      previous->set_native_pending_next(next);
    else
      native_pending_head_ = next;
    if (next)
      next->set_native_pending_previous(previous);
    else
      native_pending_tail_ = previous;
    operation.set_native_pending_next(nullptr);
    operation.set_native_pending_previous(nullptr);
  }

  void remove_native_pending(OperationState& operation) noexcept {
    std::lock_guard lock(pending_mutex_);
    remove_native_pending_locked(operation);
  }

  void pump_native_pending() noexcept {
    std::array<operation_token_t, 256> batch;
    std::size_t count = 0;
    {
      std::lock_guard lock(pending_mutex_);
      while (count < batch.size() && native_pending_head_) {
        auto* operation = native_pending_head_;
        batch[count++] = operation->token_;
        remove_native_pending_locked(*operation);
      }
    }
    for (std::size_t index = 0; index < count; ++index) {
      auto held = pin(batch[index]);
      if (!held)
        continue;
      auto& operation = *held.get();
      std::lock_guard lock(operation_mutex(operation));
      if (operation.terminal() || operation.execution_ != ExecutionPhase::NATIVE_PENDING)
        continue;
      operation.mark_execution(ExecutionPhase::NATIVE_PENDING, false);
      if (operation.cancellation_reason() && !operation.dispatch_->close_
          && !operation.uncancellable())
        finish(operation, -operation.cancellation_reason());
      else
        submit_native(operation);
    }
  }

  /**  @brief 取消 ACK 不解除 payload 租约；这里只要求内核取消，原 CQE 决定终态。 */
  void cancel_operation(OperationState& op) noexcept {
    if (op.dispatch_->close_ || op.uncancellable())
      return;
    if (op.in_native()) {
      backend_.request_cancel(
          {op.token_.value_, &op.request_, op.native_key_address(), op.resource_.get()});
    } else if (!(op.execution_ == ExecutionPhase::BLOCKING)) {
      if (op.execution_ == ExecutionPhase::NATIVE_PENDING)
        remove_native_pending(op);
      op.mark_execution(ExecutionPhase::NATIVE_PENDING, false);
      finish(op, -op.cancellation_reason());
    }
  }

  /** @brief 原生结果与最终缓冲区归还分别推进，结果解释交给具体操作。 */
  void complete_native(const backend_event_t& event) noexcept {
    if (event.kind_ == BackendEventKind::CANCEL_ACK)
      return;
    auto held = pin(operation_token_t{event.key_});
    if (!held)
      return;
    auto& operation = *held.get();
    std::lock_guard lock(operation_mutex(operation));
    if (!operation.in_native() || operation.terminal())
      return;
    if (event.kind_ == BackendEventKind::BUFFER_RELEASE) {
      if (operation.execution_ != ExecutionPhase::NATIVE_RELEASE)
        return;
      operation.mark_execution(ExecutionPhase::NATIVE_RELEASE, false);
      operation.mark_native(false);
      finish_execution(operation, operation.native_result());
      return;
    }
    const auto result = operation.dispatch_->normalize_native_result_(operation, event.result_);
    if (event.flags_ & 1u) {
      operation.save_native_result(result);
      operation.mark_execution(ExecutionPhase::NATIVE_RELEASE, true);
      return;
    }
    operation.mark_native(false);
    finish_execution(operation, result);
  }

  /**
   * @brief 每个资源仅建立一次长期就绪注册，避免每次操作都执行 MOD 或重新布防。
   */
  int ensure_registration(ResourceState& resource) noexcept {
    if (resource.registered_)
      return 0;
    if (resource.regular_file_)
      return -ENOTSUP;
    const int result =
        backend_.register_resource(registration(resource.fd(), resource), resource.id_);
    if (!result)
      resource.registered_ = true;
    return result;
  }

  /** @brief 具体 descriptor 操作决定重试、观察或取消语义。 */
  void attempt(OperationState& operation) noexcept {
    if (operation.terminal() || operation.execution_ == ExecutionPhase::BLOCKING
        || operation.in_native())
      return;
    if (operation.cancellation_reason()) {
      finish(operation, -operation.cancellation_reason());
      return;
    }
    DescriptorService service{*this};
    operation.dispatch_->attempt_(operation, service);
  }

  void finish_execution(OperationState& operation, std::int64_t result) noexcept {
    DescriptorService service{*this};
    operation.dispatch_->execution_finished_(operation, service, result);
    if (!operation.terminal())
      finish(operation, result);
  }

  void execute_reserved_close(OperationState& operation) noexcept {
    auto self = shared_from_this();
    const auto token = operation.token_;
    auto held = pin(token);
    if (!held)
      std::terminate();
#if defined(_WIN32)
    forget_native_handle(operation.request_.fd_, operation.request_.native_kind_);
#endif
    const auto result = operation.dispatch_->perform_(operation);
    {
      std::lock_guard lock(operation_mutex(operation));
      operation.mark_execution(ExecutionPhase::BLOCKING, false);
      finish_execution(operation, result);
    }
    wake();
  }

  void submit_file(OperationState& op) noexcept {
    op.mark_execution(ExecutionPhase::BLOCKING, true);
    if (op.dispatch_->close_) {
      auto* work = op.dispatch_->cleanup_work_(op);
      if (!work)
        std::terminate();
      work->context_ = &op;
      work->execute_ = [](void* pointer) noexcept {
        auto& operation = *static_cast<OperationState*>(pointer);
        operation.owner_->execute_reserved_close(operation);
      };
      auto returns = returns_;
      returns->pending_.fetch_add(1, std::memory_order_relaxed);
      work->return_context_ = returns;
      work->after_return_ = [](void* pointer) noexcept {
        finish_callback_return(*static_cast<CallbackReturnState*>(pointer));
      };
      cleanup_->submit_reserved(*work);
      return;
    }
    auto self = shared_from_this();
    const auto token = op.token_;
    auto work = [self, token] {
      auto held = self->pin(token);
      if (!held)
        return;
      auto& operation = *held.get();
      {
        std::lock_guard lock(operation_mutex(operation));
        if (operation.cancellation_reason()) {
          operation.mark_execution(ExecutionPhase::BLOCKING, false);
          self->finish(operation, -operation.cancellation_reason());
          self->wake();
          return;
        }
      }
      const auto result = operation.dispatch_->perform_(operation);
      {
        std::lock_guard lock(operation_mutex(operation));
        operation.mark_execution(ExecutionPhase::BLOCKING, false);
        self->finish_execution(operation, result);
      }
      self->wake();
    };
    const auto submitted = fs_->try_submit(std::move(work));
    if (!submitted) {
      op.mark_execution(ExecutionPhase::BLOCKING, false);
      finish(op, -submitted.error().value());
    }
  }

  /**  @brief 终态仅发布一次；阻塞任务结束前不得进入终态。 */
  void finish(OperationState& op, std::int64_t result) noexcept {
    if (op.terminal() || (op.execution_ == ExecutionPhase::BLOCKING) || op.in_native())
      return;
    auto cleanup = op.dispatch_->commit_result_(op, result, op.cancellation_reason());
    if (cleanup) {
      int error{};
      const auto token = prepare_control(std::move(cleanup), {}, error);
      if (!token.value_)
        std::terminate();
      submit(token);
    }
    op.admission_ = AdmissionPhase::TERMINAL;
    if (op.deadline())
      deadlines_.erase(op.token_);
    const auto& resource = op.resource_;
    if (resource) {
      if (resource->reader() == &op)
        resource->set_reader(nullptr);
      if (resource->writer() == &op)
        resource->set_writer(nullptr);
      op.dispatch_->detach_resource_(op, *resource);
      if (resource->active_head_ == &op || op.resource_previous_ || op.resource_next_) {
        if (op.resource_previous_)
          op.resource_previous_->resource_next_ = op.resource_next_;
        else
          resource->active_head_ = op.resource_next_;
        if (op.resource_next_)
          op.resource_next_->resource_previous_ = op.resource_previous_;
        op.resource_previous_ = op.resource_next_ = nullptr;
        --resource->active_;
      }
      if (resource->write_shutdown() && !resource->writer() && !resource->write_reservation()
          && resource->fd() >= 0)
        issue_shutdown_write(*resource);
    }
    if (resource && resource->closing_ && !resource->active_)
      close_handle(*resource);
    else if (resource && stopped() && draining_ && !resource->active_)
      begin_close(*resource, nullptr);
    retire_identity(op);
    std::lock_guard completion_lock(completed_mutex_);
    op.completed_previous_ = completed_tail_;
    op.next_ = nullptr;
    if (completed_tail_)
      completed_tail_->next_ = &op;
    else
      completed_head_ = &op;
    completed_tail_ = &op;
    op.lifetime_.retired_.store(true, std::memory_order_release);
  }

  /**  @brief 发布 closing 状态后拒绝后续 I/O，并取消、排空已接受的请求。 */
  void begin_close(ResourceState& resource, OperationState* waiter) noexcept {
    if (waiter) {
      waiter->make_uncancellable();
      waiter->set_observer_next(resource.close_waiter_);
      resource.close_waiter_ = waiter;
    }
    resource.closing_ = true;
    auto* active = resource.active_head_;
    while (active) {
      auto* next = active->resource_next_;
      if (active != waiter && !active->dispatch_->close_) {
        active->record_cancellation(ECANCELED);
        cancel_operation(*active);
      }
      active = next;
    }
    if (!resource.active_)
      close_handle(resource);
  }

  /**
   *  @brief 方向和操作租约排空后独占接管 fd；原生 CLOSE 在收到实际 CQE 后才通知等待者完成。
   * @details handle.exchange(-1) 拒绝新 IO，但不代表内核 close 已完成；不能重复
   * close。
   */
  void close_handle(ResourceState& resource) noexcept {
    if (resource.close_pending_)
      return;
    const NativeDescriptor fd = resource.handle_.exchange(-1, std::memory_order_acq_rel);
    if (fd < 0) {
      finish_close_waiters(resource, 0);
      return;
    }
    if (resource.registered_)
      backend_.unregister_resource(registration(fd, resource));
    resource.registered_ = false;
    auto held = resource.shared_from_this();
    if (!resource.owns_handle_) {
      finish_close_waiters(resource, 0);
      return;
    }
    if (!held || !resource.close_record_)
      std::terminate();
    auto record = std::move(resource.close_record_);
    record->resource_ = std::move(held);
    record->request_.fd_ = fd;
#if defined(_WIN32)
    record->request_.native_kind_ = resource.native_kind_;
#endif
    auto* operation = record.get();
    record->lifetime_.initiating_.store(true, std::memory_order_relaxed);
    int error{};
    const auto token = prepare_control(std::move(record), {}, error);
    if (!token.value_)
      std::terminate();
    resource.close_pending_ = true;
    operation->admission_ = AdmissionPhase::ACTIVE;
    if (can_native_request(*operation))
      submit_native(*operation);
    else
      submit_file(*operation);
    operation->lifetime_.initiating_.store(false, std::memory_order_release);
    wake();
  }

  /** @brief 摘除关闭等待链，并让各等待操作取得同一关闭结果。 */
  void finish_close_waiters(ResourceState& resource, int error) noexcept {
    auto* waiter = std::exchange(resource.close_waiter_, nullptr);
    while (waiter) {
      auto* next = waiter->observer_next();
      // CLOSE 复用不进入 active 链的资源链接，finish 前必须结束其等待链角色。
      waiter->reset_observer();
      finish(*waiter, error ? -error : 0);
      waiter = next;
    }
  }

  /**  @brief 在锁内摘除一项待发布的完成；摘链后仍保持已分配状态，在 publish 返回后回收。 */
  bool is_queued(const OperationState& operation) const noexcept {
    return operation.completed_previous_ || operation.next_ || completed_head_ == &operation;
  }

  void remove_completed(OperationState& op) noexcept {
    if (op.completed_previous_)
      op.completed_previous_->next_ = op.next_;
    else
      completed_head_ = op.next_;
    if (op.next_)
      op.next_->completed_previous_ = op.completed_previous_;
    else
      completed_tail_ = op.completed_previous_;
    op.next_ = nullptr;
    op.completed_previous_ = nullptr;
  }

  /** @brief 结果已静止时关闭新查找；容量仍保留到通知返回。 */
  void retire_identity(OperationState& operation) noexcept {
    if (operation.slot_ == UINT32_MAX) {
      std::lock_guard lock(controls_mutex_);
      const auto found = native_controls_.find(operation.token_.value_);
      if (found == native_controls_.end() || found->second.operation_ != &operation)
        std::terminate();
      found->second.operation_ = nullptr;
    } else {
      registry_.retire(operation);
    }
  }

  /** @brief 完成链持有退役后的唯一 anchor；领取者复制独立交付数据。 */
  claimed_completion_t claim_completed_locked(OperationState& operation) noexcept {
    if (!is_queued(operation) || !operation.lifetime_.retired_.load(std::memory_order_acquire)
        || operation.lifetime_.initiating_.load(std::memory_order_acquire))
      return {};
    unsigned anchor = 1;
    if (!operation.lifetime_.borrowers_.compare_exchange_strong(
            anchor, 0, std::memory_order_acq_rel))
      return {};
    remove_completed(operation);
    claimed_completion_t delivery;
    delivery.operation_ = &operation;
    delivery.token_ = operation.token_;
    delivery.target_ = operation.target_;
    delivery.error_ = operation.dispatch_->error_(operation);
    delivery.control_ = operation.take_control_completion();
    operation.admission_ = AdmissionPhase::IDLE;
    operation.target_ = {};
    publishers_.fetch_add(1, std::memory_order_relaxed);
    if (operation.slot_ == UINT32_MAX) {
      std::lock_guard lock(controls_mutex_);
      const auto found = native_controls_.find(operation.token_.value_);
      if (found == native_controls_.end())
        std::terminate();
      delivery.owned_ = std::move(found->second.owned_);
      native_controls_.erase(found);
      controls_active_.fetch_sub(1, std::memory_order_acq_rel);
    }
    return delivery;
  }

  /** @brief 通知可以立即销毁帧；通知后只访问独立 token 与服务账本。 */
  void publish_claimed(claimed_completion_t delivery) noexcept {
    auto held_domain = shared_from_this();
    delivery.owned_.reset();
    if (delivery.control_) {
      delivery.control_(delivery.error_);
      delivery.control_ = {};
    }
    delivery.target_.publish();
    if (static_cast<std::uint32_t>(delivery.token_.value_) != UINT32_MAX)
      registry_.release(delivery.token_);
    publishers_.fetch_sub(1, std::memory_order_acq_rel);
    quiescent_cv_.notify_all();
  }

  /** @brief 一次摘取有界完成批次，释放队列锁后再逐项通知。 */
  std::size_t publish_completed(std::size_t budget) noexcept {
    std::size_t published = 0;
    while (published < budget) {
      std::array<claimed_completion_t, 64> batch;
      std::size_t count = 0;
      {
        std::lock_guard lock(completed_mutex_);
        auto* candidate = completed_head_;
        while (candidate && count < batch.size() && published + count < budget) {
          auto* next = candidate->next_;
          auto delivery = claim_completed_locked(*candidate);
          if (delivery.operation_)
            batch[count++] = std::move(delivery);
          candidate = next;
        }
      }
      if (!count)
        break;
      for (std::size_t index = 0; index < count; ++index)
        publish_claimed(std::move(batch[index]));
      published += count;
    }
    flush_deferred_cleanup();
    return published;
  }

  /** @brief 摘取有限清理批次，释放队列锁后才把任务交给专属通道。 */
  void flush_deferred_cleanup() noexcept {
    for (unsigned count = 0; count != 64; ++count) {
      std::shared_ptr<::faio::MoveOnlyFunction<void()>> job;
      {
        std::lock_guard lock(cleanup_mutex_);
        if (deferred_cleanup_.empty())
          return;
        job = std::move(deferred_cleanup_.front());
        deferred_cleanup_.pop_front();
      }
      returns_->pending_.fetch_add(1, std::memory_order_relaxed);
      auto result = cleanup_->try_submit(cleanup_job(job));
      if (!result) {
        returns_->pending_.fetch_sub(1, std::memory_order_acq_rel);
        std::lock_guard lock(cleanup_mutex_);
        deferred_cleanup_.push_front(std::move(job));
        return;
      }
    }
  }

  /** @brief 把更早的操作绝对截止时间并入本域最近截止时间缓存。 */
  void expire_deadlines() noexcept {
    std::array<operation_token_t, 256> tokens;
    const auto count = deadlines_.expired(tokens);
    for (std::size_t index = 0; index < count; ++index)
      request_cancel(tokens[index], CancelReason::DEADLINE);
  }

  std::shared_ptr<CallbackReturnState> returns_{std::make_shared<CallbackReturnState>(this)};
  BackendBox backend_; /**< 域唯一拥有的静态后端包装，负责原生提交、轮询与控制唤醒。 */
  OperationState* native_pending_head_{};
  OperationState* native_pending_tail_{};
  std::unordered_map<std::uint64_t, control_operation_slot_t>
      native_controls_; /**< 独立于普通操作池的原生控制状态，覆盖异步关闭等清理责任。 */
  std::atomic<std::size_t> controls_active_{};
  std::atomic<std::size_t> bindings_active_{}; /**< 首次登记退出前的后端和唤醒访问责任。 */
  std::size_t pending_resources_{}; /**< 索引锁保护的首次登记容量预留，尚未发布为长期资源。 */
  std::uint32_t next_control_{};    /**< 独立控制代际不复用，也不占用业务 token 的高位。 */
  const std::size_t max_resources_; /**< 同一 IO 域允许登记的长期资源数量上限。 */
  mutable std::mutex mutex_; /**< 只保护资源索引和停机登记，不进入普通操作的身份与交付路径。 */
  std::mutex controls_mutex_;
  std::mutex cleanup_mutex_;
  mutable std::mutex completed_mutex_;
  std::mutex pending_mutex_;
  std::mutex driver_mutex_; /**< 串行化后端驱动，防止多个线程同时消费同一完成队列。 */
  std::condition_variable_any
      quiescent_cv_; /**< 关闭方等待业务操作、发布者和清理责任全部排空的条件变量。 */
  OperationRegistry registry_;
  std::unordered_map<std::uint64_t, std::weak_ptr<ResourceState>>
      resources_; /**< 资源键到资源租约弱引用的索引，迟到事件须核对单调资源身份。 */
  std::vector<ResourcePtr> shutdown_resources_; /**< 在资源接纳时按实际规模保留的停机快照。 */
  std::unordered_map<NativeDescriptor, std::weak_ptr<ResourceState>>
      descriptors_;                  /**< 原生句柄到资源租约弱引用的索引，用于复用既有资源归属。 */
  std::uint64_t next_resource_{};    /**< 下一个单调资源身份，零保留给后端唤醒通道。 */
  OperationState* completed_head_{}; /**< 域内等待锁外发布的完成链表头。 */
  OperationState* completed_tail_{}; /**< 完成链表尾，追加完成时无需分配或遍历。 */
  DeadlineHeap deadlines_;
  std::atomic<bool> stopped_{};    /**< 停止状态的跨线程发布标志，后续接纳和查询据此拒绝新工作。 */
  std::atomic<int> fatal_error_{}; /**< 首次永久驱动故障；在内核引用排空前禁止结果回收。 */
  std::atomic<bool> draining_{};   /**< 域是否处于排空阶段，已接管的完成责任仍须履行。 */
  std::stop_source stop_;          /**< 本操作或任务图的停止源，向已登记等待者广播协作取消。 */
  std::shared_ptr<blocking::Service> fs_, dns_,
      cleanup_; /**< 共享关闭清理服务，不能因普通请求容量不足丢弃清理责任。 */
  bool own_fs_{}, own_dns_{},
      own_cleanup_{}; /**< 清理服务是否由本域创建，决定析构时是否负责关闭。 */
#if defined(__linux__) && (!defined(FAIO_HAS_IO_URING) || !FAIO_HAS_IO_URING)
  const bool current_thread_submissions_; /**< 仅当前线程 runtime 使用本地挂起快路径。 */
  std::unique_ptr<RetainedEventBatch> retained_events_; /**< 仅当前线程 epoll 域分配。 */
#endif
  std::shared_ptr<IoPlacementGroup> placement_; /**< 同一运行时多个 IO 域之间的资源放置服务租约。 */
  std::atomic<std::size_t> publishers_{}; /**< 仍在锁外发布结果的线程数，域静止必须等待它们退出。 */
  std::unordered_map<std::uint64_t, ::faio::MoveOnlyFunction<void()>>
      shutdown_cleanups_; /**< 持有回调自身状态的资源清理表，停机时必须执行。 */
  std::unordered_map<std::uint64_t, bool>
      owned_cleanup_tickets_;    /**< 已扫描的登记保留排空票据，直到关闭方确认。 */
  std::uint64_t next_cleanup_{}; /**< 单调分配的停机清理登记编号。 */
  std::deque<std::shared_ptr<::faio::MoveOnlyFunction<void()>>>
      deferred_cleanup_; /**< 服务暂时饱和时保留的清理任务，后续驱动负责重试。 */
};

inline BlockingJobLease::~BlockingJobLease() {
  if (!returns_)
    return;
  auto returning = std::move(returns_);
  // pending 非零时 owning 引擎仍在排空，先结束强 lease，尾声归零后不再访问域。
  owner_.reset();
  IoDomain::finish_callback_return(*returning);
}

}  // namespace faio::io::detail

#include "faio/detail/io/core/descriptor_service_impl.hpp"
