/**
 * @file faio/detail/io/core/operation_result.hpp
 * @brief 将原生执行结果转换为具体操作的值和错误进度。
 */
#pragma once
#include "faio/detail/io/core/resource_state.hpp"
#include "faio/detail/io/platform/error.hpp"
#include "faio/detail/io/protocol/typed_request.hpp"
#include <type_traits>

namespace faio::io::detail {
/** @brief 删除操作的成功计数，与传输字节数分别解释。 */
struct removed_entries_t {
  std::uint64_t count_{};
};

/** @brief 当前操作独有的结果类型、原生解码和错误进度。 */
template <OperationKind Kind>
class OperationResultTraits {
 public:
  static constexpr bool transfers_bytes =
      Kind == OperationKind::RECV || Kind == OperationKind::SEND || Kind == OperationKind::RECVFROM
      || Kind == OperationKind::SENDTO || Kind == OperationKind::RECVMSG
      || Kind == OperationKind::SENDMSG || Kind == OperationKind::SEND_ZC
      || Kind == OperationKind::SENDMSG_ZC || Kind == OperationKind::READ
      || Kind == OperationKind::WRITE || Kind == OperationKind::READV
      || Kind == OperationKind::WRITEV;
  static constexpr bool produces_handle =
      Kind == OperationKind::ACCEPT || Kind == OperationKind::ACCEPT_NOWAIT
      || Kind == OperationKind::OPEN || Kind == OperationKind::OPEN2
      || Kind == OperationKind::SOCKET;
  static constexpr bool socket_command =
      Kind == OperationKind::GETSOCKOPT || Kind == OperationKind::SETSOCKOPT
      || Kind == OperationKind::SOCKET_INQ || Kind == OperationKind::SOCKET_OUTQ;
  using Value = std::conditional_t<
      Kind == OperationKind::READY,
      Readiness,
      std::conditional_t<
          produces_handle,
          NativeDescriptor,
          std::conditional_t<
              Kind == OperationKind::UNLINKAT,
              removed_entries_t,
              std::conditional_t<transfers_bytes || socket_command, std::size_t, void>>>>;

  /** @brief 仅数据操作和已完成删除产生错误进度，READY 代际不进入进度。 */
  static std::uint64_t progress(std::int64_t result) noexcept {
    if constexpr (transfers_bytes)
      return result > 0 ? static_cast<std::uint64_t>(result) : 0;
    else if constexpr (Kind == OperationKind::UNLINKAT)
      return result == 0 ? 1 : 0;
    else
      return 0;
  }

  /** @brief 结果提交只转换当前操作，不重新执行系统调用。 */
  static Expected<Value> decode(const request_base_t& request,
                                std::int64_t result,
                                int cancellation_reason = 0,
                                const ResourceState* resource = nullptr) noexcept {
    (void)request;
    if (cancellation_reason)
      return std::unexpected{decode_io_error(cancellation_reason, progress(result))};
    if (result < 0)
      return std::unexpected{decode_io_error(static_cast<int>(-result))};
    if constexpr (Kind == OperationKind::READY)
      return Readiness{static_cast<std::uint32_t>(result),
                       resource ? resource->readiness_generation() : 0};
    else if constexpr (Kind == OperationKind::UNLINKAT)
      return removed_entries_t{1};
    else if constexpr (std::is_void_v<Value>)
      return {};
    else
      return static_cast<Value>(result);
  }

  /** @brief 旧 native-file 返回约定只在桥接边界编码。 */
  static Expected<std::int64_t> native_file_result(const Expected<Value>& result) noexcept {
    if (!result)
      return std::unexpected{result.error()};
    if constexpr (std::is_void_v<Value> || Kind == OperationKind::UNLINKAT)
      return 0;
    else if constexpr (Kind == OperationKind::READY)
      return static_cast<std::int64_t>(result->flags_);
    else
      return static_cast<std::int64_t>(*result);
  }
};

template <OperationKind Kind>
using OperationResult = typename OperationResultTraits<Kind>::Value;
}  // namespace faio::io::detail
