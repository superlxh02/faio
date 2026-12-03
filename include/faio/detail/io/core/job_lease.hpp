/**
 * @file faio/detail/io/core/job_lease.hpp
 * @brief 阻塞工作闭包持有的域执行期票据。
 */
#pragma once
#include "faio/detail/io/core/fwd.hpp"
#include <memory>
#include <utility>

namespace faio::io::detail {
class CallbackReturnState;

/** @brief 独立工作归还全部捕获后，才允许所属域完成静止等待。 */
class BlockingJobLease {
 public:
  BlockingJobLease() = default;
  BlockingJobLease(const BlockingJobLease&) = delete;
  BlockingJobLease& operator=(const BlockingJobLease&) = delete;
  BlockingJobLease(BlockingJobLease&&) noexcept = default;
  BlockingJobLease& operator=(BlockingJobLease&&) = delete;
  ~BlockingJobLease();

  explicit operator bool() const noexcept { return !!returns_; }

 private:
  friend class IoDomain;

  BlockingJobLease(std::shared_ptr<IoDomain> owner,
                   std::shared_ptr<CallbackReturnState> returns) noexcept
      : owner_(std::move(owner)), returns_(std::move(returns)) {}

  std::shared_ptr<IoDomain> owner_;
  std::shared_ptr<CallbackReturnState> returns_;
};
}  // namespace faio::io::detail
