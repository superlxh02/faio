/**
 * @file faio/detail/io/service/socket_service.hpp
 * @brief 套接字服务拥有非等待执行和安全零拷贝的后端选择。
 */
#pragma once
#include "faio/detail/io/core/services.hpp"
#include "faio/detail/io/awaiter/accept.hpp"
#include "faio/detail/io/awaiter/recvmsg.hpp"
#include "faio/detail/io/awaiter/send.hpp"
#include "faio/detail/io/service/start_options.hpp"
#include <concepts>
#include <coroutine>
#include <span>
#include <variant>

namespace faio::io::detail {
inline service_result_t<NativeDescriptor> complete_accept_nowait(const ResourcePtr& resource,
                                                                 sockaddr* address,
                                                                 socklen_t* length,
                                                                 void* reservation = nullptr) {
  bool executed = false;
  auto result = with_resource(
      resource,
      Interest::READABLE,
      [&]() -> Expected<NativeDescriptor> {
        TypedRequest<OperationKind::ACCEPT> parameters;
        parameters.fd_ = resource->fd();
        parameters.output_address_ = address;
        parameters.output_address_length_ = length;
        bool connecting = false;
        executed = true;
        const auto value = platform_operations::perform(parameters, connecting);
        if (value < 0)
          return std::unexpected{decode_io_error(static_cast<int>(-value))};
        return static_cast<NativeDescriptor>(value);
      },
      reservation);
  return {executed ? StartDisposition::COMPLETED : StartDisposition::REJECTED, std::move(result)};
}

inline service_result_t<std::size_t> complete_receive_message_nowait(const ResourcePtr& resource,
                                                                     msghdr* message,
                                                                     int flags,
                                                                     void* reservation = nullptr) {
  if (!message)
    return {StartDisposition::REJECTED, std::unexpected{make_error(EFAULT)}};
  if constexpr (std::signed_integral<decltype(message->msg_iovlen)>)
    if (message->msg_iovlen < 0)
      return {StartDisposition::REJECTED, std::unexpected{make_error(EINVAL)}};
  if (static_cast<std::size_t>(message->msg_iovlen) > native_iov_limit)
    return {StartDisposition::REJECTED, std::unexpected{make_error(EINVAL)}};
  if (message->msg_iovlen && !message->msg_iov)
    return {StartDisposition::REJECTED, std::unexpected{make_error(EFAULT)}};
  bool executed = false;
  auto result = with_resource(
      resource,
      Interest::READABLE,
      [&]() -> Expected<std::size_t> {
        TypedRequest<OperationKind::RECVMSG> parameters;
        parameters.fd_ = resource->fd();
        parameters.output_message_ = message;
        parameters.flags_ = flags;
        bool connecting = false;
        executed = true;
        const auto value = platform_operations::perform(parameters, connecting);
        if (value < 0)
          return std::unexpected{decode_io_error(static_cast<int>(-value))};
        return static_cast<std::size_t>(value);
      },
      reservation);
  return {executed ? StartDisposition::COMPLETED : StartDisposition::REJECTED, std::move(result)};
}

/** @brief 接纳选择在服务内进行；上层只指定等待或立即领取已就绪连接。 */
class SocketAcceptStart : public ServiceDeadline<SocketAcceptStart> {
  using OperationType = decltype(io::accept(std::declval<ResourcePtr>(), nullptr, nullptr, 0));

 public:
  SocketAcceptStart(
      ResourcePtr resource, sockaddr* address, socklen_t* length, int flags, WaitMode mode) noexcept
      : resource_(std::move(resource)),
        address_(address),
        length_(length),
        flags_(flags),
        mode_(mode) {}

  SocketAcceptStart(SocketAcceptStart&&) noexcept = default;
  SocketAcceptStart(const SocketAcceptStart&) = delete;

  SocketAcceptStart& reservation(void* owner) & noexcept {
    reservation_ = owner;
    return *this;
  }

  SocketAcceptStart&& reservation(void* owner) && noexcept {
    reservation_ = owner;
    return std::move(*this);
  }

  bool await_ready() const noexcept { return false; }

  template <class Promise>
  bool await_suspend(std::coroutine_handle<Promise> continuation) {
    if (auto* operation = std::get_if<1>(&operation_)) {
      if (operation->start_disposition() == StartDisposition::COMPLETED) {
        operation_.template emplace<2>(service_result_t<NativeDescriptor>{
            StartDisposition::COMPLETED, std::unexpected{make_error(EALREADY)}});
        return false;
      }
      operation->reservation(reservation_);
      this->apply_deadline(*operation);
      return operation->await_suspend(continuation);
    }
    if (const auto* immediate = std::get_if<2>(&operation_);
        immediate && immediate->start_disposition() == StartDisposition::COMPLETED) {
      operation_.template emplace<2>(service_result_t<NativeDescriptor>{
          StartDisposition::COMPLETED, std::unexpected{make_error(EALREADY)}});
      return false;
    }
    if (mode_ == WaitMode::NOWAIT) {
      const auto* service = resource_ && resource_->owner_ ? resource_->owner_.get() : nullptr;
      const bool native = service && service->supports_native(OperationKind::ACCEPT);
      if (!native || !service->capabilities().native_accept_nowait_) {
        int error = 0;
        if (!resource_ || resource_->fd() < 0)
          error = EBADF;
        else if (resource_stopped(resource_)
                 || ::faio::detail::current_task_context().stop_token_.stop_requested())
          error = ECANCELED;
        else if (this->deadline_expired())
          error = ETIMEDOUT;
        auto result = error ? service_result_t<NativeDescriptor>{StartDisposition::REJECTED,
                                                                 std::unexpected{make_error(error)}}
                      : native
                          ? service_result_t<NativeDescriptor>{StartDisposition::REJECTED,
                                                               std::unexpected{make_error(EAGAIN)}}
                          : complete_accept_nowait(resource_, address_, length_, reservation_);
        operation_.template emplace<2>(std::move(result));
        return false;
      }
    }
    auto& operation =
        operation_.template emplace<1>(std::move(resource_), address_, length_, flags_);
    if (mode_ == WaitMode::NOWAIT)
      operation.no_wait();
    operation.reservation(reservation_);
    this->apply_deadline(operation);
    return operation.await_suspend(continuation);
  }

  Expected<NativeDescriptor> await_resume() const noexcept {
    if (const auto* operation = std::get_if<1>(&operation_))
      return operation->await_resume();
    if (const auto* rejected = std::get_if<2>(&operation_))
      return rejected->await_resume();
    return std::unexpected{make_error(EINVAL)};
  }

  StartDisposition start_disposition() const noexcept {
    if (const auto* operation = std::get_if<1>(&operation_))
      return operation->start_disposition();
    if (const auto* immediate = std::get_if<2>(&operation_))
      return immediate->start_disposition();
    return StartDisposition::NOT_STARTED;
  }

 private:
  ResourcePtr resource_;
  sockaddr* address_;
  socklen_t* length_;
  int flags_;
  WaitMode mode_;
  void* reservation_{};
  std::variant<std::monostate, OperationType, ImmediateServiceResult<NativeDescriptor>> operation_;
};

/** @brief 数据报服务把非等待语义映射为当前执行器的真实操作。 */
class SocketReceiveMessageStart : public ServiceDeadline<SocketReceiveMessageStart> {
  using OperationType = decltype(io::recvmsg(std::declval<ResourcePtr>(), nullptr, 0));

 public:
  SocketReceiveMessageStart(ResourcePtr resource, msghdr* message, int flags, WaitMode mode)
      : resource_(std::move(resource)), message_(message), flags_(flags), mode_(mode) {}

  SocketReceiveMessageStart(SocketReceiveMessageStart&&) noexcept = default;
  SocketReceiveMessageStart(const SocketReceiveMessageStart&) = delete;

  SocketReceiveMessageStart& reservation(void* owner) & noexcept {
    reservation_ = owner;
    return *this;
  }

  SocketReceiveMessageStart&& reservation(void* owner) && noexcept {
    reservation_ = owner;
    return std::move(*this);
  }

  bool await_ready() const noexcept { return false; }

  template <class Promise>
  bool await_suspend(std::coroutine_handle<Promise> continuation) {
    if (auto* operation = std::get_if<1>(&operation_)) {
      if (operation->start_disposition() == StartDisposition::COMPLETED) {
        operation_.template emplace<2>(service_result_t<std::size_t>{
            StartDisposition::COMPLETED, std::unexpected{make_error(EALREADY)}});
        return false;
      }
      operation->reservation(reservation_);
      this->apply_deadline(*operation);
      return operation->await_suspend(continuation);
    }
    if (const auto* immediate = std::get_if<2>(&operation_);
        immediate && immediate->start_disposition() == StartDisposition::COMPLETED) {
      operation_.template emplace<2>(service_result_t<std::size_t>{
          StartDisposition::COMPLETED, std::unexpected{make_error(EALREADY)}});
      return false;
    }
    const int flags = flags_ | (mode_ == WaitMode::NOWAIT ? MSG_DONTWAIT : 0);
    const auto* service = resource_ && resource_->owner_ ? resource_->owner_.get() : nullptr;
    if (mode_ == WaitMode::NOWAIT
        && (!service || !service->supports_native(OperationKind::RECVMSG))) {
      int error = 0;
      if (!resource_ || resource_->fd() < 0)
        error = EBADF;
      else if (resource_stopped(resource_)
               || ::faio::detail::current_task_context().stop_token_.stop_requested())
        error = ECANCELED;
      else if (this->deadline_expired())
        error = ETIMEDOUT;
      auto result = error
                        ? service_result_t<std::size_t>{StartDisposition::REJECTED,
                                                        std::unexpected{make_error(error)}}
                        : complete_receive_message_nowait(resource_, message_, flags, reservation_);
      operation_.template emplace<2>(std::move(result));
      return false;
    }
    auto& operation = operation_.template emplace<1>(std::move(resource_), message_, flags);
    operation.reservation(reservation_);
    this->apply_deadline(operation);
    return operation.await_suspend(continuation);
  }

  Expected<std::size_t> await_resume() const noexcept {
    if (const auto* operation = std::get_if<1>(&operation_))
      return operation->await_resume();
    if (const auto* immediate = std::get_if<2>(&operation_))
      return immediate->await_resume();
    return std::unexpected{make_error(EINVAL)};
  }

  StartDisposition start_disposition() const noexcept {
    if (const auto* operation = std::get_if<1>(&operation_))
      return operation->start_disposition();
    if (const auto* immediate = std::get_if<2>(&operation_))
      return immediate->start_disposition();
    return StartDisposition::NOT_STARTED;
  }

 private:
  ResourcePtr resource_;
  msghdr* message_;
  int flags_;
  WaitMode mode_;
  void* reservation_{};
  std::variant<std::monostate, OperationType, ImmediateServiceResult<std::size_t>> operation_;
};

/** @brief 流发送的服务节点只构造选择的执行分支，最终释放 payload 后才完成。 */
class SocketZeroCopyStart : public ServiceDeadline<SocketZeroCopyStart> {
  using SendType = decltype(io::send(std::declval<ResourcePtr>(), nullptr, 0, 0));
  using ZeroCopyType = decltype(io::send_zc(std::declval<ResourcePtr>(), nullptr, 0, 0));

 public:
  SocketZeroCopyStart(ResourcePtr resource, std::span<const char> buffer, bool ip_stream, int flags)
      : resource_(std::move(resource)), buffer_(buffer), ip_stream_(ip_stream), flags_(flags) {}

  SocketZeroCopyStart(SocketZeroCopyStart&&) noexcept = default;
  SocketZeroCopyStart(const SocketZeroCopyStart&) = delete;

  bool await_ready() const noexcept { return false; }

  template <class Promise>
  bool await_suspend(std::coroutine_handle<Promise> continuation) {
    if (auto* operation = std::get_if<1>(&operation_)) {
      if (operation->start_disposition() == StartDisposition::COMPLETED)
        return reject_repeated_start();
      this->apply_deadline(*operation);
      return operation->await_suspend(continuation);
    }
    if (auto* operation = std::get_if<2>(&operation_)) {
      if (operation->start_disposition() == StartDisposition::COMPLETED)
        return reject_repeated_start();
      this->apply_deadline(*operation);
      return operation->await_suspend(continuation);
    }
    if (std::holds_alternative<ImmediateServiceResult<std::size_t>>(operation_))
      return false;
    const auto context =
        resource_ && resource_->owner_ ? IoContext{resource_->owner_} : IoContext::current();
    if (ip_stream_ && context && context.capabilities().zero_copy_) {
      auto& operation = operation_.template emplace<2>(
          std::move(resource_), buffer_.data(), buffer_.size(), flags_, 0);
      operation.empty_success();
      this->apply_deadline(operation);
      return operation.await_suspend(continuation);
    }
    auto& operation = operation_.template emplace<1>(
        std::move(resource_), buffer_.data(), buffer_.size(), flags_);
    operation.empty_success();
    this->apply_deadline(operation);
    return operation.await_suspend(continuation);
  }

  Expected<std::size_t> await_resume() const noexcept {
    if (const auto* operation = std::get_if<1>(&operation_))
      return operation->await_resume();
    if (const auto* operation = std::get_if<2>(&operation_))
      return operation->await_resume();
    if (const auto* immediate = std::get_if<3>(&operation_))
      return immediate->await_resume();
    return std::unexpected{make_error(EINVAL)};
  }

  StartDisposition start_disposition() const noexcept {
    if (const auto* operation = std::get_if<1>(&operation_))
      return operation->start_disposition();
    if (const auto* operation = std::get_if<2>(&operation_))
      return operation->start_disposition();
    if (const auto* immediate = std::get_if<3>(&operation_))
      return immediate->start_disposition();
    return StartDisposition::NOT_STARTED;
  }

 private:
  bool reject_repeated_start() {
    operation_.template emplace<3>(service_result_t<std::size_t>{
        StartDisposition::COMPLETED, std::unexpected{make_error(EALREADY)}});
    return false;
  }

  ResourcePtr resource_;
  std::span<const char> buffer_;
  bool ip_stream_;
  int flags_;
  std::variant<std::monostate, SendType, ZeroCopyType, ImmediateServiceResult<std::size_t>>
      operation_;
};

/** @brief 套接字执行门面；所有后端策略在此选择，不返回能力枚举给 net 算法。 */
class SocketService {
 public:
  static auto accept(ResourcePtr resource,
                     sockaddr* address,
                     socklen_t* length,
                     int flags = 0,
                     WaitMode mode = WaitMode::WAIT) noexcept {
    return SocketAcceptStart{std::move(resource), address, length, flags, mode};
  }

  static auto receive_message(ResourcePtr resource,
                              msghdr* message,
                              int flags = 0,
                              WaitMode mode = WaitMode::WAIT) {
    return SocketReceiveMessageStart{std::move(resource), message, flags, mode};
  }

  static auto send_zero_copy(ResourcePtr resource,
                             std::span<const char> buffer,
                             bool ip_stream,
                             int flags) {
    return SocketZeroCopyStart{std::move(resource), buffer, ip_stream, flags};
  }

  /** @brief 同步入口没有异步借用；真实 syscall 错误仍属于 completed。 */
  static service_result_t<NativeDescriptor> try_accept(const ResourcePtr& resource,
                                                       sockaddr* address,
                                                       socklen_t* length,
                                                       void* reservation = nullptr) {
    return complete_accept_nowait(resource, address, length, reservation);
  }

  static service_result_t<std::size_t> try_receive_message(const ResourcePtr& resource,
                                                           msghdr* message,
                                                           int flags,
                                                           void* reservation = nullptr) {
    return complete_receive_message_nowait(resource, message, flags, reservation);
  }
};
}  // namespace faio::io::detail
