/**
 * @file faio/detail/io/core/fwd.hpp
 * @brief 共享状态前置声明。
 */
#pragma once
#include <memory>
#include <exception>

namespace faio::io::detail {
/** @brief I/O 资源与操作的归属域。 */
class IoDomain;
/** @brief I/O 资源放置组。 */
class IoPlacementGroup;
/** @brief 原生 I/O 资源的共享状态。 */
class ResourceState;
/** @brief I/O 操作的提交与完成状态。 */
class OperationState;

/** @brief 不要求前置声明处完整类型的具体节点释放器。 */
class operation_deleter {
 public:
  operation_deleter() = default;

  template <class T>
  operation_deleter(std::default_delete<T>) noexcept
      : destroy_([](OperationState* operation) noexcept { delete static_cast<T*>(operation); }) {}

  void operator()(OperationState* operation) const noexcept {
    if (operation) {
      if (!destroy_)
        std::terminate();
      destroy_(operation);
    }
  }

  void (*destroy_)(OperationState*) noexcept {};
};

using OperationOwner = std::unique_ptr<OperationState, operation_deleter>;
using ResourcePtr = std::shared_ptr<ResourceState>;
}  // namespace faio::io::detail
