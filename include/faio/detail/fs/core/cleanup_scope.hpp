/**
 * @file faio/detail/fs/core/cleanup_scope.hpp
 * @brief 文件资源创建和组合操作的停机排空租约。
 */
#pragma once
#include "faio/detail/io/core/services.hpp"
#include <utility>

namespace faio::fs::detail {
/** @brief 停机等待作用域退出，退出前应移交已取得资源的关闭责任。 */
class CleanupScope {
 public:
  /** @brief 仅在服务尚未停机时接纳作用域。 */
  explicit CleanupScope(io::IoContext context) noexcept
      : context_(std::move(context)), retained_(io::detail::try_retain_cleanup_wait(context_)) {}

  /** @brief 在后声明的资源状态析构后归还排空租约。 */
  ~CleanupScope() {
    if (retained_)
      io::detail::release_cleanup_wait(context_);
  }

  /** @brief 禁止复制排空责任。 */
  CleanupScope(const CleanupScope&) = delete;
  /** @brief 禁止复制赋值。 */
  CleanupScope& operator=(const CleanupScope&) = delete;

  /** @brief 返回当前作用域是否已被服务接纳。 */
  explicit operator bool() const noexcept { return retained_; }

 private:
  io::IoContext context_; /**< 保留固定服务归属，退出时不读取线程绑定。 */
  bool retained_;         /**< 与服务停机入口同步取得的排空责任。 */
};
}  // namespace faio::fs::detail
