/**
 * @file faio/detail/io/core/operation_state.hpp
 * @brief 具体操作共用的身份、借用和交付节点。
 */
#pragma once
#include "faio/detail/common/move_only_function.hpp"
#include "faio/detail/blocking/service.hpp"
#include "faio/detail/io/protocol/typed_request.hpp"
#include "faio/detail/io/protocol/completion.hpp"
#include "faio/detail/io/core/operation_result.hpp"
#include "faio/detail/io/core/submission.hpp"
#include <atomic>
#include <mutex>

namespace faio::io::detail {
class DescriptorService;

/** @brief 无需挂起的即时操作结果。 */
struct immediate_result_t {
 public:
  std::int64_t result_{};
  StartDisposition disposition_{StartDisposition::COMPLETED};
};

/** @brief 在异构执行边界保存具体参数的入口和结果属性。 */
struct operation_dispatch_t {
  std::int64_t (*perform_)(OperationState&) noexcept {};
  int (*validate_)(const request_base_t&) noexcept {};
  bool (*empty_)(const OperationState&) noexcept {};
  bool (*native_allowed_)(const OperationState&) noexcept {};
  OperationKind (*native_opcode_)(const request_base_t&) noexcept {};
  bool (*reuse_would_block_)(const OperationState&) noexcept {};
  bool (*may_wait_)(const request_base_t&) noexcept {};
  OperationOwner* (*cleanup_slot_)(OperationState&) noexcept {};
  blocking::Service::reserved_work_t* (*cleanup_work_)(OperationState&) noexcept {};
  void (*prepare_cleanup_)(OperationState&, const std::shared_ptr<blocking::Service>&){};
  OperationOwner (*commit_result_)(OperationState&, std::int64_t, int) noexcept {};
  int (*error_)(const OperationState&) noexcept {};
  std::int64_t (*normalize_native_result_)(OperationState&, std::int64_t) noexcept {};
  void (*attempt_)(OperationState&, DescriptorService&) noexcept {};
  bool (*start_)(OperationState&, DescriptorService&) noexcept {};
  void (*execution_finished_)(OperationState&, DescriptorService&, std::int64_t) noexcept {};
  void (*attach_resource_)(OperationState&, ResourceState&) noexcept {};
  void (*detach_resource_)(OperationState&, ResourceState&) noexcept {};
  bool (*file_request_)(const OperationState&) noexcept {};
  std::uint32_t direction_{};
  bool close_{};
  bool creates_unbound_handle_{};
};

/** @brief 接纳阶段与具体执行阶段分别转换。 */
enum class AdmissionPhase : std::uint8_t { IDLE, PREPARED, ACTIVE, TERMINAL };
enum class ExecutionPhase : std::uint8_t {
  IDLE,
  BLOCKING,
  NATIVE_PENDING,
  NATIVE_INFLIGHT,
  NATIVE_RELEASE
};

/** @brief 启动和并发查找退出后才能移交发布责任。 */
struct operation_lifetime_t {
 public:
  std::atomic<unsigned> borrowers_{0};
  std::atomic<bool> initiating_{false};
  std::atomic<bool> retired_{false};
};

/** @brief 未启用关闭记录的身份额度由记录析构时撤销。 */
class ControlRegistration {
 public:
  std::shared_ptr<IoDomain> owner_;
  operation_token_t token_{};
  void (*release_)(IoDomain&, operation_token_t) noexcept {};
  ControlRegistration() = default;
  ControlRegistration(const ControlRegistration&) = delete;
  ControlRegistration& operator=(const ControlRegistration&) = delete;

  ControlRegistration(ControlRegistration&& other) noexcept
      : owner_(std::move(other.owner_)), token_(other.token_), release_(other.release_) {}

  ControlRegistration& operator=(ControlRegistration&& other) noexcept {
    if (this != &other) {
      reset();
      owner_ = std::move(other.owner_);
      token_ = other.token_;
      release_ = other.release_;
    }
    return *this;
  }

  ~ControlRegistration() { reset(); }

  void reset() noexcept {
    if (owner_) {
      auto service = std::move(owner_);
      release_(*service, token_);
    }
  }
};

/** @brief 参数由具体对象拥有；本节点只协调接纳和完成交付。 */
class OperationState {
 public:
  explicit OperationState(request_base_t& parameters) noexcept : request_(parameters) {}

  virtual ~OperationState() = default;
  OperationState(const OperationState&) = delete;
  OperationState& operator=(const OperationState&) = delete;

  virtual const std::optional<std::chrono::steady_clock::time_point>& deadline() const noexcept {
    static const std::optional<std::chrono::steady_clock::time_point> absent;
    return absent;
  }

  virtual void* reservation() const noexcept { return nullptr; }

  virtual bool establishes_reservation() const noexcept { return false; }

  virtual void consume_reservation() noexcept {}

  virtual bool empty_success() const noexcept { return false; }

  virtual bool uncancellable() const noexcept { return false; }

  virtual void make_uncancellable() noexcept {}

  virtual bool bypass_resource_registration() const noexcept { return false; }

  virtual int cancellation_reason() const noexcept { return 0; }

  virtual void record_cancellation(int) noexcept {}

  virtual void reset_cancellation() noexcept {}

  virtual void record_would_block(std::uint64_t) noexcept {}

  virtual bool observed_would_block(std::uint64_t) const noexcept { return false; }

  virtual std::uint64_t* native_key_address() noexcept { return nullptr; }

  virtual OperationState* native_pending_next() const noexcept { return nullptr; }

  virtual OperationState* native_pending_previous() const noexcept { return nullptr; }

  virtual void set_native_pending_next(OperationState*) noexcept { std::terminate(); }

  virtual void set_native_pending_previous(OperationState*) noexcept { std::terminate(); }

  virtual void save_native_result(std::int64_t) noexcept { std::terminate(); }

  virtual std::int64_t native_result() const noexcept { std::terminate(); }

  virtual void reset_observer() noexcept {}

  virtual OperationState* observer_next() const noexcept { return nullptr; }

  virtual void set_observer_next(OperationState*) noexcept { std::terminate(); }

  virtual OperationOwner* result_cleanup() noexcept { return nullptr; }

  virtual blocking::Service::reserved_work_t* cleanup_work() noexcept { return nullptr; }

  virtual void prepare_cleanup(const std::shared_ptr<blocking::Service>&) {}

  virtual ::faio::MoveOnlyFunction<void()>* cleanup_action() noexcept { return nullptr; }

  virtual bool has_cleanup_action() const noexcept { return false; }

  virtual void set_cleanup_action(::faio::MoveOnlyFunction<void()>) noexcept { std::terminate(); }

  virtual void set_control_registration(ControlRegistration) noexcept { std::terminate(); }

  virtual void set_control_completion(::faio::MoveOnlyFunction<void(int)>) noexcept {
    std::terminate();
  }

  virtual ::faio::MoveOnlyFunction<void(int)> take_control_completion() noexcept { return {}; }

  bool allocated() const noexcept { return admission_ != AdmissionPhase::IDLE; }

  bool accepted() const noexcept {
    return admission_ == AdmissionPhase::ACTIVE || admission_ == AdmissionPhase::TERMINAL;
  }

  bool terminal() const noexcept { return admission_ == AdmissionPhase::TERMINAL; }

  bool in_native() const noexcept {
    return execution_ == ExecutionPhase::NATIVE_INFLIGHT
           || execution_ == ExecutionPhase::NATIVE_RELEASE;
  }

  void mark_native(bool value) noexcept {
    if (value)
      execution_ = ExecutionPhase::NATIVE_INFLIGHT;
    else if (in_native())
      execution_ = ExecutionPhase::IDLE;
  }

  void mark_execution(ExecutionPhase phase, bool value) noexcept {
    if (value)
      execution_ = phase;
    else if (execution_ == phase)
      execution_ = ExecutionPhase::IDLE;
  }

  request_base_t& request_;
  ResourcePtr resource_; /**< 已接纳的资源访问 lease，与系统调用参数分别拥有。 */
  IoDomain* owner_{};
  const operation_dispatch_t* dispatch_{};
  CompletionTarget target_;
  operation_lifetime_t lifetime_;
  std::mutex gate_;
  operation_token_t token_{};
  std::uint32_t slot_{}, generation_{};
  AdmissionPhase admission_{AdmissionPhase::IDLE};
  ExecutionPhase execution_{ExecutionPhase::IDLE};
  OperationState* resource_next_{};
  OperationState* resource_previous_{};
  OperationState* next_{};
  OperationState* completed_previous_{};
};

/** @brief 只有 reactor 的标量即时路径保存 EAGAIN 与代际观察。 */
template <bool Enabled>
class OperationObservation {
 public:
  void record(std::uint64_t) noexcept {}

  bool matches(std::uint64_t) const noexcept { return false; }
};

template <>
class OperationObservation<true> {
 public:
  void record(std::uint64_t generation) noexcept {
    observed_ = true;
    generation_ = generation;
  }

  bool matches(std::uint64_t generation) const noexcept {
    return observed_ && generation_ == generation;
  }

 private:
  bool observed_{};
  std::uint64_t generation_{};
};

template <OperationKind Kind>
inline constexpr bool needs_reactor_observation =
#if !defined(_WIN32) && (!defined(__linux__) || !defined(FAIO_HAS_IO_URING) || !FAIO_HAS_IO_URING)
    Kind == OperationKind::RECV || Kind == OperationKind::SEND || Kind == OperationKind::READ
    || Kind == OperationKind::WRITE;
#else
    false;
#endif

/** @brief 只有产生句柄的操作持有未交付结果的预留清理责任。 */
template <bool Enabled>
struct operation_result_storage_t {};

template <>
struct operation_result_storage_t<true> {
  mutable OperationOwner cleanup_;
};

/** @brief 执行进度与清理工作仅存放在对应的具体操作节点。 */
template <OperationKind Kind>
struct operation_execution_storage_t {};

template <>
struct operation_execution_storage_t<OperationKind::CONNECT> {
  bool connecting_{};
};

template <>
struct operation_execution_storage_t<OperationKind::CLOSE> {
  blocking::Service::reserved_work_t work_;
  blocking::ReservedLane lane_;
  ::faio::MoveOnlyFunction<void()> action_;
};

/** @brief 仅可能交给所选原生后端的操作保存登记与 pending 链。 */
template <OperationKind Kind>
inline constexpr bool has_native_execution =
#if defined(_WIN32)
    Kind == OperationKind::RECV || Kind == OperationKind::SEND || Kind == OperationKind::RECVFROM
    || Kind == OperationKind::SENDTO || Kind == OperationKind::RECVMSG
    || Kind == OperationKind::SENDMSG || Kind == OperationKind::ACCEPT
    || Kind == OperationKind::CONNECT || Kind == OperationKind::READ || Kind == OperationKind::WRITE
    || Kind == OperationKind::READY;
#elif defined(__linux__) && defined(FAIO_HAS_IO_URING) && FAIO_HAS_IO_URING
    Kind != OperationKind::CANCEL && Kind != OperationKind::UNSUPPORTED;
#else
    false;
#endif

/** @brief 只有 ZC 的首个结果需要跨最终 NOTIF 保留。 */
template <OperationKind Kind>
inline constexpr bool stores_native_result =
#if defined(__linux__) && defined(FAIO_HAS_IO_URING) && FAIO_HAS_IO_URING
    Kind == OperationKind::SEND_ZC || Kind == OperationKind::SENDMSG_ZC;
#else
    false;
#endif

template <bool Enabled>
struct native_result_storage_t {};

template <>
struct native_result_storage_t<true> {
  std::int64_t result_{};
};

template <bool Enabled, bool StoresResult>
struct native_operation_storage_t {};

template <bool StoresResult>
struct native_operation_storage_t<true, StoresResult> : native_result_storage_t<StoresResult> {
  std::uint64_t key_{};
  OperationState* next_{};
  OperationState* previous_{};
};

/** @brief 只有 READY 保存独立观察链接；CLOSE 复用不进入 active 链的资源链接。 */
template <bool Enabled>
struct observer_operation_storage_t {};

template <>
struct observer_operation_storage_t<true> {
  OperationState* next_{};
};

/** @brief 稳定操作只借用与自身类别一致的结果 ticket。 */
template <class Request>
class TypedOperation
    : public OperationState,
      private operation_result_storage_t<OperationResultTraits<Request::kind>::produces_handle>,
      private operation_execution_storage_t<Request::kind> {
 public:
  using ResultType = OperationResult<Request::kind>;

  TypedOperation(Request& request,
                 CompletionTicket<ResultType>& completion,
                 OperationSubmission& submission) noexcept
      : OperationState(request), ticket_(&completion), submission_(&submission) {}

  const std::optional<std::chrono::steady_clock::time_point>& deadline() const noexcept override {
    return submission_->deadline();
  }

  void* reservation() const noexcept override { return submission_->reservation(); }

  bool establishes_reservation() const noexcept override {
    return submission_->establishes_reservation();
  }

  void consume_reservation() noexcept override { submission_->consume_reservation(); }

  bool empty_success() const noexcept override { return submission_->empty_success(); }

  bool uncancellable() const noexcept override { return submission_->uncancellable(); }

  void make_uncancellable() noexcept override { submission_->make_uncancellable(); }

  bool bypass_resource_registration() const noexcept override {
#if defined(_WIN32)
    if (request_.native_kind_ == NativeHandleKind::WINDOWS_HANDLE)
      return true;
#endif
    return submission_->bypass_resource_registration();
  }

  int cancellation_reason() const noexcept override { return submission_->cancellation_reason(); }

  void record_cancellation(int reason) noexcept override {
    submission_->record_cancellation(reason);
  }

  void reset_cancellation() noexcept override { submission_->reset_cancellation(); }

  void record_would_block(std::uint64_t generation) noexcept override {
    observation_.record(generation);
  }

  bool observed_would_block(std::uint64_t generation) const noexcept override {
    return observation_.matches(generation);
  }

  std::uint64_t* native_key_address() noexcept override {
    if constexpr (has_native_execution<Request::kind>)
      return &native_.key_;
    return nullptr;
  }

  OperationState* native_pending_next() const noexcept override {
    if constexpr (has_native_execution<Request::kind>)
      return native_.next_;
    return nullptr;
  }

  OperationState* native_pending_previous() const noexcept override {
    if constexpr (has_native_execution<Request::kind>)
      return native_.previous_;
    return nullptr;
  }

  void set_native_pending_next(OperationState* next) noexcept override {
    if constexpr (has_native_execution<Request::kind>)
      native_.next_ = next;
    else
      std::terminate();
  }

  void set_native_pending_previous(OperationState* previous) noexcept override {
    if constexpr (has_native_execution<Request::kind>)
      native_.previous_ = previous;
    else
      std::terminate();
  }

  void save_native_result(std::int64_t result) noexcept override {
    if constexpr (stores_native_result<Request::kind>)
      native_.result_ = result;
    else
      std::terminate();
  }

  std::int64_t native_result() const noexcept override {
    if constexpr (stores_native_result<Request::kind>)
      return native_.result_;
    std::terminate();
  }

  void reset_observer() noexcept override {
    if constexpr (Request::kind == OperationKind::READY)
      observer_.next_ = nullptr;
    else if constexpr (Request::kind == OperationKind::CLOSE)
      resource_next_ = nullptr;
  }

  OperationState* observer_next() const noexcept override {
    if constexpr (Request::kind == OperationKind::READY)
      return observer_.next_;
    else if constexpr (Request::kind == OperationKind::CLOSE)
      return resource_next_;
    return nullptr;
  }

  void set_observer_next(OperationState* next) noexcept override {
    if constexpr (Request::kind == OperationKind::READY)
      observer_.next_ = next;
    // CLOSE 等待者在 active 链入队前转入关闭等待链，两种链接角色互斥。
    else if constexpr (Request::kind == OperationKind::CLOSE)
      resource_next_ = next;
    else
      std::terminate();
  }

  OperationOwner* result_cleanup() noexcept override {
    if constexpr (OperationResultTraits<Request::kind>::produces_handle)
      return &this->cleanup_;
    return nullptr;
  }

  /** @brief 裸句柄结果交付给调用方时结束服务预留，文件 provider 另行转交记录。 */
  void release_result_cleanup() const noexcept {
    if constexpr (OperationResultTraits<Request::kind>::produces_handle)
      this->cleanup_.reset();
  }

  bool& connecting() noexcept
    requires(Request::kind == OperationKind::CONNECT)
  {
    return this->connecting_;
  }

  blocking::Service::reserved_work_t* cleanup_work() noexcept override {
    if constexpr (Request::kind == OperationKind::CLOSE)
      return &this->work_;
    return nullptr;
  }

  void prepare_cleanup(const std::shared_ptr<blocking::Service>& service) override {
    if constexpr (Request::kind == OperationKind::CLOSE)
      if (!this->lane_)
        this->lane_ = blocking::ReservedLane{service};
  }

  ::faio::MoveOnlyFunction<void()>* cleanup_action() noexcept override {
    if constexpr (Request::kind == OperationKind::CLOSE)
      return &this->action_;
    return nullptr;
  }

  bool has_cleanup_action() const noexcept override {
    if constexpr (Request::kind == OperationKind::CLOSE)
      return static_cast<bool>(this->action_);
    return false;
  }

  void set_cleanup_action(::faio::MoveOnlyFunction<void()> action) noexcept override {
    if constexpr (Request::kind == OperationKind::CLOSE)
      this->action_ = std::move(action);
    else
      std::terminate();
  }

  void store_result(Expected<ResultType> result) noexcept {
    ticket_->store_result(std::move(result));
  }

  const Expected<ResultType>& completion_result() const noexcept {
    return ticket_->completion_result();
  }

 private:
  CompletionTicket<ResultType>* ticket_;
  OperationSubmission* submission_;
  [[no_unique_address]] native_operation_storage_t<has_native_execution<Request::kind>,
                                                   stores_native_result<Request::kind>> native_;
  [[no_unique_address]] observer_operation_storage_t<Request::kind == OperationKind::READY>
      observer_;

  [[no_unique_address]] OperationObservation<needs_reactor_observation<Request::kind>> observation_;
};

/** @brief 先构造关闭参数，状态基类随后取得有效的参数引用。 */
class CloseOperationStorage {
 public:
  explicit CloseOperationStorage(TypedRequest<OperationKind::CLOSE>&& value)
      : parameters_(std::move(value)) {}

  TypedRequest<OperationKind::CLOSE> parameters_;
  CompletionTicket<void> completion_;
};

/** @brief 唯一物理关闭责任拥有独立参数、控制身份和结果通知。 */
class CloseOperation final : public CloseOperationStorage,
                             public TypedOperation<TypedRequest<OperationKind::CLOSE>> {
 public:
  explicit CloseOperation(TypedRequest<OperationKind::CLOSE> value)
      : CloseOperationStorage(std::move(value)),
        TypedOperation(parameters_, completion_, close_submission()) {}

  void set_control_registration(ControlRegistration value) noexcept override {
    registration_ = std::move(value);
  }

  void set_control_completion(::faio::MoveOnlyFunction<void(int)> value) noexcept override {
    control_ = std::move(value);
  }

  ::faio::MoveOnlyFunction<void(int)> take_control_completion() noexcept override {
    return std::move(control_);
  }

  ControlRegistration registration_;
  ::faio::MoveOnlyFunction<void(int)> control_;
};

/** @brief 控制身份在接纳后拥有独立关闭节点，业务身份不承担节点分配。 */
struct control_operation_slot_t {
  OperationState* operation_{};
  std::unique_ptr<OperationState> owned_;
};
}  // namespace faio::io::detail
