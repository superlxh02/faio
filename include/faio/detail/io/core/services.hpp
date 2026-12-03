/**
 * @file faio/detail/io/core/services.hpp
 * @brief 上层使用的资源执行与生命周期入口。
 */
#pragma once
#include "faio/detail/io/core/resource_impl.hpp"

namespace faio::io::detail {
/** @brief 弱引用服务身份，空闲控制对象不延长运行时寿命。 */
class WeakIoContext {
 public:
  /** @brief 构造不关联服务的弱租约。 */
  WeakIoContext() noexcept = default;

  /** @brief 保存服务身份，保留弱引用语义。 */
  explicit WeakIoContext(const IoContext& context) noexcept
      : owner_(::faio::io::detail::context_domain(context)) {}

  /** @brief 在访问期间取得服务强租约，失效时返回空上下文。 */
  IoContext lock() const noexcept { return IoContext{owner_.lock()}; }

 private:
  std::weak_ptr<IoDomain> owner_; /**< 不阻止服务释放的身份关联。 */
};

/** @brief 检查资源所属服务是否已经停止。 */
inline bool resource_stopped(const ResourcePtr& resource) noexcept {
  return resource && resource->owner_ && resource->owner_->stopped();
}

/** @brief 将管道交给通用描述符服务接管。 */
inline ResourcePtr adopt_pipe(const IoContext& context, NativeDescriptor descriptor) {
#if defined(_WIN32)
  return ::faio::io::detail::context_domain(context)->adopt_pipe(descriptor);
#else
  (void)unix_operations::prepare_borrowed_descriptor(descriptor);
  return ::faio::io::detail::context_domain(context)->adopt(descriptor, true, false);
#endif
}

/** @brief 请求资源关闭，接纳后的排空由所属服务完成。 */
inline void request_resource_close(const ResourcePtr& resource) noexcept {
  if (resource && resource->owner_)
    resource->owner_->request_close(resource);
}

/** @brief 创建任务在停机开始前原子取得外层清理责任。 */
inline bool try_retain_cleanup_wait(const IoContext& context) noexcept {
  return context && ::faio::io::detail::context_domain(context)->try_retain_cleanup_wait();
}

/** @brief 将外部文件清理计入服务停机等待范围。 */
inline void retain_cleanup_wait(const IoContext& context) noexcept {
  ::faio::io::detail::context_domain(context)->retain_cleanup_wait();
}

/** @brief 归还已经完成的外部文件清理责任。 */
inline void release_cleanup_wait(const IoContext& context) noexcept {
  ::faio::io::detail::context_domain(context)->release_cleanup_wait();
}

/** @brief 撤销已经交出原生句柄的后端关联。 */
inline void forget_native_handle(const IoContext& context,
                                 NativeDescriptor descriptor,
                                 NativeHandleKind kind) noexcept {
#if defined(_WIN32)
  if (context)
    ::faio::io::detail::context_domain(context)->forget_native_handle(descriptor, kind);
#else
  (void)context;
  (void)descriptor;
  (void)kind;
#endif
}

/** @brief 导出 socket 时保留 Windows 完成端口关联，其他路径按调用方移交。 */
template <class F>
auto detach_socket_resource(const ResourcePtr& resource, F&& fallback) {
#if defined(_WIN32)
  if (resource && resource->owner_)
    return resource->owner_->detach(*resource, true);
#else
  (void)resource;
#endif
  return std::forward<F>(fallback)();
}

/** @brief 在创建文件句柄前预留关闭节点与所需执行通道。 */
inline OperationOwner reserve_file_close(const IoContext& context, NativeHandleKind kind) {
  if (!context)
    throw std::system_error(ECANCELED, std::generic_category());
  return ::faio::io::detail::context_domain(context)->reserve_file_close(kind);
}

/** @brief 文件状态移交预留节点和句柄，关闭结果使用统一原生错误编码。 */
inline void submit_reserved_file_close(
    const IoContext& context,
    OperationOwner record,
    NativeDescriptor descriptor,
    ::faio::MoveOnlyFunction<void(int)> completion = {}) noexcept {
  if (!context)
    std::terminate();
  ::faio::io::detail::context_domain(context)->submit_reserved_file_close(
      std::move(record), descriptor, std::move(completion));
}

/** @brief 在目录产生前预留清理工作。 */
inline OperationOwner reserve_cleanup_work(const IoContext& context) {
  if (!context)
    throw std::system_error(ECANCELED, std::generic_category());
  return ::faio::io::detail::context_domain(context)->reserve_cleanup_work();
}

/** @brief 预留工作接管目录清理动作，不重新申请任务存储。 */
inline void submit_reserved_cleanup(const IoContext& context,
                                    OperationOwner record,
                                    ::faio::MoveOnlyFunction<void()> action) noexcept {
  if (!context)
    std::terminate();
  ::faio::io::detail::context_domain(context)->submit_reserved_cleanup(std::move(record),
                                                                       std::move(action));
}

}  // namespace faio::io::detail
