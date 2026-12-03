/**
 * @file faio/detail/runtime/current_thread/runtime.hpp
 * @brief 运行时驱动器。
 */
#ifndef FAIO_DETAIL_RUNTIME_CURRENT_THREAD_RUNTIME_HPP
#define FAIO_DETAIL_RUNTIME_CURRENT_THREAD_RUNTIME_HPP

#include "faio/detail/coroutine/context/thread_context.hpp"
#include "faio/detail/coroutine/lifetime/tracker.hpp"
#include "faio/detail/coroutine/memory/frame_allocator.hpp"
#include "faio/detail/coroutine/memory/frame_cache_binding.hpp"
#include "faio/detail/coroutine/memory/large_frame_pool_binding.hpp"
#include "faio/detail/runtime/common/blocking_pool.hpp"
#include "faio/detail/runtime/common/config.hpp"
#include "faio/detail/runtime/common/worker_affinity.hpp"
#include "faio/detail/runtime/common/io_services.hpp"
#include "faio/detail/runtime/common/io_engine.hpp"
#include "faio/detail/runtime/common/root_task_counter.hpp"
#include "faio/detail/runtime/common/completion_service.hpp"
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
#include "faio/detail/runtime/execution_adapter/driver.hpp"
#endif
#include "faio/detail/runtime/current_thread/scheduler.hpp"
#include <concepts>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

namespace faio::runtime::detail {
/** @brief 运行时服务与调度上下文。 */
class RuntimeContext;

/**
 * @brief 异步任务由当前驱动线程执行；互斥锁保证多个调用者不会同时驱动运行时。
 * 就绪队列、定时器和在途 I/O 在相邻两次 block_on 之间保持有效。
 */
class CurrentThreadRuntime {
 public:
  /** @brief 构造单线程运行时。 */
  explicit CurrentThreadRuntime(const runtime_config_t& config, RuntimeContext* context = nullptr)
      : config_(config),
        large_frames_(config.large_frame_pool_limit_bytes_),
        io_services_(make_io_services(config)),
        roots_{completion_},
        blocking_(config.max_blocking_threads_,
                  config.blocking_keep_alive_,
                  config.blocking_queue_limit_,
                  config.blocking_pool_policy_),
        engine_(std::make_unique<IoEngine>(config_, false, io_services_)),
        io_waker_(*::faio::io::detail::context_domain(engine_->context())),
        local_(scheduler_,
               0,
               config_.global_queue_interval_,
               BasicWorkerWakerRef{io_waker_},
               config_.no_stealing_queue_capacity_) {
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
    completion_.set_context(context);
#endif
#if !defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) || !FAIO_EXPERIMENTAL_HAS_EXECUTION
    (void)context;
#endif
    completion_.set_waker(BasicTargetWakerRef{scheduler_});
    io_services_.placement_service_->register_domain(
        0, ::faio::io::detail::context_domain(engine_->context()));
  }

  /** @brief 禁止复制构造单线程运行时。 */
  CurrentThreadRuntime(const CurrentThreadRuntime&) = delete;

  /** @brief 禁止复制赋值。 */
  CurrentThreadRuntime& operator=(const CurrentThreadRuntime&) = delete;

  /** @brief 销毁单线程运行时。 */
  ~CurrentThreadRuntime() { stop(io::ShutdownPolicy::DRAIN); }

  /** @brief 取得绑定的调度器。 */
  SchedulerRef scheduler() noexcept { return SchedulerRef{scheduler_}; }

  /** @brief 取得任务生命周期服务。 */
  TaskLifetimeRef lifetime() noexcept { return TaskLifetimeRef{roots_}; }

  /** @brief 取得文件或通用阻塞执行服务引用，具体服务归属由上下文决定。 */
  BlockingPool& blocking() noexcept { return blocking_; }

  /** @brief 取得任务完成发布服务。 */
  auto& completion_service() noexcept { return completion_; }

#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
  /** @brief 取得关联的外部执行宿主。 */
  ::faio::detail::ExternalWorkHost& external_host() noexcept { return completion_; }
#endif

  /** @brief 返回实际已初始化后端提供的能力快照。 */
  io::io_capabilities_t capabilities() const noexcept { return engine_->capabilities(); }

  /** @brief 驱动运行时直到指定条件满足。 */
  void drive_until(const ::faio::detail::TaskTracker& tracker) {
    drive([&] { return tracker.pending_.load(std::memory_order_acquire) == 0; });
  }

  /** @brief 驱动运行时直到指定条件满足。 */
  template <std::predicate Done>
  void drive_until(Done done) {
    drive(std::move(done));
  }

  /** @brief 停止接纳并排空运行时工作。 */
  void stop(io::ShutdownPolicy policy = io::ShutdownPolicy::CANCEL_ALL) {
    stop_impl(policy, false);
  }

 private:
  friend class RuntimeContext;

  /**  @brief 调用方在改变接纳状态前已取得亲和性守卫，停止过程中不再重复执行可能失败的绑定。 */
  void stop_prebound(io::ShutdownPolicy policy) { stop_impl(policy, true); }

  /** @brief 执行运行时停止流程。 */
  void stop_impl(io::ShutdownPolicy policy, bool affinity_prepared) {
    std::lock_guard stop_lock(stop_mutex_);
    if (stopped_)
      return;
    ::faio::detail::ScopedThreadContext cleanup_context;
    std::optional<WorkerAffinityScope> affinity;
    if (!affinity_prepared && !config_.worker_cpus_.empty())
      affinity.emplace(config_.worker_cpus_);
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
    completion_.begin_quiescing();
    completion_.begin_draining();
    if (policy == io::ShutdownPolicy::CANCEL_ALL)
      completion_.request_stop();
#endif
    if (policy == io::ShutdownPolicy::CANCEL_ALL)
      engine_->begin_shutdown(policy);
    std::unique_lock drive_lock(drive_mutex_);
    drive_locked([&] { return roots_.counter_.count() == 0 && completion_.quiescent(); }, true);
    engine_->begin_shutdown(policy);
    drive_locked(
        [&] { return ::faio::io::detail::context_domain(engine_->context())->quiescent(); }, true);
    blocking_.close();
    close_io_services(io_services_);
    scheduler_.close();
    completion_.mark_stopped();
    frame_cache_.clear();
    large_frames_.retire();
    stopped_ = true;
  }

  /**  @brief runtime_context 在接纳借用栈上数据的根任务前已持有亲和性守卫，此处不重复执行可能失败的绑定。 */
  void drive_until_prebound(const ::faio::detail::TaskTracker& tracker) {
    drive([&] { return tracker.pending_.load(std::memory_order_acquire) == 0; }, true);
  }

  /** @brief 驱动退出时撤销未完成的休眠握手，并归还远程通知预登记的搜索名额。 */
  class DriverStateScope {
   public:
    /** @brief 构造 I/O 驱动状态作用域。 */
    explicit DriverStateScope(LocalScheduler& scheduler) noexcept : scheduler_(scheduler) {}

    /** @brief 禁止复制构造 I/O 驱动状态作用域。 */
    DriverStateScope(const DriverStateScope&) = delete;
    /** @brief 禁止复制赋值。 */
    DriverStateScope& operator=(const DriverStateScope&) = delete;

    /** @brief 退出 I/O 驱动作用域时撤销休眠登记，并整理调度状态。 */
    ~DriverStateScope() {
      if (sleeping_)
        (void)scheduler_.finish_sleep(true);
      scheduler_.before_execute();
    }

    /** @brief 登记工作线程即将休眠。 */
    bool prepare_sleep() {
      sleeping_ = scheduler_.prepare_sleep();
      return sleeping_;
    }

    /** @brief 结束休眠登记。 */
    bool finish_sleep(bool ready) {
      if (!scheduler_.finish_sleep(ready))
        return false;
      sleeping_ = false;
      return true;
    }

   private:
    LocalScheduler& scheduler_;
    bool sleeping_{};
  };

  /**
   * @brief 同步恢复协程期间清空当前任务上下文，退出时恢复外层上下文。
   * @details 线程上下文在本作用域内持续有效。移动停止令牌和取消链所有权，
   *          避免在保存外层上下文时修改引用计数。
   */
  class ResumeTaskContext {
   public:
    /** @brief 保存外层任务上下文，并安装空上下文。 */
    ResumeTaskContext() noexcept
        : active_(::faio::detail::current_thread_context().task_ctx_),
          previous_(std::exchange(active_, ::faio::detail::task_context_t{})) {}

    /** @brief 禁止复制构造任务上下文守卫。 */
    ResumeTaskContext(const ResumeTaskContext&) = delete;
    /** @brief 禁止复制赋值。 */
    ResumeTaskContext& operator=(const ResumeTaskContext&) = delete;

    /** @brief 在恢复协作预算前恢复外层任务上下文。 */
    ~ResumeTaskContext() { active_ = std::move(previous_); }

   private:
    ::faio::detail::task_context_t& active_;
    ::faio::detail::task_context_t previous_;
  };

  /** @brief 在给定预算内推进后端、截止时间与完成发布。 */
  template <std::predicate Done>
  void drive(Done done, bool affinity_prepared = false) {
    std::unique_lock drive_lock(drive_mutex_);
    drive_locked(std::move(done), affinity_prepared);
  }

  /**
   * @brief 在已持有驱动锁的情况下运行任务，停止路径可直接调用。
   * @details 每轮读取一次时钟，驱动 I/O 时沿用此时间作为保守起点。
   */
  template <std::predicate Done>
  void drive_locked(Done done, bool affinity_prepared = false) {
    if (done())
      return;
    if (stopped_)
      throw std::logic_error("current_thread runtime 已停止");
    std::optional<WorkerAffinityScope> affinity;
    if (!affinity_prepared && !config_.worker_cpus_.empty())
      affinity.emplace(config_.worker_cpus_);
    ::faio::detail::LargeFramePoolBinding large_frames{
        config_.large_frame_pool_limit_bytes_ ? &large_frames_ : nullptr};
    IoEngine::Binding io_binding{*engine_};
    ::faio::detail::ExecutionThreadBinding binding{
        SchedulerRef{scheduler_},
        lifetime(),
        local_.local_state(),
        0,
        &blocking_
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
        ,
        &completion_
#endif
        ,
        config_.worker_cpus_.empty() ? -1 : config_.worker_cpus_.front()};
    ::faio::detail::ExecutionThreadGuard thread_guard{binding};
    ::faio::detail::CoroutineFrameCacheBinding frame_cache_binding{frame_cache_};
    DriverStateScope driver_state{local_};

    drive_io_at(std::chrono::steady_clock::now());
    while (!done()) {
      const auto now = std::chrono::steady_clock::now();
      if (--io_remaining_ == 0 || now - last_io_drive_ >= config_.max_io_delay_) {
        drive_io_at(now);
        io_remaining_ = config_.io_interval_;
      }
      const bool check_remote = --remote_remaining_ == 0;
      if (check_remote)
        remote_remaining_ = config_.global_queue_interval_;
      check_remote_pending_ = check_remote_pending_ || check_remote;
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
      if (execution_.preferred(completion_, 0)) {
        execution_.execute(completion_, local_, 0);
        continue;
      }
#endif
      const auto poll_remote = std::exchange(check_remote_pending_, false);
      const auto task = CurrentThreadOwnerScheduler::next(local_, poll_remote);
      if (task) {
        local_.before_execute();
        auto poll_budget = local_.begin_execution();
        ResumeTaskContext context;
        task->resume();
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
        execution_.native_progress();
#endif
        continue;
      }
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
      if (completion_.has_ready(0)) {
        execution_.execute(completion_, local_, 0);
        continue;
      }
#endif
      if (drive_io_at(now) || local_.has_ready_task() || additional_ready())
        continue;
      local_.interrupt_execution_chain();
      frame_cache_.flush();
      if (!driver_state.prepare_sleep())
        continue;
      while (true) {
        if (completion_.wait_for_wake_publisher()) {
          (void)driver_state.finish_sleep(true);
          break;
        }
        if (done() || local_.has_ready_task() || additional_ready()) {
          (void)driver_state.finish_sleep(true);
          break;
        }
        engine_->wait_and_drive(local_, engine_->next_deadline());
        if (driver_state.finish_sleep(done() || additional_ready()))
          break;
      }
    }
    local_.before_execute();
    drive_io();
  }

  /** @brief 记录本次驱动的时间起点，供下一轮 I/O 公平预算判断。 */
  bool drive_io_at(std::chrono::steady_clock::time_point started) {
    last_io_drive_ = started;
    return drive_io();
  }

  /** @brief 驱动一次 I/O 事件处理。 */
  bool drive_io() {
    local_.interrupt_execution_chain();
    const bool progressed = engine_->drive(local_);
    if (progressed)
      local_.flush_ready();
    return progressed;
  }

  /** @brief 检查额外的就绪来源。 */
  bool additional_ready() const noexcept {
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
    return completion_.has_ready(0);
#else
    return false;
#endif
  }

  const runtime_config_t config_; /**< 校验后的运行时配置，服务与调度预算据此初始化。 */
  ::faio::detail::LargeFramePool
      large_frames_;                /**< 持久页池，关闭后活动映射仍可凭 extent 引用安全归还。 */
  io::engine_config_t io_services_; /**< 运行时共享 IO 服务配置，传给各工作线程的域。 */
  DomainScheduler scheduler_{1};    /**< 本运行时持有的共享调度域，接收跨线程完成时投递的续体。 */
#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
  ::faio::detail::ExternalWorkHost completion_;
  ExecutionDriver execution_;
#else
  ::faio::detail::RuntimeCompletionService completion_;
#endif
  ::faio::detail::TaskLifetimeService roots_; /**< 当前仍由宿主管理的根任务数量。 */
  BlockingPool blocking_; /**< 本运行时拥有的通用阻塞任务池，避免在协程工作线程执行同步阻塞调用。 */
  std::unique_ptr<IoEngine> engine_; /**< 所属线程的 IO 引擎，统一驱动后端事件及超时。 */
  IoWorkerWaker io_waker_;           /**< 具体 I/O 域的唤醒端，生命周期覆盖本地注册。 */
  LocalScheduler local_;             /**< 单个持久 worker 与线程池共用本地队列和休眠协议。 */
  std::mutex drive_mutex_;           /**< 阻止同一当前线程运行时被多个同步驱动入口并发推进。 */
  ::faio::detail::CoroutineFrameCache
      frame_cache_;       /**< 运行时持有的空闲存储，在多次驱动之间复用，由 drive_mutex_ 保护。 */
  std::mutex stop_mutex_; /**< 串行化停止的取消发布；等待 drive 锁前即可安全检查停止状态。 */
  bool stopped_{}; /**< 写入时同时持有 stop 和 drive 两把锁；drive 与 stop 路径分别持对应锁读取。 */
  bool check_remote_pending_{}; /**< 是否有一次远程提交队列的公平性检查尚未执行。 */
  std::chrono::steady_clock::time_point last_io_drive_{
      std::chrono::steady_clock::now()}; /**< 最近一次计时 IO 驱动的保守起点，用于限制驱动延迟。 */
  std::uint32_t io_remaining_{config_.io_interval_}; /**< 距离下一次周期 IO 驱动的剩余调度轮数。 */
  std::uint32_t remote_remaining_{
      config_.global_queue_interval_}; /**< 距离下一次远程队列公平性检查的剩余轮数。 */
};
}  // namespace faio::runtime::detail
#endif
