/**
 * @file faio/detail/runtime/common/config.hpp
 * @brief 配置与容量约束。
 */
#ifndef FAIO_DETAIL_RUNTIME_COMMON_CONFIG_HPP
#define FAIO_DETAIL_RUNTIME_COMMON_CONFIG_HPP

#include "faio/detail/io/platform/linux/backend_selection.hpp"
#include "faio/detail/runtime/common/constants.hpp"
#include "faio/detail/runtime/common/worker_affinity.hpp"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

namespace faio::runtime {
enum class Mode { CURRENT_THREAD, MULTI_THREAD };

/** @brief 用户阻塞任务池的线程生命周期策略。 */
enum class BlockingPoolPolicy { FIXED, ELASTIC };
}  // namespace faio::runtime

namespace faio::runtime::detail {
/**
 *  @brief 空闲轮询次数的自动配置值，在启动线程前解析为所选后端的实际次数。
 * @details Linux 的两个后端在首次空队列驱动后进入完整休眠握手；其他平台执行 32 次有限轮询。
 * 显式配置的 0、4、32 等次数始终优先，不增加工作线程状态，也不增加每次 I/O 的判断。
 */
static inline constexpr uint32_t auto_idle_spin_count{UINT32_MAX};

/** @brief 运行时配置的构建值；runtime_context 在创建线程前验证它。 */
struct runtime_config_t {
 public:
  runtime::Mode mode_{
      runtime::Mode::MULTI_THREAD}; /**< 运行时调度模式，选择当前线程或多工作线程驱动。 */
#if defined(__linux__)
  std::optional<runtime::IoBackend> requested_io_backend_;
#endif
  std::size_t blocking_queue_limit_{4096};   /**< 用户阻塞任务等待容量。 */
  std::size_t filesystem_threads_{4};        /**< 文件服务独立线程配额。 */
  std::size_t resolver_threads_{2};          /**< DNS 不占用文件服务线程。 */
  std::size_t filesystem_queue_limit_{4096}; /**< 文件服务等待容量。 */
  std::size_t resolver_queue_limit_{1024};   /**< DNS 服务等待容量。 */
  std::size_t num_events_{
      1024}; /**< 驱动事件批量限制在 1 至 256；原生 SQ 容量与最大在途操作数相互独立。 */
  uint32_t submit_interval_{
      4}; /**< 为兼容保留的配置值；统一驱动每轮执行 flush，readiness 后端在 await 时尝试系统调用。 */
  std::size_t num_workers_{std::max(1u, std::thread::hardware_concurrency())}; /**< 工作线程数量 */
  std::vector<int> worker_cpus_; /**< 空列表不绑定；显式列表与实际 worker 一一对应。 */
  std::size_t no_stealing_queue_capacity_{256}; /**< 每个工作线程的不可窃取队列固定容量。 */
  std::size_t large_frame_pool_limit_bytes_{0}; /**< 运行时大帧空闲池的字节额度；0 表示关闭。 */
#if defined(__linux__)
  std::chrono::nanoseconds max_io_delay_{std::chrono::microseconds(100)};
#else
  std::chrono::nanoseconds max_io_delay_{std::chrono::milliseconds(1)};
#endif
  uint32_t io_interval_{61};           /**< I/O 驱动间隔 */
  uint32_t global_queue_interval_{61}; /**< 全局队列间隔 */
  uint32_t idle_spin_count_{
      auto_idle_spin_count}; /**< 启动前自动解析；零表示首次空队列驱动后直接准备休眠。 */
  std::size_t max_blocking_threads_{64}; /**< 与 I/O worker 分开的阻塞线程上限。 */
  std::chrono::milliseconds blocking_keep_alive_{
      std::chrono::seconds(10)}; /**< 弹性用户阻塞池线程的空闲保活时长。 */
  runtime::BlockingPoolPolicy blocking_pool_policy_{
      runtime::BlockingPoolPolicy::ELASTIC}; /**< 用户阻塞任务池的线程生命周期策略。 */
};

/** @brief 验证除数和资源数量；idle_spin_count 为零合法，表示禁用空闲轮询。 */
inline runtime_config_t validate_config(runtime_config_t config) {
  if ((config.mode_ == runtime::Mode::MULTI_THREAD && config.num_workers_ == 0)
      || config.num_events_ == 0 || config.max_io_delay_.count() <= 0 || config.io_interval_ == 0
      || config.global_queue_interval_ == 0 || config.max_blocking_threads_ == 0
      || config.blocking_keep_alive_.count() <= 0 || !config.blocking_queue_limit_
      || !config.filesystem_threads_ || !config.resolver_threads_ || !config.filesystem_queue_limit_
      || !config.resolver_queue_limit_)
    throw std::invalid_argument("运行时线程数、事件数和调度间隔必须大于零");
  if (config.blocking_pool_policy_ != runtime::BlockingPoolPolicy::FIXED
      && config.blocking_pool_policy_ != runtime::BlockingPoolPolicy::ELASTIC)
    throw std::invalid_argument("用户阻塞线程池策略无效");
  if (config.no_stealing_queue_capacity_ < 2
      || !std::has_single_bit(config.no_stealing_queue_capacity_)
      || config.no_stealing_queue_capacity_ > (std::size_t{1} << 29))
    throw std::invalid_argument("不可窃取队列容量必须是 2..2^29 范围内的 2 的幂");
  validate_worker_affinity(config.worker_cpus_,
                           config.mode_ == runtime::Mode::CURRENT_THREAD ? 1 : config.num_workers_);
#if defined(__linux__)
  (void)io::detail::resolve_io_backend(config.requested_io_backend_);
  if (config.idle_spin_count_ == auto_idle_spin_count)
    config.idle_spin_count_ = 0u;
#else
  if (config.idle_spin_count_ == auto_idle_spin_count)
    config.idle_spin_count_ = 32u;
#endif
  return config;
}
}  // namespace faio::runtime::detail

namespace faio::runtime {
using Config = detail::runtime_config_t;
}  // namespace faio::runtime

namespace std {
/** @brief 运行时配置的格式化适配器。 */
template <>
class formatter<faio::runtime::detail::runtime_config_t> {
 public:
  /** @brief 解析格式参数。 */
  constexpr auto parse(format_parse_context& context) {
    auto it{context.begin()};
    auto end{context.end()};
    if (it == end || *it == '}') {
      return it;
    }
    ++it;
    if (it != end && *it != '}') {
      throw format_error("Invalid format specifier for runtime_config");
    }
    return it;
  }

  /** @brief 格式化对象状态。 */
  auto format(const faio::runtime::detail::runtime_config_t& config, auto& context) const {
    return format_to(
        context.out(),
        R"(mode: {},
                         num_events: {},
                         num_workers: {},
                         worker_cpu_count: {},
                         no_stealing_queue_capacity: {},
                         large_frame_pool_limit_bytes: {},
                         io_interval: {},
                         global_queue_interval: {},
                         submit_interval: {},
                         idle_spin_count: {},
                         max_blocking_threads: {},
                         blocking_pool_policy: {},
                         blocking_keep_alive_ms: {})",
        config.mode_ == faio::runtime::Mode::CURRENT_THREAD ? "current_thread" : "multi_thread",
        config.num_events_,
        config.num_workers_,
        config.worker_cpus_.size(),
        config.no_stealing_queue_capacity_,
        config.large_frame_pool_limit_bytes_,
        config.io_interval_,
        config.global_queue_interval_,
        config.submit_interval_,
        config.idle_spin_count_,
        config.max_blocking_threads_,
        config.blocking_pool_policy_ == faio::runtime::BlockingPoolPolicy::ELASTIC ? "elastic"
                                                                                   : "fixed",
        config.blocking_keep_alive_.count());
  }
};
}  // namespace std

#endif
