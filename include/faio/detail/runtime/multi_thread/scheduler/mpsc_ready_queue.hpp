/**
 * @file faio/detail/runtime/multi_thread/scheduler/mpsc_ready_queue.hpp
 * @brief 启动时分配、运行期容量固定的无锁 MPSC 不可窃取队列。
 */
#pragma once

#include "faio/detail/runtime/common/ready_reservation.hpp"
#include "faio/detail/runtime/multi_thread/scheduler/scq_index_ring.hpp"
#include <atomic>
#include <bit>
#include <cassert>
#include <coroutine>
#include <cstddef>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

namespace faio::runtime::detail {
/**
 * @brief 由 N 个负载槽、位图空闲索引池和保存已发布索引的 SCQ 环组成。
 * @details 运行期不分配、不扩容。生产者先取得 free 索引，写完句柄后才发布；
 *          消费者先清空句柄，再归还空闲位；尚未发布的预留槽不阻塞其他就绪项。
 *          ready SCQ 容量是 2N（物理 4N 个固定元数据项），持有 payload 索引的
 *          并发生产者最多 N 个，加上唯一消费者，满足 SCQ 的并发数限制。
 *          try_push 不可接纳时返回 false，句柄仍归调用者。
 */
template <std::size_t DefaultCapacity = 256>
class MpscReadyQueue {
  using ReservationPhase = ReadyReservationStorage::ReservationPhase;
  static_assert(std::atomic<bool>::is_always_lock_free);

  /** @brief 有界就绪队列的槽位存储。 */
  class Storage : public ReadyReservationStorage {
   public:
    /** @brief 构造有界就绪队列的槽位存储。 */
    explicit Storage(std::size_t count)
        : ReadyReservationStorage(count), ready_indices_(count * 2) {}

    /** @brief 发布就绪任务。 */
    void publish(std::size_t index, std::coroutine_handle<> handle, bool local = false) noexcept {
      handles_[index] = handle;
      bool empty_hint = false;
      if (local && !lookahead_
          && has_ready_.compare_exchange_strong(
              empty_hint, true, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        lookahead_ = index;
        return;
      }
      ready_indices_.push(index);
      has_ready_.store(true, std::memory_order_release);
    }

    /** @brief 将就绪任务写入预留槽位。 */
    bool publish_reserved(std::size_t index,
                          std::coroutine_handle<> handle,
                          bool local = false) noexcept {
      if (!handle || !accepting_.load(std::memory_order_acquire))
        return false;
      auto expected = ReservationPhase::RESERVED;
      auto& record = reservations_[index];
      if (!record.phase_.compare_exchange_strong(expected,
                                                 ReservationPhase::QUEUED,
                                                 std::memory_order_acq_rel,
                                                 std::memory_order_relaxed))
        return false;
      record.users_.fetch_add(1, std::memory_order_relaxed);
      publish(index, handle, local);
      return true;
    }

    /** @brief 尝试领取一个就绪任务。 */
    std::optional<std::coroutine_handle<>> try_pop() noexcept {
      if (!lookahead_ && !has_ready_.load(std::memory_order_acquire))
        return std::nullopt;
      if (!lookahead_)
        refill();
      if (!lookahead_)
        return std::nullopt;
      const auto index = *std::exchange(lookahead_, std::nullopt);
      const auto handle = std::exchange(handles_[index], std::coroutine_handle<>{});
      if (reserved_[index]) {
        reservations_[index].phase_.store(ReservationPhase::CONSUMED, std::memory_order_release);
        release_reservation(index);
      } else {
        free_indices_.push(index);
      }
      refill();
      return handle;
    }

    /** @brief 从就绪索引环补充预读索引，未取得索引时更新并复查就绪提示。 */
    void refill() noexcept {
      assert(!lookahead_);
      lookahead_ = ready_indices_.try_pop();
      if (lookahead_)
        return;
      has_ready_.exchange(false, std::memory_order_acq_rel);
      lookahead_ = ready_indices_.try_pop();
      if (lookahead_)
        has_ready_.store(true, std::memory_order_release);
    }

    ScqIndexRing<true> ready_indices_;
    alignas(128) std::atomic<bool> accepting_{true};
    alignas(128) std::atomic<bool> has_ready_{};
    alignas(128) std::optional<std::size_t> lookahead_;
  };

 public:
  using Reservation = ReadyReservation<DefaultCapacity>;

  /** @brief 构造有界多生产者就绪任务队列。 */
  explicit MpscReadyQueue(std::size_t capacity = DefaultCapacity)
      : state_(std::make_shared<Storage>(checked_capacity(capacity))) {}

  /** @brief 禁止复制构造有界多生产者就绪任务队列。 */
  MpscReadyQueue(const MpscReadyQueue&) = delete;
  /** @brief 禁止复制赋值。 */
  MpscReadyQueue& operator=(const MpscReadyQueue&) = delete;
  /** @brief 禁止移动构造有界多生产者就绪任务队列。 */
  MpscReadyQueue(MpscReadyQueue&&) = delete;
  /** @brief 禁止移动赋值。 */
  MpscReadyQueue& operator=(MpscReadyQueue&&) = delete;

  /** @brief 销毁有界多生产者就绪任务队列。 */
  ~MpscReadyQueue() {
    state_->accepting_.store(false, std::memory_order_release);
    while (state_->try_pop()) {
    }
  }

  /** @brief 预留后续恢复或提交所需容量。 */
  Reservation reserve() noexcept {
    auto* state = state_.get();
    if (!state->accepting_.load(std::memory_order_acquire))
      return {};
    const auto index = state->free_indices_.try_pop();
    if (!index)
      return {};
    auto& record = state->reservations_[*index];
    record.keepalive_ = state_;
    record.phase_.store(ReservationPhase::RESERVED, std::memory_order_relaxed);
    record.users_.store(1, std::memory_order_relaxed);
    state->reserved_[*index] = true;
    return Reservation{state, *index};
  }

  /** @brief 尝试向有界队列发布一个就绪任务。 */
  bool try_push(std::coroutine_handle<> handle) noexcept {
    auto* state = state_.get();
    if (!handle || !state->accepting_.load(std::memory_order_acquire))
      return false;
    const auto index = state->free_indices_.try_pop();
    if (!index)
      return false;
    state->publish(*index, handle);
    return true;
  }

  /** @brief 尝试向所属线程发布一个就绪任务。 */
  bool try_push_local(std::coroutine_handle<> handle) noexcept {
    auto* state = state_.get();
    if (!handle || !state->accepting_.load(std::memory_order_acquire))
      return false;
    const auto index = state->free_indices_.try_pop();
    if (!index)
      return false;
    state->publish(*index, handle, true);
    return true;
  }

  /** @brief 向队列发布一个就绪任务。 */
  void push(std::coroutine_handle<> handle) {
    if (!handle)
      throw std::invalid_argument("不可窃取队列不能接收空协程句柄");
    if (!try_push(handle))
      throw std::overflow_error("不可窃取队列已满或暂不可接纳");
  }

  /** @brief 向所属线程队列发布一个就绪任务。 */
  void push_local(std::coroutine_handle<> handle) {
    if (!handle)
      throw std::invalid_argument("不可窃取队列不能接收空协程句柄");
    if (!try_push_local(handle))
      throw std::overflow_error("不可窃取队列已满或暂不可接纳");
  }

  /** @brief 尝试领取一个就绪任务。 */
  std::optional<std::coroutine_handle<>> try_pop() noexcept { return state_->try_pop(); }

  /** @brief 判断存储或队列是否为空。 */
  bool empty() const noexcept { return !state_->has_ready_.load(std::memory_order_acquire); }

  /** @brief 读取固定存储容量。 */
  std::size_t capacity() const noexcept { return state_->capacity; }

  /** @brief 检查容量配置并返回有效值。 */
  static std::size_t checked_capacity(std::size_t capacity) {
    if (capacity < 2 || !std::has_single_bit(capacity) || capacity > (std::size_t{1} << 29))
      throw std::invalid_argument("不可窃取队列容量必须是 2..2^29 范围内的 2 的幂");
    return capacity;
  }

 private:
  friend class MpscReadyQueueTestAccess;
  friend class ReadyReservation<DefaultCapacity>;
  std::shared_ptr<Storage> state_;
};

/** @brief 发布任务与检查所属队列需要 storage 的完整定义；生命周期管理本身仅依赖轻量的基础头文件。 */
template <std::size_t DefaultCapacity>
bool ReadyReservation<DefaultCapacity>::belongs_to(
    const MpscReadyQueue<DefaultCapacity>& queue) const noexcept {
  return state_ == queue.state_.get();
}

/** @brief 发布就绪任务。 */
template <std::size_t DefaultCapacity>
bool ReadyReservation<DefaultCapacity>::publish(std::coroutine_handle<> handle) const noexcept {
  using Storage = typename MpscReadyQueue<DefaultCapacity>::Storage;
  return state_ && static_cast<Storage*>(state_)->publish_reserved(index_, handle);
}

/** @brief 向所属工作线程发布就绪任务。 */
template <std::size_t DefaultCapacity>
bool ReadyReservation<DefaultCapacity>::publish_local(
    std::coroutine_handle<> handle) const noexcept {
  using Storage = typename MpscReadyQueue<DefaultCapacity>::Storage;
  return state_ && static_cast<Storage*>(state_)->publish_reserved(index_, handle, true);
}
}  // namespace faio::runtime::detail
