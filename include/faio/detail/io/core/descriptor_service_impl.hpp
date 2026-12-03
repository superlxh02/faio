/**
 * @file faio/detail/io/core/descriptor_service_impl.hpp
 * @brief descriptor 操作通过所属域的资源登记与完成入口推进。
 */
#pragma once
#include "faio/detail/io/core/descriptor_service.hpp"
#include "faio/detail/io/core/domain_impl.hpp"

namespace faio::io::detail {
inline void DescriptorService::observe(OperationState& operation, std::uint32_t mask) noexcept {
  const auto& resource = operation.resource_;
  if (!mask || mask > 3 || !resource) {
    owner_->finish(operation, -EINVAL);
    return;
  }
  if (const int error = owner_->ensure_registration(*resource); error) {
    owner_->finish(operation, error);
    return;
  }
  if (resource->readiness() & (mask | ERROR_BIT))
    owner_->finish(operation, resource->readiness());
}

inline void DescriptorService::cancel_active(OperationState& operation, unsigned flags) noexcept {
  if (flags & ~3u) {
    owner_->finish(operation, -ENOTSUP);
    return;
  }
  if (const auto& resource = operation.resource_) {
    auto* entry = resource->active_head_;
    while (entry) {
      auto* next = entry->resource_next_;
      if (entry != &operation && !entry->terminal() && !entry->dispatch_->close_
          && !entry->uncancellable()) {
        entry->record_cancellation(ECANCELED);
        owner_->cancel_operation(*entry);
      }
      entry = next;
    }
  }
  owner_->finish(operation, 0);
}

inline void DescriptorService::perform(OperationState& operation) noexcept {
  const auto& resource = operation.resource_;
  const auto result = operation.dispatch_->perform_(operation);
  if (result == -EAGAIN || result == -EWOULDBLOCK || result == -EINPROGRESS
      || result == -EALREADY) {
    if (!operation.dispatch_->may_wait_(operation.request_)) {
      if (resource)
        resource->clear_readiness(operation.dispatch_->direction_);
      owner_->finish(operation, result);
      return;
    }
    if (!resource) {
      owner_->finish(operation, result);
      return;
    }
    resource->clear_readiness(operation.dispatch_->direction_);
    if (const int error = owner_->ensure_registration(*resource); error)
      owner_->finish(operation, error);
    return;
  }
  owner_->finish(operation, result);
}

inline void DescriptorService::begin_close(OperationState& operation) noexcept {
  auto& resource = *operation.resource_;
  resource.owns_handle_ = true;
  owner_->begin_close(resource, &operation);
}

inline void DescriptorService::finish_close(OperationState& operation,
                                            std::int64_t result) noexcept {
  if (const auto& resource = operation.resource_) {
    resource->close_pending_ = false;
    owner_->finish_close_waiters(*resource, result < 0 ? static_cast<int>(-result) : 0);
  }
}
}  // namespace faio::io::detail
