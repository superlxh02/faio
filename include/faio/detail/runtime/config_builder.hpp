/**
 * @file faio/detail/runtime/config_builder.hpp
 * @brief 运行时配置值与构建器，不引入调度、IO 域或默认运行时实现。
 */
#ifndef FAIO_DETAIL_RUNTIME_CONFIG_BUILDER_HPP
#define FAIO_DETAIL_RUNTIME_CONFIG_BUILDER_HPP

#include "faio/detail/runtime/common/config.hpp"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace faio {
/** @brief 按值构建配置；修改构建器不会影响已经启动的运行时。 */
class ConfigBuilder {
 public:
  /** @brief 设置运行时的单线程或多线程驱动模式。 */
  ConfigBuilder& set_mode(runtime::Mode selected) {
    config_.mode_ = selected;
    return *this;
  }

#if defined(__linux__)
  /**  @brief 验证构建时固定的 Linux 后端；不匹配在运行时初始化前拒绝。 */
  ConfigBuilder& set_io_backend(runtime::IoBackend selected) noexcept {
    config_.requested_io_backend_ = selected;
    return *this;
  }
#endif
  /**  @brief 设置独立文件服务容量；与协程 worker 和用户阻塞池隔离。 */
  ConfigBuilder& set_filesystem_threads(std::size_t count) noexcept {
    config_.filesystem_threads_ = count;
    return *this;
  }

  /** @brief 设置独立名称解析服务的线程上限。 */
  ConfigBuilder& set_resolver_threads(std::size_t count) noexcept {
    config_.resolver_threads_ = count;
    return *this;
  }

  /** @brief 设置文件服务中等待执行的请求容量。 */
  ConfigBuilder& set_filesystem_queue_limit(std::size_t count) noexcept {
    config_.filesystem_queue_limit_ = count;
    return *this;
  }

  /** @brief 设置名称解析服务中等待执行的请求容量。 */
  ConfigBuilder& set_resolver_queue_limit(std::size_t count) noexcept {
    config_.resolver_queue_limit_ = count;
    return *this;
  }

  /** @brief 设置用户阻塞池中等待执行的任务容量。 */
  ConfigBuilder& set_blocking_queue_limit(std::size_t count) noexcept {
    config_.blocking_queue_limit_ = count;
    return *this;
  }

  /** @brief 构造采用默认值的运行时配置。 */
  ConfigBuilder() = default;

  /** @brief 释放构建器保存的配置值。 */
  ~ConfigBuilder() = default;

 public:
  /** @brief 设置单次 reactor 事件批量大小，实际限制为 1 至 256；不限制全局活跃请求数。 */
  ConfigBuilder& set_num_events(std::size_t num_events) {
    config_.num_events_ = num_events;
    return *this;
  }

  /** @brief 设置提交批量间隔参数；epoll/kqueue 在等待时直接尝试系统调用。 */
  ConfigBuilder& set_submit_interval(uint32_t submit_interval) {
    config_.submit_interval_ = submit_interval;
    return *this;
  }

  /** @brief 设置工作线程数，同时决定共享调度域注册容量和退出屏障容量。 */
  ConfigBuilder& set_num_workers(std::size_t num_workers) {
    config_.num_workers_ = num_workers;
    return *this;
  }

  /** @brief 显式指定工作线程的 CPU；空列表沿用调用方或系统的调度，current_thread 仅接受一个 CPU。 */
  ConfigBuilder& set_worker_cpus(std::vector<int> cpus) noexcept {
    config_.worker_cpus_ = std::move(cpus);
    return *this;
  }

  /** @brief 设置每个工作线程的不可窃取队列固定容量；默认 256，运行期间不扩容。 */
  ConfigBuilder& set_no_stealing_queue_capacity(std::size_t capacity) noexcept {
    config_.no_stealing_queue_capacity_ = capacity;
    return *this;
  }

  /** @brief 设置运行时大帧空闲池的字节额度；默认值 0 表示关闭，不限制活动帧总量。 */
  ConfigBuilder& set_large_frame_pool_limit_bytes(std::size_t bytes) noexcept {
    config_.large_frame_pool_limit_bytes_ = bytes;
    return *this;
  }

  /** @brief 设置用户阻塞池的工作线程上限。 */
  ConfigBuilder& set_max_blocking_threads(std::size_t count) {
    config_.max_blocking_threads_ = count;
    return *this;
  }

  /** @brief 选择用户阻塞池的线程生命周期策略。默认按需启动和空闲回收，可选择固定预热。 */
  ConfigBuilder& set_blocking_pool_policy(runtime::BlockingPoolPolicy selected) noexcept {
    config_.blocking_pool_policy_ = selected;
    return *this;
  }

  /** @brief 设置弹性用户阻塞池的线程空闲保活时长。默认 10 秒。 */
  ConfigBuilder& set_blocking_keep_alive(std::chrono::milliseconds duration) {
    config_.blocking_keep_alive_ = duration;
    return *this;
  }

  /** @brief 设置持续执行协程时轮询 I/O 的事件循环间隔。 */
  ConfigBuilder& set_io_interval(uint32_t io_interval) {
    config_.io_interval_ = io_interval;
    return *this;
  }

  /** @brief 设置本地工作持续存在时检查全局队列的公平性间隔。 */
  ConfigBuilder& set_global_queue_interval(uint32_t global_queue_interval) {
    config_.global_queue_interval_ = global_queue_interval;
    return *this;
  }

  /** @brief 设置入睡前的有限轮询次数；零适合希望更快休眠的场景。 */
  ConfigBuilder& set_idle_spin_count(uint32_t idle_spin_count) {
    config_.idle_spin_count_ = idle_spin_count;
    return *this;
  }

  /** @brief 返回配置副本；运行时构造/配置入口负责最终验证。 */
  runtime::Config build() const { return config_; }

 private:
  runtime::Config config_; /**< 构建中的配置副本，不修改已经启动的运行时。 */
};

}  // namespace faio
#endif
