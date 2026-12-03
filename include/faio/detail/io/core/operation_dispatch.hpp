/**
 * @file faio/detail/io/core/operation_dispatch.hpp
 * @brief 具体参数的系统调用、校验与结果属性。
 */
#pragma once
#include "faio/detail/io/core/operation_state.hpp"
#include "faio/detail/io/core/descriptor_service.hpp"
#if defined(_WIN32)
#include "faio/detail/io/platform/windows/request_operations.hpp"
#else
#include "faio/detail/io/platform/unix/request_operations.hpp"
#endif

namespace faio::io::detail {
#if defined(_WIN32)
namespace platform_operations = windows_operations;
#else
namespace platform_operations = unix_operations;
#endif
/** @brief 为具体操作建立仅包含执行入口的静态表。 */
template <class Request>
const operation_dispatch_t& dispatch_for() noexcept {
  constexpr auto kind = Request::kind;
  static const operation_dispatch_t table{
      [](OperationState& operation) noexcept -> std::int64_t {
        auto& request = static_cast<Request&>(operation.request_);
        if (empty_stream_request(request, operation.empty_success()))
          return request.fd_ >= 0 ? 0 : -EBADF;
        if constexpr (kind == OperationKind::SENDMSG)
          request.message_.msg_iov = request.vectors_.data();
        if constexpr (kind == OperationKind::CLOSE) {
          if (auto* action = operation.cleanup_action(); action && *action) {
            (*action)();
            return 0;
          }
          bool connecting = false;
          return platform_operations::perform(request, connecting, operation.resource_.get());
        } else if constexpr (kind == OperationKind::CONNECT)
          return platform_operations::perform(
              request,
              static_cast<TypedOperation<Request>&>(operation).connecting(),
              operation.resource_.get());
        else {
          bool connecting = false;
          return platform_operations::perform(request, connecting, operation.resource_.get());
        }
      },
      [](const request_base_t& base) noexcept -> int {
        const auto& request = static_cast<const Request&>(base);
        if constexpr (kind == OperationKind::READY)
          return request.argument_ > 0 && request.argument_ <= 3 ? 0 : EINVAL;
        if constexpr (kind == OperationKind::RECVMSG) {
          if (!request.output_message_)
            return EFAULT;
          if constexpr (std::signed_integral<decltype(request.output_message_->msg_iovlen)>)
            if (request.output_message_->msg_iovlen < 0)
              return EINVAL;
          if (static_cast<std::size_t>(request.output_message_->msg_iovlen) > native_iov_limit)
            return EINVAL;
          if (request.output_message_->msg_iovlen && !request.output_message_->msg_iov)
            return EFAULT;
        }
        return 0;
      },
      [](const OperationState& operation) noexcept {
        return empty_stream_request(static_cast<const Request&>(operation.request_),
                                    operation.empty_success());
      },
      [](const OperationState& operation) noexcept {
        const auto& request = static_cast<const Request&>(operation.request_);
        if constexpr (kind == OperationKind::CLOSE)
          if (operation.has_cleanup_action())
            return false;
        if constexpr (kind == OperationKind::GETSOCKOPT)
          if (request.argument_ != SOL_SOCKET)
            return false;
        if constexpr (kind == OperationKind::GETSOCKOPT || kind == OperationKind::SETSOCKOPT
                      || kind == OperationKind::SOCKET_INQ || kind == OperationKind::SOCKET_OUTQ) {
          const auto family =
              operation.resource_ ? operation.resource_->socket_family() : AF_UNSPEC;
          return family == AF_INET || family == AF_INET6;
        }
        return true;
      },
      [](const request_base_t& base) noexcept {
        if constexpr (kind == OperationKind::ACCEPT)
          if (static_cast<const Request&>(base).no_wait_)
            return OperationKind::ACCEPT_NOWAIT;
        return kind;
      },
      [](const OperationState& operation) noexcept {
        const auto& resource = operation.resource_;
        return resource && resource->registered_
               && operation.observed_would_block(resource->readiness_generation())
               && !(resource->readiness() & (direction_of(kind) | ERROR_BIT));
      },
      [](const request_base_t& base) noexcept {
        const auto& request = static_cast<const Request&>(base);
        if constexpr (kind == OperationKind::ACCEPT)
          return !request.no_wait_;
        else if constexpr (kind == OperationKind::ACCEPT_NOWAIT)
          return false;
        else if constexpr (kind == OperationKind::RECV || kind == OperationKind::SEND
                           || kind == OperationKind::RECVFROM || kind == OperationKind::SENDTO
                           || kind == OperationKind::RECVMSG || kind == OperationKind::SENDMSG)
          return !(request.flags_ & MSG_DONTWAIT);
        else
          return true;
      },
      [](OperationState& operation) noexcept -> OperationOwner* {
        return operation.result_cleanup();
      },
      [](OperationState& operation) noexcept -> blocking::Service::reserved_work_t* {
        return operation.cleanup_work();
      },
      [](OperationState& operation, const std::shared_ptr<blocking::Service>& service) {
        operation.prepare_cleanup(service);
      },
      [](OperationState& operation,
         std::int64_t result,
         int cancellation_reason) noexcept -> OperationOwner {
        auto& typed = static_cast<TypedOperation<Request>&>(operation);
        auto& request = static_cast<Request&>(operation.request_);
        OperationOwner cleanup;
        if constexpr (OperationResultTraits<kind>::produces_handle) {
          if (cancellation_reason && result >= 0) {
            auto* reserved = operation.result_cleanup();
            if (!reserved || !*reserved)
              std::terminate();
            cleanup = std::move(*reserved);
            cleanup->request_.fd_ = static_cast<NativeDescriptor>(result);
          }
        }
        typed.store_result(OperationResultTraits<kind>::decode(
            request, result, cancellation_reason, operation.resource_.get()));
        return cleanup;
      },
      [](const OperationState& operation) noexcept -> int {
        const auto& result =
            static_cast<const TypedOperation<Request>&>(operation).completion_result();
        return result ? 0 : result.error().value();
      },
      [](OperationState& operation, std::int64_t result) noexcept -> std::int64_t {
        if constexpr (kind == OperationKind::READY) {
          if (result >= 0 && operation.resource_) {
            const auto flags = platform_operations::readiness_flags(result);
            operation.resource_->advance_readiness_generation();
            operation.resource_->add_readiness(flags);
            return flags;
          }
        }
        return result;
      },
      [](OperationState& operation, DescriptorService& service) noexcept {
        if constexpr (kind == OperationKind::READY)
          service.observe(
              operation,
              static_cast<std::uint32_t>(static_cast<Request&>(operation.request_).argument_));
        else if constexpr (kind == OperationKind::CANCEL)
          service.cancel_active(
              operation, static_cast<unsigned>(static_cast<Request&>(operation.request_).flags_));
        else
          service.perform(operation);
      },
      [](OperationState& operation, DescriptorService& service) noexcept -> bool {
        if constexpr (kind == OperationKind::CLOSE) {
          if (operation.resource_) {
            service.begin_close(operation);
            return true;
          }
        }
        return false;
      },
      [](OperationState& operation, DescriptorService& service, std::int64_t result) noexcept {
        if constexpr (kind == OperationKind::CLOSE)
          service.finish_close(operation, result);
      },
      [](OperationState& operation, ResourceState& resource) noexcept {
        if constexpr (kind == OperationKind::READY) {
          if (resource.descriptor_state()) {
            operation.set_observer_next(resource.observers());
            resource.set_observers(&operation);
          }
        }
      },
      [](OperationState& operation, ResourceState& resource) noexcept {
        if constexpr (kind == OperationKind::READY) {
          OperationState* previous = nullptr;
          auto* observer = resource.observers();
          while (observer && observer != &operation) {
            previous = observer;
            observer = observer->observer_next();
          }
          if (observer) {
            if (previous)
              previous->set_observer_next(observer->observer_next());
            else
              resource.set_observers(observer->observer_next());
          }
          operation.reset_observer();
        }
      },
      [](const OperationState& operation) noexcept {
        if constexpr (kind == OperationKind::OPEN || kind == OperationKind::OPEN2
                      || kind == OperationKind::FSYNC || kind == OperationKind::CLOSE)
          return true;
        else if constexpr (kind == OperationKind::READ || kind == OperationKind::WRITE
                           || kind == OperationKind::READV || kind == OperationKind::WRITEV)
#if defined(_WIN32)
          return operation.request_.native_kind_ == NativeHandleKind::WINDOWS_HANDLE;
#else
          return operation.resource_ && operation.resource_->regular_file_;
#endif
        else
          return false;
      },
      direction_of(kind),
      kind == OperationKind::CLOSE,
      kind == OperationKind::OPEN || kind == OperationKind::OPEN2 || kind == OperationKind::SOCKET};
  return table;
}
}  // namespace faio::io::detail
