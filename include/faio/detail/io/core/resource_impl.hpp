/**
 * @file faio/detail/io/core/resource_impl.hpp
 * @brief 资源释放实现。
 */
#pragma once
#include "faio/detail/io/core/domain.hpp"
#include "faio/detail/io/platform/native_operations.hpp"

namespace faio::io::detail {
/** @brief 按轮转策略选择可接纳资源的 IO 域。 */
inline std::shared_ptr<IoDomain> IoPlacementGroup::select() noexcept {
  std::size_t first;
  {
    std::lock_guard lock(mutex_);
    if (domains_.empty())
      return {};
    first = next_++ % domains_.size();
  }
  for (std::size_t inspected = 0; inspected < domains_.size(); ++inspected) {
    std::shared_ptr<IoDomain> domain;
    {
      std::lock_guard lock(mutex_);
      domain = domains_[(first + inspected) % domains_.size()].lock();
    }
    if (domain && !domain->stopped())
      return domain;
  }
  return {};
}

/** @brief 按已登记原生句柄查找资源，不创建新的资源身份。 */
inline ResourcePtr IoPlacementGroup::find_resource(NativeDescriptor fd,
                                                   const IoDomain* skipped) noexcept {
  for (std::size_t index = 0; index < domains_.size(); ++index) {
    std::shared_ptr<IoDomain> domain;
    {
      std::lock_guard lock(mutex_);
      domain = domains_[index].lock();
    }
    if (!domain || domain.get() == skipped)
      continue;
    if (auto resource = domain->find_registered_resource(fd))
      return resource;
  }
  return {};
}

/** @brief 销毁原生 I/O 资源的共享状态。 */
inline ResourceState::~ResourceState() {
  if (owner_)
    owner_->release_resource(*this);
  else if (owns_handle_)
    native_operations::close_unbound_resource(*this);
}

/** @brief 请求写半关闭，等待当前写入及组合写预留解除后再发出关闭动作。 */
inline void ResourceState::request_shutdown_write() noexcept {
  if (owner_)
    owner_->request_shutdown_write(*this);
}

/** @brief 接管原生资源的关闭责任。 */
inline ResourcePtr adopt_resource(const IoContext& context,
                                  NativeDescriptor fd,
                                  bool owns = true,
                                  bool regular = false) {
  if (context)
    return ::faio::io::detail::context_domain(context)->adopt(fd, owns, regular);
  auto resource = std::make_shared<ResourceState>(regular);
  resource->handle_ = fd;
  resource->owns_handle_ = owns;
  native_operations::initialize_resource_kind(*resource, regular);
  return resource;
}

/** @brief 为本次请求保存共享资源租约，保持句柄身份及所属 I/O 域不变。 */
template <class F>
auto with_resource(const ResourcePtr& resource,
                   Interest interest,
                   F&& function,
                   void* reservation = nullptr) -> std::invoke_result_t<F> {
  using ResultType = std::invoke_result_t<F>;
  if (!resource)
    return ResultType{std::unexpected{make_error(EBADF)}};
  if (resource->owner_)
    return resource->owner_->with_resource(
        resource, interest, std::forward<F>(function), reservation);
  if (resource->fd() < 0)
    return ResultType{std::unexpected{make_error(EBADF)}};
  return std::invoke(std::forward<F>(function));
}

}  // namespace faio::io::detail
