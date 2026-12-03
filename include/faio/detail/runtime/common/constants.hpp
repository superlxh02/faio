/**
 * @file faio/detail/runtime/common/constants.hpp
 * @brief 调度队列与时间轮的固定容量，不引入运行时配置或格式化实现。
 */
#pragma once
#include <cstddef>

namespace faio::runtime::detail {
static inline constexpr std::size_t max_level{6uz};
static inline constexpr std::size_t slot_size{64uz};
/** @brief 槽位数量以 2 为底的对数。 */
static inline constexpr std::size_t slot_shift{6uz};
/** @brief 槽位索引的位掩码。 */
static inline constexpr std::size_t slot_mask{slot_size - 1uz};
static inline constexpr std::size_t local_queue_capacity{256uz};
}  // namespace faio::runtime::detail
