/**
 * @file faio/detail/experimental/runtime_options.hpp
 * @brief 运行时选项。
 */
#ifndef FAIO_DETAIL_EXPERIMENTAL_RUNTIME_OPTIONS_HPP
#define FAIO_DETAIL_EXPERIMENTAL_RUNTIME_OPTIONS_HPP

#include "faio/detail/experimental/platform.hpp"
#include "faio/detail/runtime/common/config.hpp"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <thread>

namespace faio::runtime {
using Config = detail::runtime_config_t;
}

namespace faio::experimental {
enum class EntryExitPolicy { CANCEL_AND_DRAIN, DRAIN };

/** @brief GCC 反射注解要求结构化值，而 std::optional 含有私有状态；这里使用成员公开的字面量类型保留可选值语义。 */
class IoBackendOption {
 public:
  bool present_{}; /**< 是否显式设置后端选项；false 表示沿用默认选择。 */
  faio::runtime::IoBackend stored_{
      faio::runtime::IoBackend::IO_EPOLL}; /**< 公开存储后端枚举值，使其可用于结构化反射注解。 */
  /** @brief 创建未指定 I/O 后端的选项。 */
  constexpr IoBackendOption() noexcept = default;

  /** @brief 创建未指定 I/O 后端的选项。 */
  constexpr IoBackendOption(std::nullopt_t) noexcept {}

  /** @brief 创建显式指定 I/O 后端的选项。 */
  constexpr IoBackendOption(faio::runtime::IoBackend value) noexcept
      : present_(true), stored_(value) {}

  /** @brief 从可选后端构造结构化注解值。 */
  constexpr IoBackendOption(std::optional<faio::runtime::IoBackend> value) noexcept
      : present_(value.has_value()), stored_(value.value_or(faio::runtime::IoBackend::IO_EPOLL)) {}

  /** @brief 检查是否显式设置了 I/O 后端。 */
  constexpr explicit operator bool() const noexcept { return present_; }

  /** @brief 检查是否显式设置了 I/O 后端。 */
  constexpr bool has_value() const noexcept { return present_; }

  /** @brief 读取已存储的 I/O 后端，调用方须保证选项非空。 */
  constexpr faio::runtime::IoBackend operator*() const noexcept { return stored_; }

  /** @brief 读取 I/O 后端；选项为空时抛出 bad_optional_access。 */
  constexpr faio::runtime::IoBackend value() const {
    if (!present_)
      throw std::bad_optional_access{};
    return stored_;
  }

  /** @brief 返回已设置的 I/O 后端，未设置时返回给定的默认值。 */
  constexpr faio::runtime::IoBackend value_or(faio::runtime::IoBackend fallback) const noexcept {
    return present_ ? stored_ : fallback;
  }

  /** @brief 转换成标准可选后端值。 */
  constexpr operator std::optional<faio::runtime::IoBackend>() const noexcept {
    return present_ ? std::optional{stored_} : std::nullopt;
  }

  /** @brief 清空后端选项，使其恢复为未指定状态；可重复调用。 */
  constexpr void reset() noexcept {
    present_ = false;
    stored_ = faio::runtime::IoBackend::IO_EPOLL;
  }

  /** @brief 比较两个选项是否均为空，或是否保存了相同的后端值。 */
  friend constexpr bool operator==(IoBackendOption left, IoBackendOption right) noexcept {
    return left.present_ == right.present_ && (!left.present_ || left.stored_ == right.stored_);
  }
};

/** @brief 用于配置转换和反射注解的结构化运行时选项。 */
struct runtime_options_t {
  faio::runtime::Mode mode_{
      faio::runtime::Mode::MULTI_THREAD};   /**< 运行时调度模式，选择当前线程或多工作线程驱动。 */
  std::size_t workers_{};                   /**< 工作线程数量，零值由配置校验解析为默认数量。 */
  std::uint32_t io_interval_{61};           /**< 两次周期 IO 驱动之间的调度轮数，必须非零。 */
  std::uint32_t global_queue_interval_{61}; /**< 全局队列公平性检查间隔，单位为调度轮数。 */
  std::uint32_t idle_spin_count_{
      faio::runtime::detail::
          auto_idle_spin_count}; /**< 空闲搜索线程进入内核等待前的自旋轮数上限。 */
  std::size_t num_events_{1024}; /**< 一次后端事件轮询可接收的事件数量上限。 */
  std::uint64_t max_io_delay_ns_{
      100000}; /**< 持续执行就绪任务时允许的最大 IO 驱动延迟，单位为纳秒。 */
  std::size_t max_blocking_threads_{64};        /**< 运行时通用阻塞任务池的最大线程数。 */
  std::uint64_t blocking_keep_alive_ms_{10000}; /**< 空闲阻塞线程的保活时长，单位为毫秒。 */
  std::size_t blocking_queue_limit_{
      4096};                          /**< 等待执行的阻塞任务数量上限，不含已经开始执行的任务。 */
  std::size_t filesystem_threads_{4}; /**< 文件阻塞服务的工作线程数量。 */
  std::size_t resolver_threads_{2};   /**< 地址解析阻塞服务的工作线程数量。 */
  std::size_t filesystem_queue_limit_{4096}; /**< 文件阻塞服务允许排队的任务数上限。 */
  std::size_t resolver_queue_limit_{1024};   /**< 地址解析服务允许排队的任务数上限。 */
  IoBackendOption io_backend_{std::nullopt}; /**< 显式后端选择；未指定时采用编译期默认后端。 */
  EntryExitPolicy exit_policy_{
      EntryExitPolicy::CANCEL_AND_DRAIN}; /**< 入口任务返回后对派生任务采用的取消或排空策略。 */
};

enum class OptionsError {
  NONE,
  MODE,
  WORKERS,
  IO_INTERVAL,
  GLOBAL_QUEUE_INTERVAL,
  NUM_EVENTS,
  MAX_IO_DELAY_NS,
  MAX_BLOCKING_THREADS,
  BLOCKING_KEEP_ALIVE_MS,
  BLOCKING_QUEUE_LIMIT,
  FILESYSTEM_THREADS,
  RESOLVER_THREADS,
  FILESYSTEM_QUEUE_LIMIT,
  RESOLVER_QUEUE_LIMIT,
  IO_BACKEND,
  IO_URING_UNAVAILABLE,
  EXIT_POLICY
};

namespace detail {
/** @brief 检查无符号时长能否由目标计数类型表示。 */
template <class Rep>
constexpr bool duration_representable(std::uint64_t value) noexcept {
  return value <= static_cast<std::uint64_t>(std::numeric_limits<Rep>::max());
}

/** @brief 返回运行时选项校验错误的说明。 */
constexpr const char* options_error_message(OptionsError error) noexcept {
  switch (error) {
    case OptionsError::NONE:
      return "faio experimental: valid runtime_options";
    case OptionsError::MODE:
      return "faio experimental: invalid mode";
    case OptionsError::WORKERS:
      return "faio experimental: invalid workers";
    case OptionsError::IO_INTERVAL:
      return "faio experimental: invalid io_interval";
    case OptionsError::GLOBAL_QUEUE_INTERVAL:
      return "faio experimental: invalid global_queue_interval";
    case OptionsError::NUM_EVENTS:
      return "faio experimental: invalid num_events";
    case OptionsError::MAX_IO_DELAY_NS:
      return "faio experimental: invalid max_io_delay_ns";
    case OptionsError::MAX_BLOCKING_THREADS:
      return "faio experimental: invalid max_blocking_threads";
    case OptionsError::BLOCKING_KEEP_ALIVE_MS:
      return "faio experimental: invalid blocking_keep_alive_ms";
    case OptionsError::BLOCKING_QUEUE_LIMIT:
      return "faio experimental: invalid blocking_queue_limit";
    case OptionsError::FILESYSTEM_THREADS:
      return "faio experimental: invalid filesystem_threads";
    case OptionsError::RESOLVER_THREADS:
      return "faio experimental: invalid resolver_threads";
    case OptionsError::FILESYSTEM_QUEUE_LIMIT:
      return "faio experimental: invalid filesystem_queue_limit";
    case OptionsError::RESOLVER_QUEUE_LIMIT:
      return "faio experimental: invalid resolver_queue_limit";
    case OptionsError::IO_BACKEND:
      return "faio experimental: invalid io_backend";
    case OptionsError::IO_URING_UNAVAILABLE:
      return "faio experimental: io_uring not compiled";
    case OptionsError::EXIT_POLICY:
      return "faio experimental: invalid exit_policy";
  }
  return "faio experimental: invalid runtime_options";
}
}  // namespace detail

/** @brief 校验运行时选项并返回首个错误类别。 */
constexpr OptionsError validate_options(const runtime_options_t& options) noexcept {
  if (options.mode_ != faio::runtime::Mode::MULTI_THREAD
      && options.mode_ != faio::runtime::Mode::CURRENT_THREAD)
    return OptionsError::MODE;
  if (options.exit_policy_ != EntryExitPolicy::CANCEL_AND_DRAIN
      && options.exit_policy_ != EntryExitPolicy::DRAIN)
    return OptionsError::EXIT_POLICY;
  if (options.mode_ == faio::runtime::Mode::CURRENT_THREAD && options.workers_ > 1)
    return OptionsError::WORKERS;
  if (!options.io_interval_)
    return OptionsError::IO_INTERVAL;
  if (!options.global_queue_interval_)
    return OptionsError::GLOBAL_QUEUE_INTERVAL;
  if (!options.num_events_)
    return OptionsError::NUM_EVENTS;
  if (!options.max_io_delay_ns_
      || !detail::duration_representable<std::chrono::nanoseconds::rep>(options.max_io_delay_ns_))
    return OptionsError::MAX_IO_DELAY_NS;
  if (!options.max_blocking_threads_)
    return OptionsError::MAX_BLOCKING_THREADS;
  if (!options.blocking_keep_alive_ms_
      || !detail::duration_representable<std::chrono::milliseconds::rep>(
          options.blocking_keep_alive_ms_))
    return OptionsError::BLOCKING_KEEP_ALIVE_MS;
  if (!options.blocking_queue_limit_)
    return OptionsError::BLOCKING_QUEUE_LIMIT;
  if (!options.filesystem_threads_)
    return OptionsError::FILESYSTEM_THREADS;
  if (!options.resolver_threads_)
    return OptionsError::RESOLVER_THREADS;
  if (!options.filesystem_queue_limit_)
    return OptionsError::FILESYSTEM_QUEUE_LIMIT;
  if (!options.resolver_queue_limit_)
    return OptionsError::RESOLVER_QUEUE_LIMIT;
  if (options.io_backend_) {
    if (*options.io_backend_ != faio::runtime::IoBackend::IO_EPOLL
        && *options.io_backend_ != faio::runtime::IoBackend::IO_URING)
      return OptionsError::IO_BACKEND;
#if !defined(FAIO_HAS_IO_URING) || !FAIO_HAS_IO_URING
    if (*options.io_backend_ == faio::runtime::IoBackend::IO_URING)
      return OptionsError::IO_URING_UNAVAILABLE;
#endif
  }
  return OptionsError::NONE;
}

/** @brief 校验选项并转换成稳定运行时配置。 */
inline faio::runtime::Config to_runtime_config(runtime_options_t options) {
  if (const auto error = validate_options(options); error != OptionsError::NONE)
    throw std::invalid_argument(detail::options_error_message(error));
  faio::runtime::Config config{};
  config.mode_ = options.mode_;
  config.num_workers_ = options.mode_ == faio::runtime::Mode::CURRENT_THREAD ? 1
                        : options.workers_ ? options.workers_
                                           : std::max(1u, std::thread::hardware_concurrency());
  config.io_interval_ = options.io_interval_;
  config.global_queue_interval_ = options.global_queue_interval_;
  config.idle_spin_count_ = options.idle_spin_count_;
  config.num_events_ = options.num_events_;
  config.max_io_delay_ = std::chrono::nanoseconds{
      static_cast<std::chrono::nanoseconds::rep>(options.max_io_delay_ns_)};
  config.max_blocking_threads_ = options.max_blocking_threads_;
  config.blocking_keep_alive_ = std::chrono::milliseconds{
      static_cast<std::chrono::milliseconds::rep>(options.blocking_keep_alive_ms_)};
  config.blocking_queue_limit_ = options.blocking_queue_limit_;
  config.filesystem_threads_ = options.filesystem_threads_;
  config.resolver_threads_ = options.resolver_threads_;
  config.filesystem_queue_limit_ = options.filesystem_queue_limit_;
  config.resolver_queue_limit_ = options.resolver_queue_limit_;
  config.requested_io_backend_ =
      static_cast<std::optional<faio::runtime::IoBackend>>(options.io_backend_);
  return faio::runtime::detail::validate_config(config);
}

/** @brief 生成当前线程模式的默认选项。 */
constexpr runtime_options_t current_thread_defaults() noexcept {
  return runtime_options_t{.mode_ = faio::runtime::Mode::CURRENT_THREAD};
}

/** @brief 生成多工作线程模式的默认选项。 */
constexpr runtime_options_t multi_thread_defaults() noexcept {
  return {};
}
}  // namespace faio::experimental
#endif
