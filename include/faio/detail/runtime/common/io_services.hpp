/**
 * @file faio/detail/runtime/common/io_services.hpp
 * @brief 运行时共享 IO 辅助服务。
 */
#pragma once
#include "faio/detail/io/core/config.hpp"
#include "faio/detail/io/core/placement.hpp"
#include "faio/detail/runtime/common/config.hpp"
#include <algorithm>
#include <cstddef>
#include <memory>

namespace faio::runtime::detail {
/**
 * @brief 运行时创建相互隔离的服务；readiness 后端预先启动辅助线程，native 后端仅在实际回退时启动。
 */
inline io::engine_config_t make_io_services(const runtime_config_t& config) {
  io::engine_config_t services;
#if defined(__linux__)
  services.requested_backend_ = config.requested_io_backend_;
#endif
  services.native_queue_entries_ =
      static_cast<unsigned>(std::clamp<std::size_t>(config.num_events_, 8, 4096));
  services.max_operations_ = std::max<std::size_t>(4096, config.num_events_);
  services.current_thread_submissions_ = config.mode_ == Mode::CURRENT_THREAD;

  auto startup = blocking::StartupPolicy::PREHEATED;
#if defined(__linux__)
  if (io::detail::resolve_io_backend(config.requested_io_backend_) == IoBackend::IO_URING)
    startup = blocking::StartupPolicy::ON_DEMAND;
#endif
  services.filesystem_service_ = std::make_shared<blocking::Service>(
      config.filesystem_threads_, config.filesystem_queue_limit_, 1, startup);
  services.resolver_service_ = std::make_shared<blocking::Service>(
      config.resolver_threads_, config.resolver_queue_limit_, 1, startup);
  services.cleanup_service_ =
      std::make_shared<blocking::Service>(1, config.filesystem_queue_limit_, 1, startup);
  services.placement_service_ = std::make_shared<io::detail::IoPlacementGroup>(
      config.mode_ == Mode::CURRENT_THREAD ? 1 : config.num_workers_);
  return services;
}

/**  @brief 在全部 IO shard 停止后回收服务；普通任务排空时调度器仍保持存活。 */
inline void close_io_services(const io::engine_config_t& services) noexcept {
  if (services.filesystem_service_)
    services.filesystem_service_->close();
  if (services.resolver_service_)
    services.resolver_service_->close();
  if (services.cleanup_service_)
    services.cleanup_service_->close();
}
}  // namespace faio::runtime::detail
