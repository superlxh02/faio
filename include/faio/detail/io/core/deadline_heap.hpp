/**
 * @file faio/detail/io/core/deadline_heap.hpp
 * @brief 有界操作截止时间登记，按 token 撤销并批量交付到期项。
 */
#pragma once
#include "faio/detail/io/core/types.hpp"
#include <algorithm>
#include <chrono>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace faio::io::detail {
/** @brief 只为实际启用截止时间的操作保存堆项。 */
class DeadlineHeap {
  using Clock = std::chrono::steady_clock;

  struct entry_t {
   public:
    Clock::time_point time_;
    operation_token_t token_;
  };

  static constexpr std::size_t absent = std::numeric_limits<std::size_t>::max();

 public:
  explicit DeadlineHeap(std::size_t capacity) : positions_(capacity, absent) {
    entries_.reserve(capacity);
  }

  bool reserve() noexcept {
    std::lock_guard lock(mutex_);
    if (credits_ == positions_.size())
      return false;
    ++credits_;
    return true;
  }

  void release_reservation() noexcept {
    std::lock_guard lock(mutex_);
    --credits_;
  }

  void activate(operation_token_t token, Clock::time_point time) noexcept {
    std::lock_guard lock(mutex_);
    const auto index = entries_.size();
    entries_.push_back({time, token});
    positions_[slot(token)] = index;
    sift_up(index);
  }

  void erase(operation_token_t token) noexcept {
    std::lock_guard lock(mutex_);
    const auto index = slot(token);
    if (index >= positions_.size() || positions_[index] == absent)
      return;
    const auto position = positions_[index];
    if (entries_[position].token_ != token)
      return;
    remove(position);
  }

  std::optional<Clock::time_point> next() const noexcept {
    std::lock_guard lock(mutex_);
    return entries_.empty() ? std::optional<Clock::time_point>{} : entries_.front().time_;
  }

  std::size_t expired(std::span<operation_token_t> output) noexcept {
    std::lock_guard lock(mutex_);
    const auto now = Clock::now();
    std::size_t count = 0;
    while (count < output.size() && !entries_.empty() && entries_.front().time_ <= now) {
      output[count++] = entries_.front().token_;
      remove(0);
    }
    return count;
  }

 private:
  static std::size_t slot(operation_token_t token) noexcept {
    return static_cast<std::uint32_t>(token.value_) - 1;
  }

  void swap(std::size_t a, std::size_t b) noexcept {
    std::swap(entries_[a], entries_[b]);
    positions_[slot(entries_[a].token_)] = a;
    positions_[slot(entries_[b].token_)] = b;
  }

  void sift_up(std::size_t index) noexcept {
    while (index && entries_[index].time_ < entries_[(index - 1) / 2].time_) {
      const auto parent = (index - 1) / 2;
      swap(index, parent);
      index = parent;
    }
  }

  void sift_down(std::size_t index) noexcept {
    while (index * 2 + 1 < entries_.size()) {
      auto child = index * 2 + 1;
      if (child + 1 < entries_.size() && entries_[child + 1].time_ < entries_[child].time_)
        ++child;
      if (entries_[index].time_ <= entries_[child].time_)
        break;
      swap(index, child);
      index = child;
    }
  }

  void remove(std::size_t index) noexcept {
    positions_[slot(entries_[index].token_)] = absent;
    --credits_;
    if (index + 1 == entries_.size()) {
      entries_.pop_back();
      return;
    }
    entries_[index] = entries_.back();
    entries_.pop_back();
    positions_[slot(entries_[index].token_)] = index;
    if (index && entries_[index].time_ < entries_[(index - 1) / 2].time_)
      sift_up(index);
    else
      sift_down(index);
  }

  mutable std::mutex mutex_;
  std::vector<entry_t> entries_;
  std::vector<std::size_t> positions_;
  std::size_t credits_{};
};
}  // namespace faio::io::detail
