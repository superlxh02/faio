/**
 * @file faio/detail/runtime/timer/wheel.hpp
 * @brief 多级时间轮。
 */
#ifndef FAIO_DETAIL_RUNTIME_TIMER_WHEEL_HPP
#define FAIO_DETAIL_RUNTIME_TIMER_WHEEL_HPP

#include "faio/detail/common/static_math.hpp"
#include "faio/detail/runtime/common/constants.hpp"
#include "faio/detail/runtime/timer/task.hpp"
#include "faio/detail/log/logger.hpp"
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace faio::runtime::detail::timer {

/**
 * @brief 多级时间轮的通用模板，适用于 LEVEL >= 1。
 * 各层时间跨度如下：
 * LEVEL 0：底层，每槽 1 ms，覆盖 64 ms。
 * LEVEL 1：每槽覆盖 64 ms（一个 LEVEL-0 轮），总计 64*64 = 4096 ms，约 4 s。
 * LEVEL 2：每槽覆盖 4096 ms，总计 64^3 = 262144 ms，约 4.4 min。
 * LEVEL N：每槽覆盖 64^N ms，总计 64^(N+1) ms。
 * 每个非底层时间轮的槽位存储一个子时间轮指针。
 * 使用 bitmap (_slot_map) 加速非空槽位查找。
 */

template <std::size_t LEVEL>
class TimerWheel {
  static_assert(LEVEL >= 1, "LEVEL must be >= 1, use TimerWheel<0> specialization for level 0");

 public:
  using ChildWheel = TimerWheel<LEVEL - 1>;          /**< 子时间轮类型 */
  using ChildWheelPtr = std::unique_ptr<ChildWheel>; /**< 子时间轮指针 */

  static constexpr std::size_t child_span_ms =
      util::static_pow(slot_size, LEVEL); /**< 子层级一个完整轮的时间跨度（ms），等于 64^LEVEL */
  static constexpr std::size_t span_ms = util::static_pow(
      slot_size, LEVEL + 1uz); /**< 当前层级整个时间轮的总跨度（ms），等于 64^(LEVEL+1) */
  static constexpr std::size_t child_shift =
      slot_shift * LEVEL; /**< CHILD_SPAN_MS 的移位量：log2(CHILD_SPAN_MS) = SLOT_SHIFT * LEVEL */
  static constexpr std::size_t child_mask =
      child_span_ms - 1uz; /**< CHILD_SPAN_MS 的掩码：CHILD_SPAN_MS - 1 */

 public:
  /** @brief 构造分层时间轮。 */
  TimerWheel() = default;

  /**
   * @brief 由一个已有的子时间轮升级构造
   * @param child 要放入第0号槽位的子时间轮
   */
  explicit TimerWheel(ChildWheelPtr&& child) : slot_map_(1ull) {
    wheels_slots_[0] = std::move(child);
  }

  /** @brief 销毁分层时间轮。 */
  ~TimerWheel() = default;

  /** @brief 禁止复制构造分层时间轮。 */
  TimerWheel(const TimerWheel&) = delete;

  /** @brief 禁止复制赋值。 */
  TimerWheel& operator=(const TimerWheel&) = delete;

  /** @brief 移动构造分层时间轮。 */
  TimerWheel(TimerWheel&&) = default;

  /** @brief 移动赋值。 */
  TimerWheel& operator=(TimerWheel&&) = default;

 public:
  /**
   * @brief 添加定时器任务到合适的子时间轮槽位
   * @param task 待添加的定时器任务
   * @param interval 距当前位置的时间间隔（ms）
   */
  void add_task(std::unique_ptr<TimerTask>&& task, std::size_t interval) {
    auto slot_idx = interval >> child_shift;
    if (slot_idx >= slot_size) {
      faio::log::logger().error(
          "TimerWheel<{}>::add_task: interval {} exceeds wheel span, "
          "slot_idx={}, clamping to last slot",
          LEVEL,
          interval,
          slot_idx);
      slot_idx = slot_size - 1;
    }

    if (wheels_slots_[slot_idx] == nullptr) {
      wheels_slots_[slot_idx] = std::make_unique<ChildWheel>();
      slot_map_ |= (1ull << slot_idx);
    }

    auto child_interval = interval & child_mask;
    wheels_slots_[slot_idx]->add_task(std::move(task), child_interval);
  }

  /** @brief 只在所属 worker 的 timer poll 中清理取消项；非取消路径没有扫描成本。 */
  std::size_t prune_cancelled() {
    std::size_t removed = 0;
    for (std::size_t i = 0; i < slot_size; ++i) {
      if (!wheels_slots_[i])
        continue;
      removed += wheels_slots_[i]->prune_cancelled();
      if (wheels_slots_[i]->empty()) {
        wheels_slots_[i].reset();
        slot_map_ &= ~(1ull << i);
      }
    }
    return removed;
  }

  /**
   * @brief 从子时间轮中移除定时器任务
   * @param task 待移除的任务指针
   * @param interval 任务所在的时间间隔
   */
  void remove_task(TimerTask* task, std::size_t interval) {
    auto slot_idx = interval >> child_shift;
    if (slot_idx >= slot_size || wheels_slots_[slot_idx] == nullptr) {
      faio::log::logger().warn(
          "TimerWheel<{}>::remove_task: invalid slot {} or empty child wheel", LEVEL, slot_idx);
      return;
    }

    auto child_interval = interval & child_mask;
    wheels_slots_[slot_idx]->remove_task(task, child_interval);

    if (wheels_slots_[slot_idx]->empty()) {
      wheels_slots_[slot_idx].reset();
      slot_map_ &= ~(1ull << slot_idx);
    }
  }

  /**
   * @brief 递归处理子时间轮中的到期任务。
   * @param sink 所属线程的就绪接收端
   * @param count 已处理任务计数（累加）
   * @param remaining_ms 剩余需要处理的毫秒数
   */
  template <ready_sink SinkType>
  void handle_expired_tasks(SinkType& sink, std::size_t& count, std::size_t remaining_ms) {
    if (slot_map_ == 0 || remaining_ms == 0) {
      return;
    }

    auto full_slots = remaining_ms >> child_shift;
    auto partial_remaining = remaining_ms & child_mask;

    for (std::size_t i = 0; i < full_slots && i < slot_size; ++i) {
      if ((slot_map_ & (1ull << i)) == 0) {
        continue;
      }
      wheels_slots_[i]->handle_expired_tasks(sink, count, ChildWheel::span_ms);
      wheels_slots_[i].reset();
      slot_map_ &= ~(1ull << i);
    }

    if (partial_remaining > 0 && full_slots < slot_size) {
      if ((slot_map_ & (1ull << full_slots)) != 0) {
        wheels_slots_[full_slots]->handle_expired_tasks(sink, count, partial_remaining);

        if (wheels_slots_[full_slots]->empty()) {
          wheels_slots_[full_slots].reset();
          slot_map_ &= ~(1ull << full_slots);
        }
      }
    }
  }

  /**
   * @brief 获取最近到期任务的时间偏移（ms）
   * @return 距当前位置最近的任务的时间偏移
   */
  [[nodiscard]]
  auto next_deadline_time() const noexcept -> std::size_t {
    if (slot_map_ == 0) {
      return span_ms;
    }
    auto first_slot = static_cast<std::size_t>(std::countr_zero(slot_map_));

    auto child_deadline = wheels_slots_[first_slot]->next_deadline_time();
    return (first_slot << child_shift) + child_deadline;
  }

  /**
   * @brief 旋转时间轮：推进 start 个子时间轮的距离
   * 前 start 个槽位被丢弃，后面的前移
   * @param start 要推进的槽位数
   */
  void rotate(std::size_t start) {
    if (start == 0 || start >= slot_size) {
      return;
    }
    slot_map_ >>= start;
    for (std::size_t i = 0; i < slot_size - start; ++i) {
      wheels_slots_[i] = std::move(wheels_slots_[i + start]);
    }
    for (std::size_t i = slot_size - start; i < slot_size; ++i) {
      wheels_slots_[i].reset();
    }
  }

  /**
   * @brief 升级到更高层级的时间轮
   * 当前时间轮变为父时间轮第0个槽位的子轮
   * 仅当 LEVEL < MAX_LEVEL 时可用（最高层无法再升级）
   * @param me 当前时间轮的 unique_ptr（所有权转移）
   * @return 新创建的父时间轮
   */
  [[nodiscard]]
  auto level_up(std::unique_ptr<TimerWheel>&& me) -> std::unique_ptr<TimerWheel<LEVEL + 1>>
    requires(LEVEL < max_level)
  {
    faio::log::logger().trace("TimerWheel<{}>::level_up: upgrading to level {}", LEVEL, LEVEL + 1);
    return std::make_unique<TimerWheel<LEVEL + 1>>(std::move(me));
  }

  /**
   * @brief 降级到子时间轮
   * 取出第0号槽位的子时间轮并返回
   * @return 第0号子时间轮的 unique_ptr
   */
  [[nodiscard]]
  auto level_down() -> ChildWheelPtr {
    if (wheels_slots_[0] == nullptr) {
      return nullptr;
    }
    auto child = std::move(wheels_slots_[0]);
    slot_map_ &= ~1ull;
    faio::log::logger().trace(
        "TimerWheel<{}>::level_down: downgrading to level {}", LEVEL, LEVEL - 1);
    return child;
  }

  /**
   * @brief 判断是否可以降级
   * 条件：只有第0个槽位非空（或整个轮为空）
   */
  [[nodiscard]]
  auto can_level_down() const noexcept -> bool {
    return (slot_map_ & ~1ull) == 0;
  }

  /** @brief 判断当前时间轮是否为空 */
  [[nodiscard]]
  auto empty() const noexcept -> bool {
    return slot_map_ == 0;
  }

  /** @brief 取得槽位位图。 */
  [[nodiscard]]
  auto slot_map() const noexcept -> std::uint64_t {
    return slot_map_;
  }

 private:
  std::array<ChildWheelPtr, slot_size> wheels_slots_{}; /**< 子时间轮槽位数组 */
  std::uint64_t slot_map_{0}; /**< 位图：第 i 位为 1 表示 _wheels_slots[i] 非空 */
};

/**
 * @brief 最底层时间轮的 TimerWheel<0> 特化。
 * 每个槽位存储一个 TimerTask 单链表，直接承载定时器任务。
 * 共 SLOT_SIZE = 64 个槽位，每个槽位对应 1 ms。
 */

template <>
class TimerWheel<0uz> {
 public:
  using FatherWheel = TimerWheel<1uz>;                 /**< 父时间轮类型 */
  using FatherWheelPtr = std::unique_ptr<FatherWheel>; /**< 父时间轮指针 */

  static constexpr std::size_t span_ms =
      slot_size; /**< 最底层时间轮的跨度，共 SLOT_SIZE 个槽，每槽 1 ms，总计 64 ms。 */

 public:
  /** @brief 构造分层时间轮。 */
  TimerWheel() = default;

  /** @brief 销毁分层时间轮。 */
  ~TimerWheel() = default;

  /** @brief 禁止复制构造分层时间轮。 */
  TimerWheel(const TimerWheel&) = delete;

  /** @brief 禁止复制赋值。 */
  TimerWheel& operator=(const TimerWheel&) = delete;

  /** @brief 移动构造分层时间轮。 */
  TimerWheel(TimerWheel&&) = default;

  /** @brief 移动赋值。 */
  TimerWheel& operator=(TimerWheel&&) = default;

 public:
  /**
   * @brief 向指定时间间隔的槽位添加定时器任务
   * @param task 待添加的定时器任务（unique_ptr，所有权转移）
   * @param interval 从当前位置开始的时间间隔（ms），必须 < SLOT_SIZE
   */
  void add_task(std::unique_ptr<TimerTask>&& task, std::size_t interval) {
    auto slot_idx = interval & slot_mask;
    task->next_ = std::move(task_slots_[slot_idx]);
    task_slots_[slot_idx] = std::move(task);
    slot_map_ |= (1ull << slot_idx);
  }

  /** @brief 回收已取消的定时登记。 */
  std::size_t prune_cancelled() {
    std::size_t removed = 0;
    for (std::size_t i = 0; i < slot_size; ++i) {
      auto* link = &task_slots_[i];
      while (*link) {
        if ((*link)->cancelled()) {
          *link = std::move((*link)->next_);
          ++removed;
        } else {
          link = &(*link)->next_;
        }
      }
      if (!task_slots_[i])
        slot_map_ &= ~(1ull << i);
    }
    return removed;
  }

  /**
   * @brief 从指定槽位中移除定时器任务
   * @param task 待移除的任务指针（裸指针，用于查找匹配）
   * @param interval 任务所在的时间间隔
   */
  void remove_task(TimerTask* task, std::size_t interval) {
    auto slot_idx = interval & slot_mask;
    TimerTask* prev = nullptr;
    TimerTask* current = task_slots_[slot_idx].get();

    while (current != nullptr) {
      if (current == task) {
        if (prev == nullptr) {
          task_slots_[slot_idx] = std::move(current->next_);
        } else {
          prev->next_ = std::move(current->next_);
        }
        if (task_slots_[slot_idx] == nullptr) {
          slot_map_ &= ~(1ull << slot_idx);
        }
        return;
      }
      prev = current;
      current = current->next_.get();
    }
    faio::log::logger().warn(
        "TimerWheel<0>::remove_task: task not found in "
        "slot {}",
        slot_idx);
  }

  /**
   * @brief 处理到期任务：扫描 [0, remaining_ms) 范围内所有槽位，执行到期任务
   * @param sink 所属线程的就绪接收端，不依赖具体队列
   * @param count 已处理任务计数器（输出参数，累加）
   * @param remaining_ms 剩余需要处理的毫秒数
   */
  template <ready_sink SinkType>
  void handle_expired_tasks(SinkType& sink, std::size_t& count, std::size_t remaining_ms) {
    auto slots_to_scan = std::min(remaining_ms, slot_size);

    for (std::size_t i = 0; i < slots_to_scan; ++i) {
      if ((slot_map_ & (1ull << i)) == 0) {
        continue;
      }
      auto task_ptr = std::move(task_slots_[i]);
      slot_map_ &= ~(1ull << i);

      while (task_ptr != nullptr) {
        auto next = std::move(task_ptr->next_);
        task_ptr->execute(sink);
        ++count;
        task_ptr = std::move(next);
      }
    }
  }

  /**
   * @brief 取得最近到期任务相对于当前位置的时间偏移，单位为 ms。
   * @return 最近到期的槽位偏移；若无任务返回 SLOT_SIZE
   */
  [[nodiscard]]
  auto next_deadline_time() const noexcept -> std::size_t {
    if (slot_map_ == 0) {
      return slot_size;
    }
    return static_cast<std::size_t>(std::countr_zero(slot_map_));
  }

  /**
   * @brief 旋转时间轮：移除前 start 个槽位，将后面的槽位前移
   * 这个操作在父层级降级或推进时调用
   * @param start 要跳过的起始位置
   */
  void rotate(std::size_t start) {
    if (start == 0 || start >= slot_size) {
      return;
    }
    slot_map_ >>= start;
    for (std::size_t i = 0; i < slot_size - start; ++i) {
      task_slots_[i] = std::move(task_slots_[i + start]);
    }
    for (std::size_t i = slot_size - start; i < slot_size; ++i) {
      task_slots_[i].reset();
    }
  }

  /** @brief 判断当前时间轮是否为空 */
  [[nodiscard]]
  auto empty() const noexcept -> bool {
    return slot_map_ == 0;
  }

  /** @brief 取得槽位位图。 */
  [[nodiscard]]
  auto slot_map() const noexcept -> std::uint64_t {
    return slot_map_;
  }

  /**
   * @brief 升级到更高层级的时间轮
   * 当前 level-0 轮变为 level-1 轮的第0号子轮
   * @param me 当前时间轮的 unique_ptr（所有权转移）
   * @return 新创建的父时间轮（level-1）
   */
  [[nodiscard]]
  auto level_up(std::unique_ptr<TimerWheel>&& me) -> FatherWheelPtr {
    faio::log::logger().trace("TimerWheel<0>::level_up: upgrading to level 1");
    return std::make_unique<FatherWheel>(std::move(me));
  }

  /** @brief level-0 无法降级，始终返回 false */
  [[nodiscard]]
  auto can_level_down() const noexcept -> bool {
    return false;
  }

 private:
  std::array<std::unique_ptr<TimerTask>, slot_size>
      task_slots_{};          /**< 任务槽位数组，每个槽位是一个 TimerTask 链表头 */
  std::uint64_t slot_map_{0}; /**< 位图：第 i 位为 1 表示 _task_slots[i] 非空 */
};
}  // namespace faio::runtime::detail::timer
#endif
