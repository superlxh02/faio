/**
 * @file faio/detail/io/core/descriptor_service.hpp
 * @brief 具体 descriptor 操作的就绪重试、观察和取消执行。
 */
#pragma once
#include "faio/detail/io/core/operation_state.hpp"

namespace faio::io::detail {
/** @brief 执行 descriptor 语义，资源和身份管理由所属域提供。 */
class DescriptorService {
 public:
  explicit DescriptorService(IoDomain& owner) noexcept : owner_(&owner) {}

  void observe(OperationState& operation, std::uint32_t mask) noexcept;
  void cancel_active(OperationState& operation, unsigned flags) noexcept;
  void perform(OperationState& operation) noexcept;
  void begin_close(OperationState& operation) noexcept;
  void finish_close(OperationState& operation, std::int64_t result) noexcept;

 private:
  IoDomain* owner_;
};
}  // namespace faio::io::detail
