/**
 * @file faio/detail/io/core/context.hpp
 * @brief 上下文与服务入口。
 */
#pragma once
#include "faio/detail/blocking/service.hpp"
#include "faio/detail/common/move_only_function.hpp"
#include <utility>
#include "faio/detail/io/protocol/backend.hpp"
#include "faio/detail/io/core/fwd.hpp"
#include "faio/detail/io/core/job_lease.hpp"
#include "faio/detail/io/core/types.hpp"
#include "faio/detail/io/core/capabilities.hpp"
#include <memory>
#include <stop_token>

namespace faio::io {
class IoContext;

namespace detail {
/** @brief 内部服务实现取得上下文持有的域租约。 */
const std::shared_ptr<IoDomain>& context_domain(const IoContext& context) noexcept;
}  // namespace detail

/** @brief 可复制的 IO 服务租约；存活不等于 runtime 仍接受新请求。 */
class IoContext {
 public:
  /** @brief 构造 I/O 上下文租约。 */
  IoContext() noexcept = default;

  /** @brief 构造 I/O 上下文租约。 */
  explicit IoContext(std::shared_ptr<detail::IoDomain> domain) noexcept
      : domain_(std::move(domain)) {}

  /** @brief 取得当前线程绑定的 I/O 上下文。 */
  static IoContext current();

  /** @brief 判断是否持有有效的 I/O 域租约。 */
  bool valid() const noexcept { return !!domain_; }

  /** @brief 判断是否持有有效状态。 */
  explicit operator bool() const noexcept { return valid(); }

  /** @brief 判断停止请求是否已经生效。 */
  bool stopped() const noexcept;

  /** @brief 已报告的永久驱动故障首因；零表示尚无永久故障。 */
  int failure_error() const noexcept;

  /** @brief 取得协作停止令牌。 */
  std::stop_token stop_token() const noexcept;

  /** @brief 取得已经初始化后端的能力快照。 */
  io_capabilities_t capabilities() const noexcept;

  /** @brief 读取累计运行统计。 */
  detail::backend_statistics_t statistics() const noexcept;

  /** @brief 取得阻塞任务执行服务。 */
  blocking::ServiceRef blocking() const noexcept;

  /** @brief 在停止栅栏内预留阻塞工作执行期，由独立工作闭包持有至捕获归还。 */
  detail::BlockingJobLease try_acquire_blocking_job() const noexcept;

  /** @brief 取得专门执行关闭任务的清理服务。 */
  blocking::ServiceRef cleanup() const noexcept;

  /** @brief 取得域名解析服务。 */
  blocking::ServiceRef resolver() const noexcept;

  /**
   * @brief 为尚未注册的新连接选择同一运行时的目标分片，保留现有资源的归属。
   * @details 独立引擎未共享 placement 服务时返回自身；全部分片停止时返回空上下文。
   */
  IoContext balanced_context() const noexcept;

  /** @brief 清理使用独立预留通道；普通任务队列满时，也不会在 worker 上执行 close。 */
  void defer_cleanup(::faio::MoveOnlyFunction<void()> cleanup) const noexcept;

  /** @brief 注册停机清理；控制面调用，回调不应阻塞驱动线程。 */
  std::uint64_t register_shutdown_cleanup(::faio::MoveOnlyFunction<void()> cleanup) const;

  /** @brief 在同一准入锁内发布资源关闭回调及其确认身份。 */
  void register_owned_shutdown_cleanup(std::uint64_t& registration,
                                       ::faio::MoveOnlyFunction<void()> cleanup) const;

  /** @brief 撤销运行时关闭清理登记。 */
  void unregister_shutdown_cleanup(std::uint64_t token) const noexcept;

  /** @brief 比较两个对象的值。 */
  friend bool operator==(const IoContext&, const IoContext&) = default;

 private:
  friend const std::shared_ptr<detail::IoDomain>& detail::context_domain(const IoContext&) noexcept;

  std::shared_ptr<detail::IoDomain>
      domain_; /**< 共享持有所属 I/O 域，使其在取消回调和完成发布期间保持有效。 */
};

namespace detail {
inline const std::shared_ptr<IoDomain>& context_domain(const IoContext& context) noexcept {
  return context.domain_;
}
}  // namespace detail

/** @brief 取得该对象关联的 I/O 上下文租约。 */
inline IoContext current_context() {
  return IoContext::current();
}
}  // namespace faio::io
