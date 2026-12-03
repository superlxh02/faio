/**
 * @file faio/detail/sync/barrier.hpp
 * @brief 可取消协程屏障。
 */
#ifndef FAIO_DETAIL_SYNC_BARRIER_HPP
#define FAIO_DETAIL_SYNC_BARRIER_HPP

#include "faio/detail/coroutine/context/current_context.hpp"
#include "faio/detail/common/cancellation.hpp"
#include "faio/detail/coroutine/wait/queue.hpp"
#include <cstddef>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>

namespace faio::sync {
/** @brief 可重复使用的 N 方屏障。最后到达的参与者切换到下一轮，并批量唤醒本轮等待者。 */
template <class S = DefaultScheduler>
class BasicBarrier {
 public:
  /** @brief 构造协程屏障。 */
  explicit BasicBarrier(std::ptrdiff_t participants)
      : participants_(participants), remaining_(participants) {
    if (participants <= 0)
      throw std::invalid_argument("barrier 参与者必须大于零");
  }

  /** @brief 禁止复制构造协程屏障。 */
  BasicBarrier(const BasicBarrier&) = delete;

  /** @brief 禁止复制赋值。 */
  BasicBarrier& operator=(const BasicBarrier&) = delete;

  /** @brief 屏障等待器。 */
  class Awaiter {
   public:
    BasicBarrier& self_;            /**< 借用所属屏障；屏障在回调或等待期间不得移动或销毁。 */
    detail::BasicWaitNode<S> node_; /**< 内嵌的屏障等待节点，从入队到完成交接期间不得移动。 */

    /** @brief 协作取消回调。 */
    class cancel_callback {
     public:
      BasicBarrier* self_; /**< 借用所属屏障；屏障在回调或等待期间不得移动或销毁。 */
      detail::BasicWaitNode<S>*
          node_; /**< 借用正在等待的帧内节点，回调注销与完成交接前必须保持有效。 */

      void operator()() const noexcept {
        detail::BasicWaitNode<S>* others{};
        {
          std::lock_guard lock(self_->mutex_);
          if (!node_->queued_)
            return;
          self_->waiters_.remove(node_);
          self_->broken_ = true;
          others = self_->waiters_.take_all();
        }
        node_->cancel();
        detail::cancel_all(others);
      }
    };

    std::optional<std::stop_callback<cancel_callback>>
        callback_; /**< 按需就地保存的停止回调，析构时注销并等待在途回调结束。 */

    /** @brief 构造屏障等待器。 */
    explicit Awaiter(BasicBarrier& value) : self_(value) {}

    /** @brief 移动屏障等待器。 */
    Awaiter(Awaiter&& other) noexcept : self_(other.self_), node_(std::move(other.node_)) {}

    /** @brief 禁止复制屏障等待器。 */
    Awaiter(const Awaiter&) = delete;

    /** @brief 检查等待条件是否已满足；返回 true 时，编译器跳过挂起登记。 */
    bool await_ready() const noexcept { return false; }

    /** @brief 登记恢复目标，并按等待协议交接挂起和完成责任。 */
    template <class Promise>
      requires detail::matching_wait_scheduler<S, Promise>
    bool await_suspend(std::coroutine_handle<Promise> h) {
      node_.capture(h);
      detail::BasicWaitNode<S>* nodes{};
      bool registered = false;
      {
        std::lock_guard lock(self_.mutex_);
        if (self_.broken_)
          throw OperationCancelled{};
        if (--self_.remaining_ == 0) {
          self_.remaining_ = self_.participants_;
          nodes = self_.waiters_.take_all();
        } else {
          self_.waiters_.push(&node_);
          registered = true;
        }
      }
      if (registered) {
        auto token = ::faio::detail::current_task_context().stop_token_;
        if (token.stop_possible())
          callback_.emplace(token, cancel_callback{&self_, &node_});
        return node_.try_suspend();
      }
      detail::wake_all(nodes);
      return false;
    }

    /** @brief 等待结束后检查取消状态。 */
    void await_resume() const {
      if (node_.cancelled())
        throw OperationCancelled{};
    }
  };

  /** @brief 登记本轮到达并等待全部参与者，取消时按屏障破坏协议处理。 */
  Awaiter arrive_and_wait() noexcept { return Awaiter{*this}; }

 private:
  std::mutex mutex_;                  /**< 串行保护屏障状态；调度和用户回调须在锁外执行。 */
  const std::ptrdiff_t participants_; /**< 屏障每一轮必须到达的固定参与者数量。 */
  std::ptrdiff_t remaining_;          /**< 当前轮尚未到达的参与人数，由屏障内部锁保护。 */
  bool broken_{};                     /**< 屏障是否因取消等原因被打破，等待者据此报告失败。 */
  detail::BasicWaitQueue<S>
      waiters_; /**< 不拥有节点的侵入式等待队列，节点由各等待者的协程帧保存。 */
};

using Barrier = BasicBarrier<>;
}  // namespace faio::sync
#endif
