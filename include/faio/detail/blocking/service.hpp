/**
 * @file faio/detail/blocking/service.hpp
 * @brief 有界阻塞执行服务，将同步调用交给独立线程执行。
 */
#pragma once

#include "faio/detail/common/error.hpp"
#include "faio/detail/common/move_only_function.hpp"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <concepts>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace faio::blocking {
/**  @brief 原生后端的辅助服务仅在实际使用回退路径时启动应用线程。 */
enum class StartupPolicy { PREHEATED, ON_DEMAND };

/**
 *  @brief 不依赖运行时类型的有界阻塞执行服务。
 * @details readiness 服务在构造时预热；原生后端中不使用操作码的辅助服务在首次提交任务时启动。
 * queue_limit 限制等待执行的任务数，运行中的任务最多 limit 个。
 * 固定池启动全部 limit 个线程，弹性池按需启动并回收空闲线程。
 * 服务负责完成已接纳的任务；close 会排空任务并等待线程退出，不能在线程池内部调用。
 */
class Service {
  /** @brief 服务持有的稳定唤醒节点，队列锁保护空闲链表。 */
  struct worker_node_t {
   public:
    /** @brief 唤醒代际；一次等待登记最多由提交者与关闭路径各推进一次。 */
    std::atomic<std::uint32_t> generation_{};
    worker_node_t* next_{};
  };

  class ElasticState {
   public:
    explicit ElasticState(std::chrono::milliseconds timeout) : keep_alive_(timeout) {}

    const std::chrono::milliseconds keep_alive_;
    std::condition_variable ready_;
    std::size_t active_{};
    std::size_t idle_{};
    /** @brief 每个退出的工作线程在锁外等待前一个线程结束，close 再等待最后一个线程结束。 */
    std::jthread last_exiting_;
  };

 public:
  /** @brief 调用方预留并持有的工作节点，执行前由服务摘链。 */
  struct reserved_work_t {
   public:
    reserved_work_t* next_{};
    void (*execute_)(void*) noexcept {};
    void* context_{};
    std::shared_ptr<void> return_context_;
    void (*after_return_)(void*) noexcept {};
  };

  /** @brief 在资源产生副作用前保证预留通道有执行线程。 */
  void retain_reserved_lane() {
    std::lock_guard lock(mutex_);
    if (closed_)
      throw std::system_error(ECANCELED, std::generic_category());
    if (elastic_) {
      if (!elastic_->active_)
        start_elastic_thread();
    } else
      start_threads();
    ++reserved_lanes_;
    if (elastic_)
      elastic_->ready_.notify_all();
  }

  /** @brief 最后预留离开后允许弹性线程按既有策略退出。 */
  void release_reserved_lane() noexcept {
    {
      std::lock_guard lock(mutex_);
      assert(reserved_lanes_);
      --reserved_lanes_;
    }
    if (elastic_)
      elastic_->ready_.notify_all();
  }

  /** @brief 提交已经预留的节点，链接和唤醒不申请任务存储。 */
  void submit_reserved(reserved_work_t& work) noexcept {
    worker_node_t* wake = nullptr;
    {
      std::lock_guard lock(mutex_);
      if (closed_ || !reserved_lanes_ || !work.execute_ || work.next_ || reserved_tail_ == &work)
        std::terminate();
      if (reserved_tail_)
        reserved_tail_->next_ = &work;
      else
        reserved_head_ = &work;
      reserved_tail_ = &work;
      ++reserved_count_;
      if (!elastic_ && idle_) {
        wake = idle_;
        idle_ = wake->next_;
        wake->next_ = nullptr;
        wake->generation_.fetch_add(1, std::memory_order_release);
      }
    }
    if (elastic_)
      elastic_->ready_.notify_one();
    else if (wake)
      wake->generation_.notify_one();
  }

  /**
   *  @brief 创建有界服务，按启动策略预热线程，或在实际提交任务时启动线程。
   * @param limit 执行线程数上限，运行中的任务最多使用这些服务线程。
   * @param queue_limit 等待队列容量，不包括已经被线程取出的任务。
   * @param min_threads 有效最低线程要求，必须位于 1 到 limit 之间。
   * @param startup readiness 服务预热线程，native 中不使用操作码的服务按需启动。
   */
  explicit Service(std::size_t limit = 4,
                   std::size_t queue_limit = 4096,
                   std::size_t min_threads = 1,
                   StartupPolicy startup = StartupPolicy::PREHEATED)
      : queue_limit_(queue_limit), thread_limit_(limit) {
    if (!limit || !queue_limit || !min_threads || min_threads > limit)
      throw std::invalid_argument("阻塞执行器线程数/队列容量无效");
    workers_ = std::make_unique<worker_node_t[]>(limit);
    threads_.reserve(limit);
    try {
      if (startup == StartupPolicy::PREHEATED)
        start_threads();
    } catch (...) {
      close();
      throw;
    }
  }

  /** @brief 从零线程启动的弹性服务。空闲线程经过 keep_alive 后退出。 */
  explicit Service(std::size_t limit, std::size_t queue_limit, std::chrono::milliseconds keep_alive)
      : queue_limit_(queue_limit), thread_limit_(limit) {
    if (!limit || !queue_limit || keep_alive.count() <= 0)
      throw std::invalid_argument("阻塞执行器线程数/队列容量/保活时长无效");
    elastic_ = std::make_unique<ElasticState>(keep_alive);
    threads_.resize(limit);
  }

  /** @brief 禁止复制构造阻塞服务。 */
  Service(const Service&) = delete;

  /** @brief 禁止复制赋值。 */
  Service& operator=(const Service&) = delete;

  /** @brief 销毁阻塞服务。 */
  ~Service() { close(); }

  /**
   *  @brief 尝试接纳任务，满载时返回 EAGAIN；调用方不得阻塞工作线程等待。
   * @details 小型 noexcept 捕获和类型擦除后的任务只在接纳时转移。其他捕获会在检查容量前构造拥有型包装，以免
   * 在锁内分配；提交失败时，参数可能已被移动。
   */
  template <class F>
    requires std::invocable<std::decay_t<F>&> && std::constructible_from<std::decay_t<F>, F&&>
  Expected<void> try_submit(F&& job) noexcept {
    try {
      using JobType = ::faio::MoveOnlyFunction<void()>;
      if constexpr (std::same_as<std::decay_t<F>, JobType>
                    || (JobType::stores_inline<F>
                        && std::is_nothrow_constructible_v<std::decay_t<F>, F&&>))
        return enqueue(std::forward<F>(job));
      else {
        JobType owned{std::forward<F>(job)};
        return enqueue(std::move(owned));
      }
    } catch (const std::bad_alloc&) {
      return std::unexpected{make_error(ENOMEM)};
    } catch (...) {
      return std::unexpected{make_error(EIO)};
    }
  }

  /**  @brief 停止接受任务，排空已接受任务，然后回收全部阻塞线程。 */
  void close() noexcept {
    std::vector<std::jthread> threads;
    std::jthread last_exiting;
    {
      std::lock_guard lock(mutex_);
      if (closed_)
        return;
      closed_ = true;
      if (elastic_) {
        last_exiting = std::move(elastic_->last_exiting_);
      } else {
        for (std::size_t index = 0; index < thread_limit_; ++index)
          workers_[index].generation_.fetch_add(1, std::memory_order_release);
      }
      threads.swap(threads_);
    }
    if (elastic_) {
      elastic_->ready_.notify_all();
    } else {
      for (std::size_t index = 0; index < thread_limit_; ++index)
        workers_[index].generation_.notify_all();
    }
    threads.clear();
  }

  /** @brief 在队列锁内读取尚未领取的任务数，不把运行中的任务算作等待容量。 */
  [[nodiscard]] std::size_t queued() const noexcept {
    std::lock_guard lock(mutex_);
    return jobs_.size();
  }

  /** @brief 返回构造时固定的等待队列容量，不包括正在执行的任务。 */
  [[nodiscard]] std::size_t queue_limit() const noexcept { return queue_limit_; }

  /** @brief 已启动且可处理任务的线程数，包含空闲等待的线程。 */
  [[nodiscard]] std::size_t started_threads() const noexcept {
    std::lock_guard lock(mutex_);
    return elastic_ ? elastic_->active_ : threads_.size();
  }

 private:
  /** @brief 将任务加入就绪队列。 */
  template <class F>
  Expected<void> enqueue(F&& job) {
    std::unique_lock lock(mutex_);
    if (closed_)
      return std::unexpected{make_error(ECANCELED)};
    if (jobs_.size() >= queue_limit_)
      return std::unexpected{make_error(EAGAIN)};
    if (elastic_) {
      /** @brief 队列中的任务已占用了相应数量的空闲线程。 */
      const bool wake = jobs_.size() < elastic_->idle_;
      if (!wake && elastic_->active_ < thread_limit_)
        start_elastic_thread();
      jobs_.emplace_back(std::forward<F>(job));
      lock.unlock();
      if (wake)
        elastic_->ready_.notify_one();
      return {};
    }

    start_threads();
    jobs_.emplace_back(std::forward<F>(job));
    auto* wake = idle_;
    if (wake) {
      idle_ = wake->next_;
      wake->next_ = nullptr;
      wake->generation_.fetch_add(1, std::memory_order_release);
    }
    lock.unlock();
    if (wake)
      wake->generation_.notify_one();
    return {};
  }

  /**
   *  @brief 在构造期间或持有队列锁时启动固定线程，启动失败前不会接纳新任务。
   * @details
   * 已创建的部分线程仍由本服务持有；下次提交时继续补齐，close 会等待它们退出。
   */
  void start_threads() {
    while (threads_.size() < thread_limit_) {
      auto* worker = &workers_[threads_.size()];
      threads_.emplace_back([this, worker] { run(*worker); });
    }
  }

  /** @brief 在队列锁内启动一个线程，复用已经退休的线程槽位。 */
  void start_elastic_thread() {
    const auto slot =
        std::ranges::find_if(threads_, [](const auto& thread) { return !thread.joinable(); });
    assert(slot != threads_.end());
    const auto index = static_cast<std::size_t>(slot - threads_.begin());
    try {
      *slot = std::jthread([this, index] { run_elastic(index); });
      ++elastic_->active_;
    } catch (const std::system_error&) {
      /** @brief 操作系统无法增加线程时，已有线程仍可排空队列。 */
      if (elastic_->active_ == 0)
        throw;
    }
  }

  /** @brief 队列为空时等待任务、关闭或空闲超时，调用时持有队列锁。 */
  bool wait_elastic(std::unique_lock<std::mutex>& lock) {
    for (;;) {
      if (closed_ || !jobs_.empty() || reserved_head_)
        return true;
      if (reserved_lanes_) {
        elastic_->ready_.wait(lock);
        continue;
      }
      if (!elastic_->ready_.wait_for(lock, elastic_->keep_alive_, [this] {
            return closed_ || !jobs_.empty() || reserved_head_ || reserved_lanes_;
          }))
        return false;
    }
  }

  void take_job(::faio::MoveOnlyFunction<void()>& job,
                void (*&execute)(void*) noexcept,
                void*& context,
                std::shared_ptr<void>& return_context,
                void (*&after_return)(void*) noexcept) noexcept {
    if (reserved_head_ && (jobs_.empty() || prefer_reserved_)) {
      auto* node = reserved_head_;
      reserved_head_ = node->next_;
      if (!reserved_head_)
        reserved_tail_ = nullptr;
      node->next_ = nullptr;
      --reserved_count_;
      execute = node->execute_;
      context = node->context_;
      return_context = std::move(node->return_context_);
      after_return = node->after_return_;
      prefer_reserved_ = false;
    } else {
      job = std::move(jobs_.front());
      jobs_.pop_front();
      prefer_reserved_ = true;
    }
  }

  void run_elastic(std::size_t index) noexcept {
    std::jthread predecessor;
    for (;;) {
      ::faio::MoveOnlyFunction<void()> job;
      void (*execute)(void*) noexcept = nullptr;
      void* context = nullptr;
      std::shared_ptr<void> return_context;
      void (*after_return)(void*) noexcept = nullptr;
      {
        std::unique_lock lock(mutex_);
        if (jobs_.empty() && !reserved_head_ && !closed_) {
          ++elastic_->idle_;
          const bool ready = wait_elastic(lock);
          --elastic_->idle_;
          if (!ready)
            predecessor = std::exchange(elastic_->last_exiting_, std::move(threads_[index]));
        }
        if (jobs_.empty() && !reserved_head_) {
          --elastic_->active_;
          return;
        }
        take_job(job, execute, context, return_context, after_return);
      }
      if (execute)
        execute(context);
      else
        job();
      if (after_return)
        after_return(return_context.get());
    }
  }

  /** @brief 两类任务交替领取，执行后不再访问预留节点。 */
  void run(worker_node_t& worker) noexcept {
    for (;;) {
      ::faio::MoveOnlyFunction<void()> job;
      void (*execute)(void*) noexcept = nullptr;
      void* context = nullptr;
      std::shared_ptr<void> return_context;
      void (*after_return)(void*) noexcept = nullptr;
      {
        std::unique_lock lock(mutex_);
        while (jobs_.empty() && !reserved_head_ && !closed_) {
          const auto observed = worker.generation_.load(std::memory_order_relaxed);
          worker.next_ = idle_;
          idle_ = &worker;
          lock.unlock();
          worker.generation_.wait(observed, std::memory_order_acquire);
          lock.lock();
        }
        if (jobs_.empty() && !reserved_head_)
          return;
        take_job(job, execute, context, return_context, after_return);
      }
      try {
        if (execute)
          execute(context);
        else
          job();
      } catch (...) {
        std::terminate();
      }
      if (after_return)
        after_return(return_context.get());
    }
  }

  const std::size_t queue_limit_;  /**< 构造后固定的等待容量，try_submit 满载明确返回 EAGAIN。 */
  const std::size_t thread_limit_; /**< 固定执行线程上限，按需启动也不超出此配置。 */
  mutable std::mutex mutex_;       /**< 串行保护任务队列、线程所有权与 closed 发布。 */
  std::unique_ptr<worker_node_t[]>
      workers_;           /**< 构造时分配地址固定的节点，submit 不再分配唤醒状态。 */
  worker_node_t* idle_{}; /**< 由同一把锁保护的空闲线程 LIFO 链；任务队列仍遵循 FIFO。 */
  std::deque<::faio::MoveOnlyFunction<void()>>
      jobs_;                              /**< 已接纳、尚未领取的 FIFO 任务，队列持有其所有权。 */
  std::vector<std::jthread> threads_;     /**< 构造时预留容量，close 移出锁外统一 join。 */
  std::unique_ptr<ElasticState> elastic_; /**< 仅为弹性池分配，状态与队列由同一互斥锁保护。 */
  reserved_work_t* reserved_head_{};
  reserved_work_t* reserved_tail_{};
  std::size_t reserved_count_{};
  std::size_t reserved_lanes_{};
  bool prefer_reserved_{true};
  bool closed_{}; /**< 在同一把锁内标记停止接纳任务；已接纳的任务仍须排空。 */
};

/** @brief 一份资源关闭额度同时保留原服务的执行通道。 */
class ReservedLane {
 public:
  ReservedLane() = default;

  explicit ReservedLane(std::shared_ptr<Service> value) : service_(std::move(value)) {
    service_->retain_reserved_lane();
  }

  ReservedLane(const ReservedLane&) = delete;
  ReservedLane& operator=(const ReservedLane&) = delete;

  ReservedLane(ReservedLane&& other) noexcept : service_(std::move(other.service_)) {}

  ReservedLane& operator=(ReservedLane&& other) noexcept {
    if (this != &other) {
      reset();
      service_ = std::move(other.service_);
    }
    return *this;
  }

  ~ReservedLane() { reset(); }

  explicit operator bool() const noexcept { return static_cast<bool>(service_); }

 private:
  void reset() noexcept {
    if (service_) {
      auto held = std::move(service_);
      held->release_reserved_lane();
    }
  }

  std::shared_ptr<Service> service_;
};

/** @brief 显式对象参数保留具体 Service，提交调用在编译期解析。 */
template <class Derived>
class ServiceApi {
 public:
  /** @brief 尝试提交工作并报告容量不足。 */
  template <class F>
    requires std::invocable<std::decay_t<F>&> && std::constructible_from<std::decay_t<F>, F&&>
  Expected<void> try_submit(this const Derived& self, F&& job) noexcept {
    auto* service = self.native_handle();
    if (!service)
      return std::unexpected{make_error(ECANCELED)};
    return service->try_submit(std::forward<F>(job));
  }

  /** @brief 读取已启动的阻塞线程数量。 */
  std::size_t started_threads(this const Derived& self) noexcept {
    auto* service = self.native_handle();
    return service ? service->started_threads() : 0;
  }
};

/**  @brief 具体服务类型的引用；共享租约和显式外部借用各自遵守相应的生命周期约定。 */
template <class ServiceT>
class BasicServiceRef : public ServiceApi<BasicServiceRef<ServiceT>> {
 public:
  using ServiceType = ServiceT;
  /** @brief 构造静态服务引用。 */
  BasicServiceRef() = default;

  /** @brief 构造静态服务引用。 */
  explicit BasicServiceRef(std::shared_ptr<ServiceType> service) noexcept
      : service_(std::move(service)) {}

  /** @brief 构造静态服务引用。 */
  explicit BasicServiceRef(ServiceType& service) noexcept : borrowed_(std::addressof(service)) {}

  /** @brief 判断是否持有有效状态。 */
  explicit operator bool() const noexcept { return native_handle() != nullptr; }

  /** @brief 借用底层服务对象。 */
  ServiceType* native_handle() const noexcept { return service_ ? service_.get() : borrowed_; }

 private:
  std::shared_ptr<ServiceType> service_; /**< 持有服务租约，保证服务在异步任务执行期间存活。 */
  ServiceType* borrowed_{};              /**< 外部所有者必须存活到全部已接纳任务结束。 */
};

using ServiceRef = BasicServiceRef<Service>;
}  // namespace faio::blocking
