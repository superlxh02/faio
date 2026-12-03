/**
 * @file faio/detail/io/protocol/completion.hpp
 * @brief 具体完成节点与单指针静态借用；结果发布不保存函数指针。
 */
#pragma once
#include "faio/detail/common/error.hpp"
#include "faio/detail/coroutine/scheduler/resume_target.hpp"
#include <atomic>
#include <concepts>
#include <coroutine>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <utility>

namespace faio::io::detail {
/** @brief 启动入口交出的执行责任，和最终完成值分别解释。 */
enum class StartDisposition : std::uint8_t { NOT_STARTED, COMPLETED, PENDING, REJECTED };

/** @brief 持有协程帧的通知协程，初始状态为挂起；发布者领取后恢复或销毁一次。 */
class CompletionNotification {
 public:
  /** @brief 协程返回值与挂起协议。 */
  class promise_type {
   public:
    /** @brief 创建协程返回对象。 */
    CompletionNotification get_return_object() noexcept {
      return CompletionNotification{std::coroutine_handle<promise_type>::from_promise(*this)};
    }

    /** @brief 协程创建后保持挂起，等待显式启动。 */
    std::suspend_always initial_suspend() const noexcept { return {}; }

    /** @brief 完成后直接销毁协程帧。 */
    std::suspend_never final_suspend() const noexcept { return {}; }

    /** @brief 标记无返回值协程完成。 */
    void return_void() const noexcept {}

    /** @brief 未捕获异常时终止进程。 */
    void unhandled_exception() const noexcept { std::terminate(); }
  };

  /** @brief 构造完成通知状态。 */
  explicit CompletionNotification(std::coroutine_handle<> handle) noexcept : handle_(handle) {}

  /** @brief 禁止复制构造完成通知状态。 */
  CompletionNotification(const CompletionNotification&) = delete;

  /** @brief 移动构造完成通知状态。 */
  CompletionNotification(CompletionNotification&& other) noexcept
      : handle_(std::exchange(other.handle_, {})) {}

  /** @brief 销毁完成通知状态。 */
  ~CompletionNotification() {
    if (handle_)
      handle_.destroy();
  }

  /** @brief 转出完成通知协程句柄。 */
  std::coroutine_handle<> release() noexcept { return std::exchange(handle_, {}); }

 private:
  std::coroutine_handle<> handle_;
};

/** @brief 域只借用此具体节点；完成后可以立即销毁整个消费者。 */
class CompletionState {
 public:
  std::atomic<unsigned char> gate_{0}; /**< 挂起登记、已挂起或已完成的状态。 */

  /** @brief 构造 I/O 完成状态。 */
  CompletionState() = default;
  /** @brief 禁止复制构造 I/O 完成状态。 */
  CompletionState(const CompletionState&) = delete;
  /** @brief 禁止复制赋值。 */
  CompletionState& operator=(const CompletionState&) = delete;

  /** @brief 销毁 I/O 完成状态。 */
  ~CompletionState() {
    if (notification_)
      notification_.destroy();
  }

  /** @brief 建立操作挂起登记。 */
  template <class S>
  void arm(::faio::BasicSchedulerRef<S> scheduler, std::coroutine_handle<> continuation) {
    arm(::faio::detail::capture_resume_target(scheduler), continuation);
  }

  /** @brief 建立操作挂起登记。 */
  template <class S>
  void arm(::faio::detail::BasicResumeTarget<S> scheduler, std::coroutine_handle<> continuation) {
    if (notification_ || continuation_ || gate_.load(std::memory_order_relaxed) != 0)
      throw std::logic_error("completion node already armed");
    if constexpr (std::same_as<S, ::faio::DefaultScheduler>) {
      scheduler_ = scheduler;
      continuation_ = continuation;
    } else {
      auto notification = notify_scheduler(scheduler, continuation);
      notification_ = notification.release();
    }
  }

  /** @brief 先复制全部恢复数据再发布 gate；此后不再读取节点。 */
  void publish() noexcept {
    const auto scheduler = scheduler_;
    const auto continuation = continuation_;
    const auto notification = std::exchange(notification_, {});
    const auto previous = gate_.exchange(2, std::memory_order_acq_rel);
    if (notification) {
      if (previous == 1)
        notification.resume();
      else
        notification.destroy();
    } else if (previous == 1) {
      try {
        scheduler.schedule_io(continuation);
      } catch (...) {
        std::terminate();
      }
    }
  }

 protected:
  /** @brief 仅在域明确拒绝接纳后撤回登记，允许命名 awaiter 保留参数重试。 */
  void discard_unaccepted() noexcept {
    if (auto notification = std::exchange(notification_, {}))
      notification.destroy();
    scheduler_ = {};
    continuation_ = {};
    gate_.store(0, std::memory_order_relaxed);
  }

  /** @brief 领取完成结果。 */
  void receive(CompletionNotification notification) {
    if (notification_ || gate_.load(std::memory_order_relaxed) == 1)
      throw std::logic_error("completion receiver already pending");
    notification_ = notification.release();
    gate_.store(1, std::memory_order_relaxed);
  }

 private:
  /** @brief 通知调度器存在可执行工作。 */
  template <class S>
  static CompletionNotification notify_scheduler(::faio::detail::BasicResumeTarget<S> scheduler,
                                                 std::coroutine_handle<> continuation) {
    scheduler.schedule_io(continuation);
    co_return;
  }

  ::faio::detail::ResumeTarget scheduler_;
  std::coroutine_handle<> continuation_{};
  std::coroutine_handle<> notification_{};
};

/** @brief 具体操作独占的结果和挂起握手，结果在发布之前提交一次。 */
template <class T>
class CompletionTicket : public CompletionState {
 public:
  /** @brief 保存已解码的具体值，尚不通知等待者。 */
  void store_result(Expected<T> result) noexcept { result_ = std::move(result); }

  /** @brief 挂起握手完成后读取具体操作结果。 */
  const Expected<T>& completion_result() const noexcept { return result_; }

 private:
  Expected<T> result_{};
};

/** @brief I/O 完成通知接口。 */
template <class Derived>
class CompletionApi {
 public:
  /** @brief 发布已准备的结果或任务。 */
  template <class... Args>
  void publish(this const Derived& self, Args&&... args) noexcept {
    if (auto* node = self.native_handle())
      node->publish(std::forward<Args>(args)...);
  }
};

/** @brief 指向单个具体节点的指针；没有 consumer 擦除或 publish 操作表。 */
template <class Node>
class BasicCompletionRef : public CompletionApi<BasicCompletionRef<Node>> {
 public:
  /** @brief 构造静态完成服务引用。 */
  BasicCompletionRef() = default;

  /** @brief 构造静态完成服务引用。 */
  explicit BasicCompletionRef(Node& node) noexcept : node_(&node) {}

  /** @brief 将具体接收器借用收窄为仅通知的完成目标。 */
  template <class Other>
    requires std::derived_from<Other, Node>
  BasicCompletionRef(BasicCompletionRef<Other> other) noexcept : node_(other.native_handle()) {}

  /** @brief 判断是否持有有效状态。 */
  explicit operator bool() const noexcept { return node_ != nullptr; }

  /** @brief 借用具体完成节点。 */
  Node* native_handle() const noexcept { return node_; }

 private:
  Node* node_{};
};

using CompletionTarget = BasicCompletionRef<CompletionState>;

/** @brief 原始二元结果只供旧消费者桥接，普通操作使用具体 ticket。 */
struct legacy_completion_result_t {
  std::int64_t result_{};
  std::uint64_t transferred_{};
};

/**
 * @brief 普通消费者的类型化适配；Consumer::complete 在通知协程中静态调用。
 * 每个 pending operation 独占一个节点；target 重复登记在发布前抛出 logic_error。
 * Consumer 和本节点覆盖接纳后的唯一发布；complete 可以销毁两者。
 */
template <class Consumer, class T = legacy_completion_result_t>
class CompletionReceiver : public CompletionTicket<T> {
 public:
  /** @brief 构造具体消费者的完成接收器。 */
  explicit CompletionReceiver(Consumer& consumer) noexcept : consumer_(&consumer) {}

  /** @brief 取得协程恢复目标。 */
  BasicCompletionRef<CompletionReceiver> target() {
    this->receive(notify(consumer_, this));
    return BasicCompletionRef<CompletionReceiver>{*this};
  }

  using CompletionState::publish;

  /** @brief 直接交付具体结果，通知后不再读取接收器。 */
  void publish(Expected<T> result) noexcept {
    this->store_result(std::move(result));
    CompletionState::publish();
  }

  /** @brief 保留旧 complete(result, progress) 消费者的显式桥接。 */
  void publish(std::int64_t result, std::uint64_t transferred) noexcept
    requires std::same_as<T, legacy_completion_result_t>
  {
    this->store_result(legacy_completion_result_t{result, transferred});
    CompletionState::publish();
  }

 private:
  /** @brief 向等待消费者交付完成结果。 */
  static CompletionNotification notify(Consumer* consumer, CompletionReceiver* node) {
    const auto result = node->completion_result();
    if constexpr (std::same_as<T, legacy_completion_result_t>)
      consumer->complete(result->result_, result->transferred_);
    else
      consumer->complete(result);
    co_return;
  }

  Consumer* consumer_;
};
}  // namespace faio::io::detail
