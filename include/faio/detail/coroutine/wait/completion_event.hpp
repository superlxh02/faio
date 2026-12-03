/**
 * @file faio/detail/coroutine/wait/completion_event.hpp
 * @brief 一次性完成事件及等待链的原子发布实现。
 */
#ifndef FAIO_DETAIL_COROUTINE_WAIT_COMPLETION_EVENT_HPP
#define FAIO_DETAIL_COROUTINE_WAIT_COMPLETION_EVENT_HPP

#include "faio/detail/coroutine/wait/queue.hpp"
#include <cassert>
#include <utility>

namespace faio::detail {
/**
 * @brief 带记忆的一次性完成事件；完成等待不注册取消回调，也不从队列中撤回。
 * 节点只入队一次，notify 将整条链原子替换为永久完成标记，没有 ABA/回收重试。
 */
template <class S = DefaultScheduler>
class BasicCompletionEvent {
 public:
  /** @brief 完成事件的协程等待器。 */
  class Awaiter {
   public:
    BasicCompletionEvent& event_; /**< 借用目标事件，所属任务排空后才销毁。 */
    BasicWaitNode<S> node_;       /**< 帧内节点，沿用登记/挂起交接协议。 */

    /** @brief 构造完成事件等待器。 */
    explicit Awaiter(BasicCompletionEvent& target) noexcept : event_(target) {}

    /** @brief 构造完成事件等待器。 */
    Awaiter(BasicCompletionEvent& target, BasicResumeTarget<S> prepared) noexcept : event_(target) {
      node_.scheduler_ = std::move(prepared);
    }

    /** @brief 仅登记前移动；预留的控制槽随等待者转移，不重新申请容量。 */
    Awaiter(Awaiter&& other) noexcept : event_(other.event_) {
      assert(!other.node_.handle_ && other.node_.phase_.load(std::memory_order_relaxed) == 0);
      node_.scheduler_ = std::move(other.node_.scheduler_);
    }

    /** @brief 禁止复制完成事件等待器。 */
    Awaiter(const Awaiter&) = delete;
    /** @brief 禁止复制赋值。 */
    Awaiter& operator=(const Awaiter&) = delete;
    /** @brief 禁止移动赋值。 */
    Awaiter& operator=(Awaiter&&) = delete;

    /** @brief 检查等待是否已经满足；返回 true 时编译器跳过挂起登记。 */
    bool await_ready() const noexcept {
      return event_.waiters_.load(std::memory_order_acquire) == &completed;
    }

    /** @brief 登记恢复目标，并按当前等待协议交接挂起与完成责任。 */
    template <class Promise>
      requires matching_wait_scheduler<S, Promise>
    bool await_suspend(std::coroutine_handle<Promise> h) {
      if (node_.scheduler_)
        node_.handle_ = h;
      else
        node_.capture(h);
      auto* head = event_.waiters_.load(std::memory_order_acquire);
      for (;;) {
        if (head == &completed)
          return false;
        node_.next_ = head;
        if (event_.waiters_.compare_exchange_weak(
                head, &node_, std::memory_order_acq_rel, std::memory_order_acquire))
          break;
      }
      return node_.try_suspend();
    }

    /** @brief 完成等待，不返回值。 */
    void await_resume() const noexcept {}
  };

  /** @brief 创建当前完成条件的协程等待器，具体取消语义由所属原语决定。 */
  Awaiter wait() noexcept { return Awaiter{*this}; }

  /** @brief 结构化任务在启动子任务前预留排空所需的容量，避免清理阶段因队列已满而失败。 */
  Awaiter wait(BasicResumeTarget<S> prepared) noexcept {
    return Awaiter{*this, std::move(prepared)};
  }

  /** @brief 发布带记忆的一次性完成，并转交所有已登记等待者的恢复责任。 */
  void notify() {
    auto* nodes = waiters_.exchange(&completed, std::memory_order_acq_rel);
    if (nodes == &completed)
      return;
    BasicWaitNode<S>* ordered = nullptr;
    while (nodes) {
      auto* next = nodes->next_;
      nodes->next_ = ordered;
      ordered = nodes;
      nodes = next;
    }
    wake_all(ordered);
  }

 private:
  inline static BasicWaitNode<S>
      completed{}; /**< 仅使用地址作为完成身份，从不访问或修改这个节点的内容。 */
  std::atomic<BasicWaitNode<S>*> waiters_{
      nullptr}; /**< nullptr 空、节点链待完成、completed_ 已完成。 */
};

using CompletionEvent = BasicCompletionEvent<>;
}  // namespace faio::detail

#endif
