/**
 * @file faio/detail/io/core/driver_ref.hpp
 * @brief 驱动器借用引用。
 */
#pragma once
#include "faio/detail/io/core/domain.hpp"
#include <memory>

namespace faio::io {
/**  @brief 驱动器借用引用；不暴露 epoll/kqueue 或任何网络操作细节。 */
template <class Derived>
class IoDriverApi {
 public:
  /** @brief 返回永久驱动故障首因，空引用或无故障返回零。 */
  int failure_error(this const Derived& self) noexcept {
    auto* domain = self.native_handle();
    return domain ? domain->failure_error() : 0;
  }

  /** @brief 在给定预算内推进后端、截止时间与完成发布。 */
  drive_result_t drive(this const Derived& self, drive_budget_t budget = {}) noexcept {
    auto* domain = self.native_handle();
    return domain ? domain->drive(budget) : drive_result_t{0, false, false, ECANCELED};
  }

  /** @brief 等待可唤醒的底层事件后推进本域 IO 与定时任务。 */
  drive_result_t wait_and_drive(this const Derived& self,
                                std::optional<int> timeout = {},
                                drive_budget_t budget = {}) noexcept {
    auto* domain = self.native_handle();
    return domain ? domain->drive(budget, timeout) : drive_result_t{0, false, false, ECANCELED};
  }

  /** @brief 通过独立控制通知唤醒底层等待，处理已发布的工作。 */
  void wake(this const Derived& self) noexcept {
    if (auto* domain = self.native_handle())
      domain->wake();
  }

  /** @brief 检查执行、内核引用和完成责任是否均已归还。 */
  bool quiescent(this const Derived& self) noexcept {
    auto* domain = self.native_handle();
    return !domain || domain->quiescent();
  }
};

/** @brief 借用具体 Domain；通过模板和显式对象参数静态选择所有驱动操作。 */
template <class Domain>
class BasicIoDriverRef : public IoDriverApi<BasicIoDriverRef<Domain>> {
 public:
  using DomainType = Domain;
  /** @brief 构造静态 I/O 驱动引用。 */
  BasicIoDriverRef() = default;

  /** @brief 构造静态 I/O 驱动引用。 */
  explicit BasicIoDriverRef(Domain& domain) noexcept : domain_(std::addressof(domain)) {}

  /** @brief 判断是否持有有效状态。 */
  explicit operator bool() const noexcept { return domain_ != nullptr; }

  /** @brief 借用底层 I/O 域。 */
  Domain* native_handle() const noexcept { return domain_; }

 private:
  Domain* domain_{}; /**< 宿主引擎须在借用会话期间保持有效。 */
};

using IoDriverRef = BasicIoDriverRef<detail::IoDomain>;
}  // namespace faio::io
