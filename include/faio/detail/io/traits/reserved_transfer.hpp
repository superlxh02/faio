/**
 * @file faio/detail/io/traits/reserved_transfer.hpp
 * @brief 本库完整传输操作的内部方向租约入口标记。
 */
#pragma once
#include <concepts>
#include <type_traits>

namespace faio::io::detail {
struct reserved_read_exact_t {};

struct reserved_write_all_t {};
}  // namespace faio::io::detail
