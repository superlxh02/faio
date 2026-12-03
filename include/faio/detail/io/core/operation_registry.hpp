/**
 * @file faio/detail/io/core/operation_registry.hpp
 * @brief 分片操作身份表；退役阻止新借用，交付返回后才归还容量。
 */
#pragma once
#include "faio/detail/io/core/operation_state.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <vector>

namespace faio::io::detail {
/** @brief 代际耗尽后永久退役，不能回绕并重新暴露旧身份。 */
constexpr std::optional<std::uint32_t> next_operation_generation(std::uint32_t current) noexcept {
  if (current == std::numeric_limits<std::uint32_t>::max())
    return std::nullopt;
  return current + 1;
}

/** @brief 身份槽和空闲链使用同一分片锁，不取得资源或后端锁。 */
class OperationRegistry {
  struct slot_t {
    OperationState* operation_{};
    std::uint32_t generation_{};
    bool allocated_{};
  };

  struct registry_stripe_t {
    mutable std::mutex mutex_;
    std::vector<std::uint32_t> free_;
  };

  static constexpr std::size_t stripe_count = 64;

 public:
  explicit OperationRegistry(std::size_t capacity) : slots_(capacity) {
    for (std::size_t stripe = 0; stripe < stripe_count; ++stripe) {
      auto& free = stripes_[stripe].free_;
      const auto count = capacity / stripe_count + (stripe < capacity % stripe_count);
      free.reserve(count);
      for (std::size_t index = stripe; index < capacity; index += stripe_count)
        free.push_back(static_cast<std::uint32_t>(index));
    }
  }

  OperationRegistry(const OperationRegistry&) = delete;
  OperationRegistry& operator=(const OperationRegistry&) = delete;

  operation_token_t insert(OperationState& operation,
                           const std::atomic<bool>& stopped,
                           bool allow_stopped,
                           int& error) noexcept {
    static thread_local const std::size_t preferred =
        std::hash<std::thread::id>{}(std::this_thread::get_id()) % stripe_count;
    for (std::size_t attempt = 0; attempt < stripe_count; ++attempt) {
      const auto stripe_index = (preferred + attempt) % stripe_count;
      auto& stripe = stripes_[stripe_index];
      std::lock_guard lock(stripe.mutex_);
      while (!stripe.free_.empty()) {
        const auto index = stripe.free_.back();
        auto& slot = slots_[index];
        const auto generation = next_operation_generation(slot.generation_);
        if (!generation) {
          stripe.free_.pop_back();
          continue;
        }
        if (!allow_stopped && stopped.load(std::memory_order_acquire)) {
          error = ECANCELED;
          return {};
        }
        stripe.free_.pop_back();
        operation.slot_ = index;
        slot.generation_ = *generation;
        operation.generation_ = *generation;
        operation.token_ = {(static_cast<std::uint64_t>(slot.generation_) << 32) | (index + 1)};
        operation.lifetime_.borrowers_.store(1, std::memory_order_relaxed);
        operation.lifetime_.retired_.store(false, std::memory_order_relaxed);
        slot.allocated_ = true;
        slot.operation_ = &operation;
        active_.fetch_add(1, std::memory_order_release);
        return operation.token_;
      }
    }
    error = EAGAIN;
    return {};
  }

  OperationState* pin(operation_token_t token) noexcept {
    const auto low = static_cast<std::uint32_t>(token.value_);
    if (!low || low > slots_.size())
      return nullptr;
    const auto index = low - 1;
    std::lock_guard lock(stripes_[index % stripe_count].mutex_);
    auto& slot = slots_[index];
    auto* operation = slot.operation_;
    if (!operation || slot.generation_ != static_cast<std::uint32_t>(token.value_ >> 32))
      return nullptr;
    operation->lifetime_.borrowers_.fetch_add(1, std::memory_order_relaxed);
    return operation;
  }

  void retire(OperationState& operation) noexcept {
    const auto index = operation.slot_;
    std::lock_guard lock(stripes_[index % stripe_count].mutex_);
    auto& slot = slots_[index];
    if (slot.operation_ != &operation || slot.generation_ != operation.generation_)
      std::terminate();
    slot.operation_ = nullptr;
  }

  void release(operation_token_t token) noexcept {
    const auto low = static_cast<std::uint32_t>(token.value_);
    if (!low || low > slots_.size())
      std::terminate();
    const auto index = low - 1;
    auto& stripe = stripes_[index % stripe_count];
    std::lock_guard lock(stripe.mutex_);
    auto& slot = slots_[index];
    if (!slot.allocated_ || slot.operation_
        || slot.generation_ != static_cast<std::uint32_t>(token.value_ >> 32))
      std::terminate();
    slot.allocated_ = false;
    if (next_operation_generation(slot.generation_))
      stripe.free_.push_back(index);
    active_.fetch_sub(1, std::memory_order_acq_rel);
  }

  std::size_t snapshot(std::size_t begin, std::span<operation_token_t> output) const noexcept {
    if (begin >= slots_.size())
      return 0;
    const auto end = begin + std::min(output.size(), slots_.size() - begin);
    std::size_t count = 0;
    for (std::size_t index = begin; index < end; ++index) {
      std::lock_guard lock(stripes_[index % stripe_count].mutex_);
      const auto& slot = slots_[index];
      if (slot.operation_)
        output[count++] = {(static_cast<std::uint64_t>(slot.generation_) << 32) | (index + 1)};
    }
    return count;
  }

  std::size_t capacity() const noexcept { return slots_.size(); }

  std::size_t active() const noexcept { return active_.load(std::memory_order_acquire); }

  bool empty() const noexcept { return active() == 0; }

 private:
  std::vector<slot_t> slots_;
  std::array<registry_stripe_t, stripe_count> stripes_;
  std::atomic<std::size_t> active_{};
};
}  // namespace faio::io::detail
