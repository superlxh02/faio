#pragma once
/**
 * @file faio/detail/io/backend/iocp/backend.hpp
 * @brief Windows 原生完成端口后端与中立 backend_protocol 的桥接。
 */
#include "faio/detail/io/protocol/backend.hpp"
#if defined(_WIN32)
#include "faio/detail/io/backend/iocp/overlapped_state.hpp"
#include "faio/detail/io/backend/iocp/execution_storage.hpp"
#include "faio/detail/io/protocol/reactor.hpp"
#include "faio/detail/io/protocol/typed_request.hpp"
#include "faio/detail/io/platform/windows/error.hpp"
#include "faio/detail/io/platform/windows/socket.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace faio::io::windows {
/** @brief WSAPoll 的位值不同于公共 Readiness；仅在执行器边界转换一次。 */
constexpr std::uint32_t poll_readiness_flags(short observed) noexcept {
  std::uint32_t flags{};
  if (observed & (POLLRDNORM | POLLRDBAND | POLLPRI))
    flags |= detail::READABLE_BIT;
  if (observed & (POLLWRNORM | POLLWRBAND))
    flags |= detail::WRITABLE_BIT;
  if (observed & (POLLERR | POLLNVAL))
    flags |= detail::ERROR_BIT;
  if (observed & POLLHUP)
    flags |= detail::READABLE_BIT | detail::WRITABLE_BIT | detail::CLOSED_BIT;
  return flags;
}

/**
 * @brief 原生完成端口，使用地址稳定的 OVERLAPPED 池，支持批量消费和精确取消。
 * @details 内核仅保存 OVERLAPPED，不保存协程或 awaiter。请求由等待器或独立控制节点持有，
 * 在原完成包被消费前不得复用负载；CancelIoEx 返回不能替代原完成包。
 * 仅在启用 FILE_SKIP_COMPLETION_PORT_ON_SUCCESS 时，同步成功才合成一次结果。
 * ready 使用不消费数据的 WSAPoll；存在观察者时，单次等待不超过 1 ms。
 * 普通网络和文件请求始终使用原生 OVERLAPPED API。
 */
class IocpBackend {
  using RequestType = detail::request_base_t; /**< 仅借用操作绑定信息，负载由具体请求持有。 */
  using Kind = detail::OperationKind;         /**< 种类标签，用于区分请求、事件或句柄。 */
  using Event = detail::backend_event_t;      /**< 该后端对外产生的统一完成事件类型。 */
  using EventKind = detail::BackendEventKind; /**< 用于区分业务完成、就绪与控制回执的事件种类。 */
  using HandleKind =
      detail::NativeHandleKind; /**< 区分 POSIX 描述符、Windows socket 与文件句柄的标签类型。 */
  /** @brief 后端登记项。 */
  struct entry_t;
  using NativePrefix = overlapped_operation_state_t<
      entry_t>; /**< 标准布局前缀允许从原生 OVERLAPPED 安全恢复池节点。 */

  static_assert(std::is_standard_layout_v<NativePrefix>);
  static_assert(offsetof(NativePrefix, overlapped_) == 0);

  enum class ExecutionShape { SCALAR, DATAGRAM_RECEIVE, MESSAGE, ACCEPT, TRANSFER, READY, COUNT };

  /** @brief 公共节点只保存完成身份和生命周期，不含具体系统调用参数。 */
  struct entry_t {
    NativePrefix native_;
    std::uint64_t token_{};
    RequestType* request_{};
    entry_t *next_{}, *ready_next_{};
    std::size_t slot_{};
    ExecutionShape shape_{ExecutionShape::READY};
    std::int64_t immediate_{};
    bool active_{}, synthetic_{}, skip_{}, cancelled_{}, short_io_{}, polling_{};
  };

  /** @brief 具体节点只追加当前原生调用需要的执行存储。 */
  template <class Storage>
  struct execution_entry_t : entry_t {
    Storage execution_;
  };

  using EntryOwner = std::unique_ptr<entry_t, void (*)(entry_t*)>;

  template <ExecutionShape Shape>
  using StorageFor = std::conditional_t<
      Shape == ExecutionShape::SCALAR,
      execution::scalar_socket_t,
      std::conditional_t<
          Shape == ExecutionShape::DATAGRAM_RECEIVE,
          execution::datagram_receive_t,
          std::conditional_t<
              Shape == ExecutionShape::MESSAGE,
              execution::message_t,
              std::conditional_t<Shape == ExecutionShape::ACCEPT,
                                 execution::accept_t,
                                 std::conditional_t<Shape == ExecutionShape::TRANSFER,
                                                    execution::transfer_t,
                                                    execution::ready_t>>>>>;

  static constexpr ExecutionShape shape_for(Kind operation) noexcept {
    switch (operation) {
      case Kind::RECV:
      case Kind::SEND:
      case Kind::SEND_ZC:
      case Kind::SENDTO:
        return ExecutionShape::SCALAR;
      case Kind::RECVFROM:
        return ExecutionShape::DATAGRAM_RECEIVE;
      case Kind::RECVMSG:
      case Kind::SENDMSG:
      case Kind::SENDMSG_ZC:
        return ExecutionShape::MESSAGE;
      case Kind::ACCEPT:
        return ExecutionShape::ACCEPT;
      case Kind::READ:
      case Kind::WRITE:
      case Kind::CONNECT:
        return ExecutionShape::TRANSFER;
      default:
        return ExecutionShape::READY;
    }
  }

  template <Kind Operation>
  static auto& execution_for(entry_t& node) noexcept {
    return static_cast<execution_entry_t<StorageFor<shape_for(Operation)>>&>(node).execution_;
  }

  template <ExecutionShape Shape>
  static EntryOwner make_entry() {
    using Concrete = execution_entry_t<StorageFor<Shape>>;
    auto node = std::make_unique<Concrete>();
    node->native_.owner_ = node.get();
    node->shape_ = Shape;
    return {node.release(),
            [](entry_t* value) { std::default_delete<Concrete>{}(static_cast<Concrete*>(value)); }};
  }

  static EntryOwner make_entry(ExecutionShape shape) {
    switch (shape) {
      case ExecutionShape::SCALAR:
        return make_entry<ExecutionShape::SCALAR>();
      case ExecutionShape::DATAGRAM_RECEIVE:
        return make_entry<ExecutionShape::DATAGRAM_RECEIVE>();
      case ExecutionShape::MESSAGE:
        return make_entry<ExecutionShape::MESSAGE>();
      case ExecutionShape::ACCEPT:
        return make_entry<ExecutionShape::ACCEPT>();
      case ExecutionShape::TRANSFER:
        return make_entry<ExecutionShape::TRANSFER>();
      default:
        return make_entry<ExecutionShape::READY>();
    }
  }

  /** @brief 同形状空闲节点直接复用；总缓存满时才替换其它形状的空闲节点。 */
  entry_t* acquire(Kind operation) {
    const auto shape = shape_for(operation);
    auto& matching = free_[static_cast<std::size_t>(shape)];
    if (matching) {
      auto* node = matching;
      matching = node->next_;
      return node;
    }
    auto owned = make_entry(shape);
    auto* node = owned.get();
    if (entries_.size() < capacity_) {
      node->slot_ = entries_.size();
      entries_.push_back(std::move(owned));
      return node;
    }
    for (auto& available : free_) {
      if (!available)
        continue;
      auto* previous = available;
      available = previous->next_;
      node->slot_ = previous->slot_;
      entries_[node->slot_] = std::move(owned);
      return node;
    }
    return nullptr;
  }

  /** @brief 原生句柄登记记录。 */
  struct registration_t {
    HandleKind kind_; /**< 种类标签，用于区分请求、事件或句柄。 */
    bool skip_;       /**< 是否跳过本次原生动作，由外层状态仲裁决定。 */
  };

 public:
  static constexpr bool native_proactor = true,
                        poll_flushes_submissions =
                            true; /**< poll 是否负责冲刷待提交请求，避免驱动器重复提交。 */
  static constexpr const char* backend_name = "iocp"; /**< 后端名称常量，用于能力报告与诊断。 */

  /** @brief 预留有界节点索引，具体执行存储按首次使用的形状建立。 */
  explicit IocpBackend(std::size_t capacity = 4096) : capacity_(capacity) {
    if (auto network = initialize_winsock(); !network)
      throw std::system_error(network.error().value(), std::system_category(), "WSAStartup");
    entries_.reserve(capacity);
    port_ = ::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    if (!port_)
      throw std::system_error(::GetLastError(), std::system_category(), "CreateIoCompletionPort");
  }

  /** @brief 禁止复制构造 Windows IOCP 原生完成后端。 */
  IocpBackend(const IocpBackend&) = delete;

  /** @brief 销毁 Windows IOCP 原生完成后端。 */
  ~IocpBackend() {
    if (active_)
      std::terminate();
    if (port_)
      ::CloseHandle(port_);
  }

  /** @brief 返回实际后端用于诊断的静态名称。 */
  const char* name() const noexcept { return backend_name; }

  /**  @brief 持久关联完整位宽句柄；失败时不接管调用方的所有权。 */
  int register_resource(detail::native_registration_t handle, std::uint64_t) noexcept {
    std::lock_guard lock(mutex_);
    return register_resource_locked(handle);
  }

  /**  @brief IOCP 关联不能解除；删除用户态缓存，实际关闭仍由资源负责。 */
  void unregister_resource(detail::native_registration_t handle) noexcept {
    std::lock_guard lock(mutex_);
    registrations_.erase(handle.value_);
  }

  /** @brief 查询初始化时固定的原生能力，避免普通请求热路径重复探测平台。 */
  bool supports(std::uint32_t value) const noexcept {
    switch (static_cast<Kind>(value)) {
      case Kind::RECV:
      case Kind::SEND:
      case Kind::RECVFROM:
      case Kind::SENDTO:
      case Kind::RECVMSG:
      case Kind::SENDMSG:
      case Kind::ACCEPT:
      case Kind::CONNECT:
      case Kind::READ:
      case Kind::WRITE:
      case Kind::READY:
        return true;
      default:
        return false;
    }
  }

  /** @brief 接受前取得稳定节点；同步失败不保留任何内核 payload 引用。
   * @pre request 和 native_key 均指向有效的操作存储。
   */
  detail::backend_submit_result_t try_submit(detail::backend_operation_t operation) noexcept {
    std::lock_guard lock(mutex_);
    if (const auto failure = failure_error_.load(std::memory_order_acquire))
      return {detail::BackendSubmitStatus::REJECTED, failure};
    auto& r = *operation.request_;
    if (!supports(static_cast<std::uint32_t>(r.kind_)) && r.kind_ != Kind::SEND_ZC
        && r.kind_ != Kind::SENDMSG_ZC)
      return {detail::BackendSubmitStatus::REJECTED, EOPNOTSUPP};
    if (r.kind_ == Kind::ACCEPT && detail::request_cast<Kind::ACCEPT>(r).no_wait_)
      return {detail::BackendSubmitStatus::REJECTED, EOPNOTSUPP};
    if (active_ == capacity_)
      return {detail::BackendSubmitStatus::WOULD_QUEUE, 0};
    if (r.fd_ < 0)
      return {detail::BackendSubmitStatus::REJECTED, EBADF};
    const detail::native_registration_t handle{static_cast<std::uintptr_t>(r.fd_), r.native_kind_};
    if (int error = register_resource_locked(handle); error)
      return {detail::BackendSubmitStatus::REJECTED, -error};
    entry_t* node;
    try {
      node = acquire(r.kind_);
    } catch (...) {
      return {detail::BackendSubmitStatus::REJECTED, ENOMEM};
    }
    if (!node)
      return {detail::BackendSubmitStatus::WOULD_QUEUE, 0};
    node->next_ = nullptr;
    node->native_.overlapped_ = {};
    node->token_ = operation.token_;
    node->request_ = &r;
    node->active_ = true;
    node->synthetic_ = node->cancelled_ = false;
    node->short_io_ = node->polling_ = false;
    node->skip_ = registrations_.at(handle.value_).skip_;
    *operation.native_key_ = node->slot_ + 1;
    try {
      if (int error = issue(*node); error) {
        recycle(*node);
        *operation.native_key_ = 0;
        return {detail::BackendSubmitStatus::REJECTED, error};
      }
    } catch (const std::invalid_argument&) {
      recycle(*node);
      *operation.native_key_ = 0;
      return {detail::BackendSubmitStatus::REJECTED, EINVAL};
    } catch (...) {
      recycle(*node);
      *operation.native_key_ = 0;
      return {detail::BackendSubmitStatus::REJECTED, ENOMEM};
    }
    ++active_;
    ++statistics_.native_submitted_;
    ++statistics_.native_flushed_;
    return {detail::BackendSubmitStatus::ACCEPTED, 0};
  }

  /** @brief 提交缓冲的写入或已准备的后端请求，失败保留尚未完成的责任。 */
  detail::backend_flush_result_t flush() noexcept { return {}; }

  /** @brief token 与请求键共同校验；取消成功后仍保留原完成包责任。
   * @pre request 和 native_key 指向提交时的操作存储。
   */
  void request_cancel(detail::backend_operation_t operation) noexcept {
    std::lock_guard lock(mutex_);
    auto& r = *operation.request_;
    const auto key = *operation.native_key_;
    if (!key || key > entries_.size())
      return;
    auto* node = entries_[key - 1].get();
    if (!node || !node->active_ || node->token_ != operation.token_ || node->cancelled_)
      return;
    node->cancelled_ = true;
    if ((r.kind_ == Kind::READY || node->polling_) && !node->synthetic_) {
      remove_ready(*node);
      complete_immediate(*node, -ECANCELED);
    } else if (!node->synthetic_)
      (void)::CancelIoEx(reinterpret_cast<HANDLE>(r.fd_), &node->native_.overlapped_);
    wake();
  }

  /**  @brief 批量消费原请求的完成包；内核等待不持提交锁，允许远程 submit/cancel。 */
  int poll(std::span<Event> output, std::optional<int> timeout) noexcept {
    if (output.empty())
      return 0;
    std::size_t count{};
    bool has_ready{};
    {
      std::lock_guard lock(mutex_);
      scan_ready();
      count = drain_immediate(output);
      has_ready = ready_ != nullptr;
    }
    if (count)
      return static_cast<int>(count);
    std::array<OVERLAPPED_ENTRY, 256> packets;
    ULONG removed{};
    DWORD wait = timeout ? static_cast<DWORD>(std::max(*timeout, 0)) : INFINITE;
    if (failure_error_.load(std::memory_order_acquire))
      wait = 0;
    if (has_ready)
      wait = std::min<DWORD>(wait, 1);
    if (!::GetQueuedCompletionStatusEx(port_,
                                       packets.data(),
                                       static_cast<ULONG>(std::min(output.size(), packets.size())),
                                       &removed,
                                       wait,
                                       FALSE)) {
      DWORD error = ::GetLastError();
      if (error != WAIT_TIMEOUT)
        remember_failure(encode_windows_error(error));
    }
    {
      std::lock_guard lock(mutex_);
      for (ULONG i = 0; i < removed; ++i) {
        auto& packet = packets[i];
        if (!packet.lpOverlapped) {
          wake_pending_.store(false, std::memory_order_release);
          continue;
        }
        auto* node = reinterpret_cast<NativePrefix*>(packet.lpOverlapped)->owner_;
        if (!node->active_ || node->synthetic_)
          std::terminate();
        output[count++] = {EventKind::RESULT, node->token_, decode(*node, packet), 0};
        --active_;
        ++statistics_.native_completed_;
        recycle(*node);
      }
      scan_ready();
      count += drain_immediate(output.subspan(count));
    }
    if (count)
      return static_cast<int>(count);
    return -failure_error_.load(std::memory_order_acquire);
  }

  /**  @brief 通知包只唤醒控制面；通过原子门合并跨线程通知。 */
  void wake() const noexcept {
    if (!wake_pending_.exchange(true, std::memory_order_acq_rel))
      if (!::PostQueuedCompletionStatus(port_, 0, 0, nullptr))
        remember_failure(encode_windows_error(::GetLastError()));
  }

  /** @brief drain 策略保留已接受的 I/O，不提前取消。 */
  void begin_shutdown() noexcept { wake(); }

  /** @brief 请求取消并保留节点；真实原操作完成包到达前不解除内核访问责任。 */
  bool begin_failure(int error) noexcept {
    remember_failure(error);
    std::lock_guard lock(mutex_);
    for (auto& owned : entries_) {
      auto& node = *owned;
      if (!node.active_ || node.synthetic_)
        continue;
      if (node.polling_ || node.request_->kind_ == Kind::READY) {
        remove_ready(node);
        complete_immediate(node, -ECANCELED);
      } else
        (void)::CancelIoEx(reinterpret_cast<HANDLE>(node.request_->fd_), &node.native_.overlapped_);
    }
    wake();
    return true;
  }

  int failure_error() const noexcept { return failure_error_.load(std::memory_order_acquire); }

  /** @brief 检查执行、内核引用和完成责任是否均已归还。 */
  bool quiescent() const noexcept {
    std::lock_guard lock(mutex_);
    return active_ == 0;
  }

  /** @brief 读取后端累计的提交、完成和控制事件统计。 */
  detail::backend_statistics_t statistics() const noexcept {
    std::lock_guard lock(mutex_);
    return statistics_;
  }

 private:
  void remember_failure(int error) const noexcept {
    if (error <= 0)
      error = EIO;
    int empty = 0;
    failure_error_.compare_exchange_strong(empty, error, std::memory_order_acq_rel);
  }

  /** @brief 在后端锁内把完整宽度原生句柄关联到完成端口。 */
  int register_resource_locked(detail::native_registration_t handle) noexcept {
    if (const auto failure = failure_error_.load(std::memory_order_acquire))
      return -failure;
    if (handle.kind_ != HandleKind::WINDOWS_SOCKET && handle.kind_ != HandleKind::WINDOWS_HANDLE
        && handle.kind_ != HandleKind::WINDOWS_PIPE)
      return -EINVAL;
    if (auto it = registrations_.find(handle.value_); it != registrations_.end())
      return it->second.kind_ == handle.kind_ ? 0 : -EINVAL;
    try {
      auto [it, inserted] =
          registrations_.emplace(handle.value_, registration_t{handle.kind_, false});
      (void)inserted;
      HANDLE native = reinterpret_cast<HANDLE>(handle.value_);
      if (!::CreateIoCompletionPort(native, port_, 0, 0)) {
        DWORD error = ::GetLastError();
        registrations_.erase(it);
        return -encode_windows_error(error);
      }
      it->second.skip_ =
          handle.kind_ != HandleKind::WINDOWS_PIPE
          && ::SetFileCompletionNotificationModes(native, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS)
                 != FALSE;
      return 0;
    } catch (...) {
      return -ENOMEM;
    }
  }

  /** @brief 按 socket 提供者查询 Windows 扩展函数入口，失败保留原生错误。 */
  template <class Function>
  static int extension(SOCKET socket, GUID id, Function& output) noexcept {
    DWORD bytes{};
    return ::WSAIoctl(socket,
                      SIO_GET_EXTENSION_FUNCTION_POINTER,
                      &id,
                      sizeof(id),
                      &output,
                      sizeof(output),
                      &bytes,
                      nullptr,
                      nullptr)
               ? encode_winsock_error(::WSAGetLastError())
               : 0;
  }

  /**  @brief 固定 WSABUF 数组；复制描述符而不复制业务数据，检查 ULONG 溢出。 */
  WSABUF* buffers(execution::message_t& state,
                  DWORD& count,
                  const iovec* vectors,
                  std::size_t size) {
    if (size > detail::native_iov_limit || (size && !vectors))
      throw std::invalid_argument("WSABUF count");
    WSABUF* output = state.scalar_.data();
    if (size > state.scalar_.size()) {
      state.vectors_.resize(size);
      output = state.vectors_.data();
    }
    for (std::size_t i = 0; i < size; ++i) {
      if (vectors[i].iov_len > ULONG_MAX)
        throw std::invalid_argument("WSABUF length");
      output[i] = {static_cast<ULONG>(vectors[i].iov_len), static_cast<char*>(vectors[i].iov_base)};
    }
    count = static_cast<DWORD>(size);
    if (!count) {
      output[0] = {0, nullptr};
      count = 1;
    }
    return output;
  }

  /**
   *  @brief PEEK 和 DONTWAIT 使用非 OVERLAPPED Winsock，绝不在 worker 阻塞。
   * @details PEEK 的非 OVERLAPPED 形式由 Winsock 约定明确支持；DONTWAIT 必须
   *          立即交付 WSAEWOULDBLOCK，提交时须保持标志以避免长期挂起。
   *          数据报 WSAEMSGSIZE 已复制部分字节，按便携 recv 约定交付该进度。
   */
  /** @brief 根据已接纳操作的类别调用对应参数入口。 */
  template <class Function>
  static auto dispatch_request(RequestType& request, Function&& function) {
    switch (request.kind_) {
      case Kind::RECV:
        return function(detail::request_cast<Kind::RECV>(request));
      case Kind::SEND:
        return function(detail::request_cast<Kind::SEND>(request));
      case Kind::SEND_ZC:
        return function(detail::request_cast<Kind::SEND_ZC>(request));
      case Kind::RECVFROM:
        return function(detail::request_cast<Kind::RECVFROM>(request));
      case Kind::SENDTO:
        return function(detail::request_cast<Kind::SENDTO>(request));
      case Kind::RECVMSG:
        return function(detail::request_cast<Kind::RECVMSG>(request));
      case Kind::SENDMSG:
        return function(detail::request_cast<Kind::SENDMSG>(request));
      case Kind::SENDMSG_ZC:
        return function(detail::request_cast<Kind::SENDMSG_ZC>(request));
      case Kind::CONNECT:
        return function(detail::request_cast<Kind::CONNECT>(request));
      case Kind::ACCEPT:
        return function(detail::request_cast<Kind::ACCEPT>(request));
      case Kind::READ:
        return function(detail::request_cast<Kind::READ>(request));
      case Kind::WRITE:
        return function(detail::request_cast<Kind::WRITE>(request));
      case Kind::READY:
        return function(detail::request_cast<Kind::READY>(request));
      default:
        std::terminate();
    }
  }

  /** @brief 使用具体参数执行非重叠的短暂 socket 调用。 */
  template <class Request>
  std::int64_t short_socket_typed(entry_t& node, Request& r) noexcept {
    constexpr auto operation = Request::kind;
    auto& state = execution_for<operation>(node);
    if constexpr (operation == Kind::RECVMSG) {
      const auto result = recv_message(r.fd_, r.output_message_, r.flags_);
      return result < 0 ? -encode_winsock_error(::WSAGetLastError()) : result;
    } else if constexpr (operation == Kind::SENDMSG || operation == Kind::SENDMSG_ZC) {
      r.message_.msg_iov = r.vectors_.data();
      const auto result = send_message(r.fd_, &r.message_, r.flags_);
      return result < 0 ? -encode_winsock_error(::WSAGetLastError()) : result;
    } else if constexpr (operation == Kind::RECV || operation == Kind::RECVFROM
                         || operation == Kind::SEND || operation == Kind::SEND_ZC
                         || operation == Kind::SENDTO) {
      constexpr bool receive = operation == Kind::RECV || operation == Kind::RECVFROM;
      const SOCKET socket = static_cast<SOCKET>(r.fd_);
      state.flags_ = static_cast<DWORD>(r.flags_ & ~MSG_DONTWAIT);
      if constexpr (receive)
        state.scalar_[0] = {static_cast<ULONG>(std::min<std::size_t>(r.length_, ULONG_MAX)),
                            static_cast<char*>(r.buffer_)};
      else
        state.scalar_[0] = {static_cast<ULONG>(std::min<std::size_t>(r.length_, ULONG_MAX)),
                            const_cast<char*>(static_cast<const char*>(r.const_buffer_))};
      state.bytes_ = 0;
      int status{};
      if constexpr (operation == Kind::RECV)
        status = ::WSARecv(
            socket, state.scalar_.data(), 1, &state.bytes_, &state.flags_, nullptr, nullptr);
      else if constexpr (operation == Kind::RECVFROM) {
        state.address_length_ = sizeof(state.address_);
        status = ::WSARecvFrom(socket,
                               state.scalar_.data(),
                               1,
                               &state.bytes_,
                               &state.flags_,
                               reinterpret_cast<sockaddr*>(&state.address_),
                               &state.address_length_,
                               nullptr,
                               nullptr);
      } else if constexpr (operation == Kind::SEND || operation == Kind::SEND_ZC)
        status = ::WSASend(
            socket, state.scalar_.data(), 1, &state.bytes_, state.flags_, nullptr, nullptr);
      else
        status = ::WSASendTo(socket,
                             state.scalar_.data(),
                             1,
                             &state.bytes_,
                             state.flags_,
                             reinterpret_cast<const sockaddr*>(&r.address_),
                             r.address_length_,
                             nullptr,
                             nullptr);
      if (status == SOCKET_ERROR) {
        const int error = ::WSAGetLastError();
        if (error != WSAEMSGSIZE || !receive)
          return -encode_winsock_error(error);
      }
      return state.bytes_;
    } else
      return -EOPNOTSUPP;
  }

  /** @brief 从后端条目分派即时 socket 尝试。 */
  std::int64_t short_socket(entry_t& node) noexcept {
    return dispatch_request(*node.request_, [this, &node](auto& request) -> std::int64_t {
      return short_socket_typed(node, request);
    });
  }

  /**
   *  @brief 每种业务请求只调用对应的原生 API，PENDING
   * 与同步成功各保留完成责任。
   */
  /** @brief 仅为当前操作准备原生参数并调用对应的 Windows API。 */
  template <class Request>
  int issue_typed(entry_t& node, Request& r) {
    constexpr auto operation = Request::kind;
    auto& state = execution_for<operation>(node);
    auto* overlapped = &node.native_.overlapped_;
    const SOCKET socket = static_cast<SOCKET>(r.fd_);
    if constexpr (operation == Kind::READY) {
      node.ready_next_ = ready_;
      ready_ = &node;
      return 0;
    } else if constexpr (operation == Kind::READ || operation == Kind::WRITE) {
      if (r.native_kind_ != HandleKind::WINDOWS_HANDLE
          && r.native_kind_ != HandleKind::WINDOWS_PIPE)
        return EINVAL;
      const auto offset = r.native_kind_ == HandleKind::WINDOWS_PIPE || r.windows_implicit_cursor_
                              ? std::uint64_t{0}
                              : r.offset_;
      overlapped->Offset = static_cast<DWORD>(offset);
      overlapped->OffsetHigh = static_cast<DWORD>(offset >> 32);
      const auto length = static_cast<DWORD>(std::min<std::size_t>(r.length_, MAXDWORD));
      BOOL success;
      if constexpr (operation == Kind::READ)
        success = ::ReadFile(
            reinterpret_cast<HANDLE>(r.fd_), r.buffer_, length, &state.bytes_, overlapped);
      else
        success = ::WriteFile(
            reinterpret_cast<HANDLE>(r.fd_), r.const_buffer_, length, &state.bytes_, overlapped);
      if (success) {
        if (node.skip_)
          complete_immediate(node, state.bytes_);
        return 0;
      }
      const DWORD error = ::GetLastError();
      if (error == ERROR_IO_PENDING)
        return 0;
      if constexpr (operation == Kind::READ) {
        if (error == ERROR_HANDLE_EOF
            || (r.native_kind_ == HandleKind::WINDOWS_PIPE
                && (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED))) {
          complete_immediate(node, 0);
          return 0;
        }
      }
      return encode_windows_error(error);
    } else {
      if (r.native_kind_ != HandleKind::WINDOWS_SOCKET)
        return EINVAL;
      if constexpr (operation == Kind::CONNECT) {
        int type{}, length = sizeof(type);
        if (::getsockopt(socket, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &length))
          return encode_winsock_error(::WSAGetLastError());
        if (type == SOCK_DGRAM) {
          if (::connect(socket, reinterpret_cast<sockaddr*>(&r.address_), r.address_length_))
            return encode_winsock_error(::WSAGetLastError());
          complete_immediate(node, 0);
          return 0;
        }
        LPFN_CONNECTEX function{};
        GUID id = WSAID_CONNECTEX;
        if (int error = extension(socket, id, function); error)
          return error;
        sockaddr_storage local{};
        int size = sizeof(local);
        if (::getsockname(socket, reinterpret_cast<sockaddr*>(&local), &size) == SOCKET_ERROR) {
          local.ss_family = r.address_.ss_family;
          size = local.ss_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
          if (::bind(socket, reinterpret_cast<sockaddr*>(&local), size))
            return encode_winsock_error(::WSAGetLastError());
        }
        const BOOL success = function(socket,
                                      reinterpret_cast<sockaddr*>(&r.address_),
                                      r.address_length_,
                                      nullptr,
                                      0,
                                      &state.bytes_,
                                      overlapped);
        if (success) {
          if (node.skip_)
            complete_immediate(node, 0);
          return 0;
        }
        const int error = ::WSAGetLastError();
        return error == WSA_IO_PENDING ? 0 : encode_winsock_error(error);
      } else if constexpr (operation == Kind::ACCEPT) {
        LPFN_ACCEPTEX function{};
        GUID id = WSAID_ACCEPTEX;
        if (int error = extension(socket, id, function); error)
          return error;
        sockaddr_storage local{};
        int size = sizeof(local);
        if (::getsockname(socket, reinterpret_cast<sockaddr*>(&local), &size))
          return encode_winsock_error(::WSAGetLastError());
        state.accepted_.reset(::WSASocketW(local.ss_family,
                                           SOCK_STREAM,
                                           IPPROTO_TCP,
                                           nullptr,
                                           0,
                                           WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT));
        if (state.accepted_.get() == INVALID_SOCKET)
          return encode_winsock_error(::WSAGetLastError());
        const BOOL success = function(socket,
                                      state.accepted_.get(),
                                      state.accept_addresses_.data(),
                                      0,
                                      sizeof(sockaddr_storage) + 16,
                                      sizeof(sockaddr_storage) + 16,
                                      &state.bytes_,
                                      overlapped);
        if (success) {
          if (node.skip_)
            complete_immediate(node, 0);
          return 0;
        }
        const int error = ::WSAGetLastError();
        return error == WSA_IO_PENDING ? 0 : encode_winsock_error(error);
      } else {
        constexpr bool receive =
            operation == Kind::RECV || operation == Kind::RECVFROM || operation == Kind::RECVMSG;
        if constexpr (operation == Kind::RECV) {
          if (!r.length_) {
            int type{}, size = sizeof(type);
            if (::getsockopt(socket, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &size))
              return encode_winsock_error(::WSAGetLastError());
            if (type == SOCK_STREAM) {
              complete_immediate(node, 0);
              return 0;
            }
          }
        }
        if ((r.flags_ & MSG_DONTWAIT) || (receive && (r.flags_ & MSG_PEEK))) {
          node.short_io_ = true;
          const auto result = short_socket_typed(node, r);
          if (result == -encode_winsock_error(WSAEWOULDBLOCK) && !(r.flags_ & MSG_DONTWAIT)) {
            node.polling_ = true;
            node.ready_next_ = ready_;
            ready_ = &node;
            return 0;
          }
          if (result < 0)
            return static_cast<int>(-result);
          complete_immediate(node, result);
          return 0;
        }
        int status = SOCKET_ERROR;
        if constexpr (operation == Kind::RECVMSG || operation == Kind::SENDMSG
                      || operation == Kind::SENDMSG_ZC) {
          auto& message = [&]() -> msghdr& {
            if constexpr (operation == Kind::RECVMSG)
              return *r.output_message_;
            else
              return r.message_;
          }();
          auto* vectors = [&] {
            if constexpr (operation == Kind::RECVMSG)
              return message.msg_iov;
            else
              return r.vectors_.data();
          }();
          const auto size = [&] {
            if constexpr (operation == Kind::RECVMSG)
              return static_cast<std::size_t>(message.msg_iovlen);
            else
              return r.vectors_.size();
          }();
          state.message_.lpBuffers = buffers(state, state.message_.dwBufferCount, vectors, size);
          state.message_.name = static_cast<sockaddr*>(message.msg_name);
          state.message_.namelen = message.msg_namelen;
          if (message.msg_controllen > ULONG_MAX)
            return EINVAL;
          state.message_.Control = {static_cast<ULONG>(message.msg_controllen),
                                    static_cast<char*>(message.msg_control)};
          state.message_.dwFlags = static_cast<DWORD>(r.flags_ & ~MSG_DONTWAIT);
          if constexpr (operation == Kind::RECVMSG) {
            if (!message.msg_name && !message.msg_control) {
              state.flags_ = state.message_.dwFlags;
              status = ::WSARecv(socket,
                                 state.message_.lpBuffers,
                                 state.message_.dwBufferCount,
                                 &state.bytes_,
                                 &state.flags_,
                                 overlapped,
                                 nullptr);
            } else {
              LPFN_WSARECVMSG function{};
              GUID id = WSAID_WSARECVMSG;
              if (int error = extension(socket, id, function); error)
                return error;
              status = function(socket, &state.message_, &state.bytes_, overlapped, nullptr);
            }
          } else {
            if (!message.msg_control)
              status = message.msg_name ? ::WSASendTo(socket,
                                                      state.message_.lpBuffers,
                                                      state.message_.dwBufferCount,
                                                      &state.bytes_,
                                                      state.message_.dwFlags,
                                                      static_cast<sockaddr*>(message.msg_name),
                                                      message.msg_namelen,
                                                      overlapped,
                                                      nullptr)
                                        : ::WSASend(socket,
                                                    state.message_.lpBuffers,
                                                    state.message_.dwBufferCount,
                                                    &state.bytes_,
                                                    state.message_.dwFlags,
                                                    overlapped,
                                                    nullptr);
            else {
              LPFN_WSASENDMSG function{};
              GUID id = WSAID_WSASENDMSG;
              if (int error = extension(socket, id, function); error)
                return error;
              status = function(socket,
                                &state.message_,
                                state.message_.dwFlags,
                                &state.bytes_,
                                overlapped,
                                nullptr);
            }
          }
        } else {
          if constexpr (receive)
            state.scalar_[0] = {static_cast<ULONG>(std::min<std::size_t>(r.length_, ULONG_MAX)),
                                static_cast<char*>(r.buffer_)};
          else
            state.scalar_[0] = {static_cast<ULONG>(std::min<std::size_t>(r.length_, ULONG_MAX)),
                                const_cast<char*>(static_cast<const char*>(r.const_buffer_))};
          state.flags_ = static_cast<DWORD>(r.flags_ & ~MSG_DONTWAIT);
          if constexpr (operation == Kind::RECV)
            status = ::WSARecv(
                socket, state.scalar_.data(), 1, &state.bytes_, &state.flags_, overlapped, nullptr);
          else if constexpr (operation == Kind::RECVFROM)
            status = ::WSARecvFrom(socket,
                                   state.scalar_.data(),
                                   1,
                                   &state.bytes_,
                                   &state.flags_,
                                   reinterpret_cast<sockaddr*>(&state.address_),
                                   &state.address_length_,
                                   overlapped,
                                   nullptr);
          else if constexpr (operation == Kind::SENDTO)
            status = ::WSASendTo(socket,
                                 state.scalar_.data(),
                                 1,
                                 &state.bytes_,
                                 state.flags_,
                                 reinterpret_cast<sockaddr*>(&r.address_),
                                 r.address_length_,
                                 overlapped,
                                 nullptr);
          else
            status = ::WSASend(
                socket, state.scalar_.data(), 1, &state.bytes_, state.flags_, overlapped, nullptr);
        }
        if (status == 0) {
          if (node.skip_)
            complete_immediate(node, state.bytes_);
          return 0;
        }
        const int error = ::WSAGetLastError();
        if (error == WSAEMSGSIZE && receive) {
          if constexpr (operation == Kind::RECVMSG) {
            state.flags_ |= MSG_TRUNC;
            if (!(state.message_.dwFlags & (MSG_TRUNC | MSG_CTRUNC)))
              state.message_.dwFlags |= MSG_TRUNC;
          }
          complete_immediate(node, state.bytes_);
          return 0;
        }
        return error == WSA_IO_PENDING ? 0 : encode_winsock_error(error);
      }
    }
  }

  /** @brief 在接纳边界恢复具体请求并启动原生操作。 */
  int issue(entry_t& node) {
    return dispatch_request(*node.request_, [this, &node](auto& request) -> int {
      constexpr auto operation = std::remove_cvref_t<decltype(request)>::kind;
      auto& state = execution_for<operation>(node);
      if constexpr (requires { state.bytes_; })
        state.bytes_ = 0;
      if constexpr (requires { state.flags_; })
        state.flags_ = 0;
      if constexpr (requires { state.message_; })
        state.message_ = {};
      if constexpr (requires { state.address_; }) {
        state.address_ = {};
        state.address_length_ = sizeof(state.address_);
      }
      return issue_typed(node, request);
    });
  }

  /**
   * @brief 完成后更新 socket 上下文及输出；若取消与接受成功竞争，由域清理新接受的 socket。
   */
  /** @brief 根据具体操作交付句柄、地址或消息输出。 */
  template <class Request>
  std::int64_t finalize_typed(entry_t& node, Request& r, std::int64_t result) noexcept {
    constexpr auto operation = Request::kind;
    auto& state = execution_for<operation>(node);
    if (result < 0)
      return result;
    if constexpr (operation == Kind::RECVMSG || operation == Kind::SENDMSG
                  || operation == Kind::SENDMSG_ZC) {
      if (node.short_io_)
        return result;
    }
    if constexpr (operation == Kind::ACCEPT) {
      const SOCKET socket = static_cast<SOCKET>(r.fd_);
      if (::setsockopt(state.accepted_.get(),
                       SOL_SOCKET,
                       SO_UPDATE_ACCEPT_CONTEXT,
                       reinterpret_cast<const char*>(&socket),
                       sizeof(socket)))
        return -encode_winsock_error(::WSAGetLastError());
      u_long enabled = 1;
      if (::ioctlsocket(state.accepted_.get(), FIONBIO, &enabled))
        return -encode_winsock_error(::WSAGetLastError());
      if (r.output_address_ && r.output_address_length_) {
        int size = *r.output_address_length_;
        if (::getpeername(state.accepted_.get(), r.output_address_, &size))
          return -encode_winsock_error(::WSAGetLastError());
        *r.output_address_length_ = size;
      }
      return static_cast<std::int64_t>(state.accepted_.release());
    } else if constexpr (operation == Kind::CONNECT) {
      const SOCKET socket = static_cast<SOCKET>(r.fd_);
      int type{}, length = sizeof(type);
      if (::getsockopt(socket, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &length))
        return -encode_winsock_error(::WSAGetLastError());
      if (type == SOCK_STREAM
          && ::setsockopt(socket, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, nullptr, 0))
        return -encode_winsock_error(::WSAGetLastError());
      return 0;
    } else if constexpr (operation == Kind::RECVFROM) {
      if (r.output_address_ && r.output_address_length_) {
        const int size = std::min<int>(*r.output_address_length_, state.address_length_);
        if (size > 0)
          std::memcpy(r.output_address_, &state.address_, static_cast<std::size_t>(size));
        *r.output_address_length_ = state.address_length_;
      }
    } else if constexpr (operation == Kind::RECVMSG) {
      if (r.output_message_) {
        if (!r.output_message_->msg_name && !r.output_message_->msg_control)
          state.message_.dwFlags = state.flags_;
        r.output_message_->msg_flags = static_cast<int>(state.message_.dwFlags);
        r.output_message_->msg_namelen = state.message_.namelen;
        r.output_message_->msg_controllen = state.message_.Control.len;
      }
    }
    return result;
  }

  /** @brief 在最后原生访问结束后更新该操作的输出。 */
  std::int64_t finalize(entry_t& node, std::int64_t result) noexcept {
    return dispatch_request(*node.request_, [this, &node, result](auto& request) -> std::int64_t {
      return finalize_typed(node, request, result);
    });
  }

  /**
   * @brief 将批量 API 完成包中的 NTSTATUS，通过对应原生 API 转换为公开错误域。
   * @details GetQueuedCompletionStatusEx 成功仅表示取到完成包，不代表业务成功。
   * 此处传入 FALSE 仅读取已完成的状态，不会在驱动线程中再次等待。
   */
  std::int64_t decode(entry_t& node, const OVERLAPPED_ENTRY& packet) noexcept {
    std::int64_t result = packet.dwNumberOfBytesTransferred;
    if (packet.Internal != 0) {
      DWORD bytes{}, flags{};
      auto& r = *node.request_;
      if (r.native_kind_ == HandleKind::WINDOWS_SOCKET) {
        if (!::WSAGetOverlappedResult(
                static_cast<SOCKET>(r.fd_), &node.native_.overlapped_, &bytes, FALSE, &flags)) {
          int error = ::WSAGetLastError();
          if (error == WSAEMSGSIZE
              && (r.kind_ == Kind::RECV || r.kind_ == Kind::RECVFROM || r.kind_ == Kind::RECVMSG)) {
            if (r.kind_ == Kind::RECVMSG) {
              auto& state = execution_for<Kind::RECVMSG>(node);
              state.flags_ |= MSG_TRUNC;
              if (!(state.message_.dwFlags & (MSG_TRUNC | MSG_CTRUNC)))
                state.message_.dwFlags |= MSG_TRUNC;
            }
            result = bytes;
          } else
            result = -encode_winsock_error(error);
        } else
          result = bytes;
      } else if (!::GetOverlappedResult(
                     reinterpret_cast<HANDLE>(r.fd_), &node.native_.overlapped_, &bytes, FALSE)) {
        DWORD error = ::GetLastError();
        result =
            r.kind_ == Kind::READ
                    && (error == ERROR_HANDLE_EOF
                        || (r.native_kind_ == HandleKind::WINDOWS_PIPE
                            && (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED)))
                ? 0
                : -encode_windows_error(error);
      } else
        result = bytes;
    }
    return finalize(node, result);
  }

  /**  @brief 记录无后续内核包的结果；不调用域回调，不提前复用节点。 */
  void complete_immediate(entry_t& node, std::int64_t result) noexcept {
    node.synthetic_ = true;
    node.immediate_ = result;
    node.next_ = nullptr;
    if (done_tail_)
      done_tail_->next_ = &node;
    else
      done_ = &node;
    done_tail_ = &node;
  }

  /**  @brief 合成完成和内核完成具有相同的计数、finalize 与回收边界。 */
  std::size_t drain_immediate(std::span<Event> output) noexcept {
    std::size_t count{};
    while (done_ && count < output.size()) {
      auto* node = done_;
      done_ = node->next_;
      if (!done_)
        done_tail_ = nullptr;
      output[count++] = {EventKind::RESULT, node->token_, finalize(*node, node->immediate_), 0};
      --active_;
      ++statistics_.native_completed_;
      recycle(*node);
    }
    return count;
  }

  /** @brief 从内部就绪链移除条目，避免重复交付同一观察结果。 */
  void remove_ready(entry_t& node) noexcept {
    auto** link = &ready_;
    while (*link && *link != &node)
      link = &(*link)->ready_next_;
    if (*link)
      *link = node.ready_next_;
    node.ready_next_ = nullptr;
  }

  /**  @brief 每个观察者独立查询，不合并消费、不执行零字节 recv 或 peek。 */
  void scan_ready() noexcept {
    for (auto* node = ready_; node;) {
      auto* next = node->ready_next_;
      auto& r = *node->request_;
      WSAPOLLFD descriptor{
          static_cast<SOCKET>(r.fd_),
          static_cast<SHORT>(
              node->polling_
                  ? POLLRDNORM
                  : ((detail::request_cast<Kind::READY>(r).argument_ & 1 ? POLLRDNORM : 0)
                     | (detail::request_cast<Kind::READY>(r).argument_ & 2 ? POLLWRNORM : 0))),
          0};
      int result = ::WSAPoll(&descriptor, 1, 0);
      if (result < 0 || descriptor.revents) {
        if (node->polling_ && result >= 0) {
          const auto observed = short_socket(*node);
          if (observed == -encode_winsock_error(WSAEWOULDBLOCK)) {
            node = next;
            continue;
          }
          remove_ready(*node);
          complete_immediate(*node, observed);
          node = next;
          continue;
        }
        remove_ready(*node);
        complete_immediate(
            *node,
            result < 0 ? -encode_winsock_error(::WSAGetLastError())
                       : static_cast<std::int64_t>(poll_readiness_flags(descriptor.revents)));
      }
      node = next;
    }
  }

  /**  @brief 只在拒绝前或最终结果消费后归还池；接受失败的临时 socket 不泄漏。 */
  void recycle(entry_t& node) noexcept {
    if (node.shape_ == ExecutionShape::ACCEPT)
      execution_for<Kind::ACCEPT>(node).accepted_.reset();
    node.active_ = false;
    node.request_ = nullptr;
    node.ready_next_ = nullptr;
    auto& available = free_[static_cast<std::size_t>(node.shape_)];
    node.next_ = available;
    available = &node;
  }

  HANDLE port_{};            /**< 拥有的 IOCP 完成端口句柄，后端销毁时释放。 */
  mutable std::mutex mutex_; /**< 保护后端的共享状态；调度与用户回调应遵循锁外调用协议。 */
  mutable std::atomic<bool>
      wake_pending_{}; /**< 尚未被轮询方消费的控制通知，合并重复唤醒但保留通知责任。 */
  mutable std::atomic<int> failure_error_{}; /**< 首个永久故障不授予归还原生访问责任的权限。 */
  const std::size_t capacity_;
  std::vector<EntryOwner> entries_; /**< 拥有地址稳定的 IOCP 操作条目，回收前内核不得再引用。 */
  std::unordered_map<std::uintptr_t, registration_t>
      registrations_; /**< 原生句柄到资源键的长期注册表。 */
  std::array<entry_t*, static_cast<std::size_t>(ExecutionShape::COUNT)> free_{};
  entry_t *done_{}, *done_tail_{}, *ready_{}; /**< 待交付的就绪结果或就绪条目链表头。 */
  std::size_t active_{};                      /**< 尚未消费最终完成的已接受后端请求数量。 */
  detail::backend_statistics_t statistics_{}; /**< 后端提交、完成及控制事件的诊断统计。 */
};

}  // namespace faio::io::windows
#endif
