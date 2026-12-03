/**
 * @file frame_cache_binding.hpp
 * @brief 驱动期间借用已有帧缓存的守卫，不改变缓存对象的生命周期。
 */
#ifndef FAIO_DETAIL_COROUTINE_MEMORY_FRAME_CACHE_BINDING_HPP
#define FAIO_DETAIL_COROUTINE_MEMORY_FRAME_CACHE_BINDING_HPP

#include "faio/detail/coroutine/context/thread_context.hpp"
#include "faio/detail/coroutine/memory/frame_allocator.hpp"

namespace faio::detail {
/**  @brief 串行驱动期间安装缓存；退出时先发布剩余批次，再恢复外层 TLS，不清理本地空闲块。 */
class CoroutineFrameCacheBinding {
 public:
  /** @brief 保存外层缓存绑定，并安装指定缓存。 */
  explicit CoroutineFrameCacheBinding(CoroutineFrameCache& cache) noexcept
      : cache_(cache), previous_(current_thread_context().frames_.cache_) {
    current_thread_context().frames_.cache_ = &cache_;
  }

  /** @brief 禁止复制缓存绑定守卫。 */
  CoroutineFrameCacheBinding(const CoroutineFrameCacheBinding&) = delete;
  /** @brief 禁止复制赋值。 */
  CoroutineFrameCacheBinding& operator=(const CoroutineFrameCacheBinding&) = delete;

  /** @brief 发布剩余批次后恢复外层缓存绑定。 */
  ~CoroutineFrameCacheBinding() {
    cache_.flush();
    if (auto* context = try_current_thread_context())
      context->frames_.cache_ = previous_;
  }

 private:
  CoroutineFrameCache& cache_;
  CoroutineFrameCache* previous_;
};
}  // namespace faio::detail
#endif
