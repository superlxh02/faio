/**
 * @file faio/detail/fs/platform/linux/native_metadata.hpp
 * @brief 原生异步元数据请求。
 */
#pragma once
#include "faio/detail/fs/metadata.hpp"
#include "faio/detail/io/awaiter/native_file.hpp"
#include <fcntl.h>

namespace faio::fs::detail {
#if defined(__linux__)
/**
 *  @brief 原生 STATX 的类型化结果适配，无需子协程、服务任务或辅助线程。
 * @details 等待器自身持有输出结构，提交前移动不会遗留旧地址；仅在 await_suspend 中
 *          将固定的输出地址写入请求，直到最终 CQE 完成且取消排空前，该地址均保持有效。
 */
class NativeMetadataAwaiter : public io::detail::IoRegistrantAwaiter<
                                  NativeMetadataAwaiter,
                                  io::detail::TypedRequest<io::detail::OperationKind::STATX>,
                                  io::detail::FileSubmission<io::detail::OperationKind::STATX>> {
  using BaseType =
      io::detail::IoRegistrantAwaiter<NativeMetadataAwaiter,
                                      io::detail::TypedRequest<io::detail::OperationKind::STATX>,
                                      io::detail::FileSubmission<io::detail::OperationKind::STATX>>;

 public:
  /** @brief 建立元数据请求并固定原生输出存储。 */
  NativeMetadataAwaiter(io::IoContext context, int descriptor, std::string filename, int flags)
      : BaseType{request(descriptor, std::move(filename), flags), std::move(context)} {}

  /** @brief 转移等待器状态和资源租约。 */
  NativeMetadataAwaiter(NativeMetadataAwaiter&&) noexcept = default;

  /** @brief 禁止复制此对象。 */
  NativeMetadataAwaiter(const NativeMetadataAwaiter&) = delete;

  /**  @brief 在最终协程帧内确定 STATX 输出地址后，直接交给原生请求桥接流程。 */
  template <class Promise>
  bool await_suspend(std::coroutine_handle<Promise> continuation) {
    request_.buffer_ = &attributes_;
    return BaseType::await_suspend(continuation);
  }

  /**  @brief CQE 完成后，内核已不再借用输出内存；直接返回该快照，无需重新查询文件系统。 */
  Expected<FileMetadata> await_resume() const noexcept {
    const auto& result = this->completion_result();
    if (!result)
      return std::unexpected{result.error()};
    return FileMetadata{attributes_};
  }

 private:
  /** @brief 返回元数据等待器内部的原生请求。 */
  static io::detail::TypedRequest<io::detail::OperationKind::STATX> request(int descriptor,
                                                                            std::string filename,
                                                                            int flags) {
    io::detail::TypedRequest<io::detail::OperationKind::STATX> value;
    value.fd_ = descriptor;
    value.path_ = std::move(filename);
    value.flags_ = flags;
    value.argument_ = STATX_BASIC_STATS;
    return value;
  }

  struct statx attributes_{}; /**< CQE 完成前唯一的输出位置，其内存不随 SQ/CQ 节点移动。 */
};
#endif
}  // namespace faio::fs::detail
