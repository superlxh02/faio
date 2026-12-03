/**
 * @file faio/detail/io/awaiter/native_file.hpp
 * @brief 具体文件操作的原生等待器。
 */
#pragma once
#include "faio/detail/io/awaiter/request.hpp"

namespace faio::io {
/**  @brief 查询固定后端支持的原生 opcode；不启动文件线程池或系统调用。 */
inline bool supports_native(const IoContext& context, detail::OperationKind kind) noexcept {
  return context && ::faio::io::detail::context_domain(context)->supports_native(kind);
}

/**
 * @brief 文件 provider 的原生桥接；外层 File 活跃租约保证原 fd 和负载在操作期间有效。
 * @details 裸 fd 不另行注册资源所有者；地址稳定的操作持有路径和 iovec 描述符。
 * 最终原生引用解除前不得恢复协程或复用 fd。
 */
template <class Request>
class NativeFileAwaiter
    : public detail::IoRegistrantAwaiter<NativeFileAwaiter<Request>,
                                         Request,
                                         detail::FileSubmission<Request::kind>> {
  using BaseType = detail::IoRegistrantAwaiter<NativeFileAwaiter<Request>,
                                               Request,
                                               detail::FileSubmission<Request::kind>>;

 public:
  /** @brief 构造原生文件请求等待器。 */
  NativeFileAwaiter(IoContext context, Request request, bool cancellable)
      : BaseType{std::move(request), std::move(context), cancellable} {
    this->submission_.set_cancellable(cancellable);
  }

  /**
   *  @brief 读取已发布的结果，同时保留负 errno 与实际完成的进度。
   * @details 调用前原生借用已经排空；这里不重试 syscall 或再生成关闭请求。
   */
  Expected<std::int64_t> await_resume() const noexcept {
    return detail::OperationResultTraits<Request::kind>::native_file_result(
        this->completion_result());
  }

  /** @brief 向文件状态移交原生创建操作预留的关闭责任。 */
  detail::OperationOwner take_result_cleanup() noexcept {
    if (auto* reserved = this->operation_.result_cleanup())
      return std::move(*reserved);
    return {};
  }
};

/** @brief 原生文件请求直接使用其具体参数类型。 */
template <class Request>
inline auto native_file_op(IoContext context, Request request, bool cancellable = true) {
  return NativeFileAwaiter<Request>{std::move(context), std::move(request), cancellable};
}

}  // namespace faio::io
