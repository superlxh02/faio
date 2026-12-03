/**
 * @file faio/detail/io/core/context_impl.hpp
 * @brief 上下文转发实现。
 */
#pragma once
#include "faio/detail/coroutine/context/thread_context.hpp"
#include "faio/detail/io/core/context.hpp"
#include "faio/detail/io/core/domain.hpp"

namespace faio::io {
inline int IoContext::failure_error() const noexcept {
  return domain_ ? domain_->failure_error() : 0;
}

/** @brief 取得当前线程已安装的上下文；缺少绑定时按接口约定返回空值。 */
inline IoContext IoContext::current() {
  const auto* thread = ::faio::detail::try_current_thread_context();
  auto* domain = thread ? thread->io_.domain_ : nullptr;
  return domain ? IoContext{domain->shared_from_this()} : IoContext{};
}

/** @brief 读取当前组件是否已进入停止状态。 */
inline bool IoContext::stopped() const noexcept {
  return !domain_ || domain_->stopped();
}

/** @brief 取得所属任务或服务的协作停止令牌。 */
inline std::stop_token IoContext::stop_token() const noexcept {
  return domain_ ? domain_->stop_token() : std::stop_token{};
}

/** @brief 返回已初始化后端提供的能力。 */
inline io_capabilities_t IoContext::capabilities() const noexcept {
  return domain_ ? domain_->capabilities() : io_capabilities_t{};
}

/** @brief 读取后端累计的提交、完成和控制事件统计。 */
inline detail::backend_statistics_t IoContext::statistics() const noexcept {
  return domain_ ? domain_->statistics() : detail::backend_statistics_t{};
}

/** @brief 取得文件或通用阻塞执行服务引用，具体服务归属由上下文决定。 */
inline blocking::ServiceRef IoContext::blocking() const noexcept {
  return domain_ ? domain_->blocking() : blocking::ServiceRef{};
}

inline detail::BlockingJobLease IoContext::try_acquire_blocking_job() const noexcept {
  return domain_ ? domain_->try_acquire_blocking_job() : detail::BlockingJobLease{};
}

/** @brief 取得专门执行不可丢弃关闭工作的清理服务引用。 */
inline blocking::ServiceRef IoContext::cleanup() const noexcept {
  return domain_ ? domain_->cleanup() : blocking::ServiceRef{};
}

/** @brief 取得隔离地址解析阻塞调用的执行服务引用。 */
inline blocking::ServiceRef IoContext::resolver() const noexcept {
  return domain_ ? domain_->resolver() : blocking::ServiceRef{};
}

/** @brief 从运行时放置服务选择 IO 域，未配置放置服务时沿用当前域。 */
inline IoContext IoContext::balanced_context() const noexcept {
  return domain_ ? domain_->balanced_context() : IoContext{};
}

/** @brief 持久保存必须执行的清理工作，服务饱和时由后续驱动重试。 */
inline void IoContext::defer_cleanup(::faio::MoveOnlyFunction<void()> cleanup) const noexcept {
  if (domain_)
    domain_->defer_cleanup(std::move(cleanup));
  else
    cleanup();
}

/** @brief 登记持有自身状态的停机清理回调，使服务关闭时仍能归还长期资源。 */
inline std::uint64_t IoContext::register_shutdown_cleanup(
    ::faio::MoveOnlyFunction<void()> cleanup) const {
  return domain_ ? domain_->register_shutdown_cleanup(std::move(cleanup)) : 0;
}

/** @brief 资源关闭方通过撤销身份确认停机责任已移交。 */
inline void IoContext::register_owned_shutdown_cleanup(
    std::uint64_t& registration, ::faio::MoveOnlyFunction<void()> cleanup) const {
  if (domain_)
    domain_->register_owned_shutdown_cleanup(registration, std::move(cleanup));
  else {
    registration = 0;
    cleanup();
  }
}

/** @brief 撤销已经由正常关闭路径接管的停机清理责任。 */
inline void IoContext::unregister_shutdown_cleanup(std::uint64_t token) const noexcept {
  if (domain_)
    domain_->unregister_shutdown_cleanup(token);
}

}  // namespace faio::io
