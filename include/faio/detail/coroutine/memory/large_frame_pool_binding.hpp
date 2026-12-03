/**
 * @file large_frame_pool_binding.hpp
 * @brief 驱动期间借用具体的大帧服务，不改变服务的生命周期。
 */
#ifndef FAIO_DETAIL_COROUTINE_MEMORY_LARGE_FRAME_POOL_BINDING_HPP
#define FAIO_DETAIL_COROUTINE_MEMORY_LARGE_FRAME_POOL_BINDING_HPP

#include "faio/detail/coroutine/context/thread_context.hpp"
#include "faio/detail/coroutine/memory/large_frame_pool.hpp"

namespace faio::detail {
/**  @brief 即使为 nullptr 也显式安装，防止嵌套且禁用页池的运行时误用外层服务。 */
class LargeFramePoolBinding {
 public:
  /** @brief 保存外层页池绑定，并安装指定页池。 */
  explicit LargeFramePoolBinding(LargeFramePool* pool) noexcept
      : previous_(current_thread_context().frames_.large_pool_) {
    current_thread_context().frames_.large_pool_ = pool;
  }

  /** @brief 禁止复制页池绑定守卫。 */
  LargeFramePoolBinding(const LargeFramePoolBinding&) = delete;
  /** @brief 禁止复制赋值。 */
  LargeFramePoolBinding& operator=(const LargeFramePoolBinding&) = delete;

  /** @brief 退出作用域时恢复外层页池绑定。 */
  ~LargeFramePoolBinding() {
    if (auto* context = try_current_thread_context())
      context->frames_.large_pool_ = previous_;
  }

 private:
  LargeFramePool* previous_;
};
}  // namespace faio::detail
#endif
