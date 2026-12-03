/**
 * @file faio/detail/fs/provider/file_service.hpp
 * @brief 固定文件服务租约上的原生与有界阻塞执行选择。
 */
#pragma once
#include "faio/detail/coroutine/task.hpp"
#include "faio/detail/blocking/call.hpp"
#include "faio/detail/io/awaiter/native_file.hpp"
#include "faio/detail/io/core/operation_result.hpp"
#include <concepts>
#include <cstdint>
#include <functional>
#include <type_traits>
#include <variant>

namespace faio::fs::detail {
#if (defined(__linux__) && (!defined(FAIO_HAS_IO_URING) || !FAIO_HAS_IO_URING)) \
    || defined(__APPLE__) || defined(__FreeBSD__)
inline constexpr bool native_file_provider = false;
#else
inline constexpr bool native_file_provider = true;
#endif
/** @brief 文件业务操作只接受对应的具体参数，关闭使用独立预留记录。 */
template <class Request>
concept native_file_parameters =
    io::detail::is_typed_request_v<Request> && Request::kind != io::detail::OperationKind::CLOSE;

/**
 * @brief 转换文件服务调用的结果，将 void 或整数结果统一为有符号 expected。
 * @tparam F 持有实际文件系统调用参数的可调用对象，仅在回退分支构造。
 */
template <class F, native_file_parameters Request>
class file_syscall {
 public:
  F fallback_; /**< 仅回退分支持有该函数；原生分支不创建服务任务。 */

  /** @brief 执行当前文件请求的同步回退调用。 */
  Expected<std::int64_t> operator()() {
    auto result = std::invoke(fallback_);
    if (!result)
      return std::unexpected{result.error()};
    if constexpr (std::is_void_v<typename decltype(result)::value_type>)
      return std::int64_t{0};
    else
      return static_cast<std::int64_t>(*result);
  }

  /** @brief 取消只保留当前操作的实际进度，原生句柄编号不代表传输数量。 */
  std::size_t completion_progress(const Expected<std::int64_t>& result) const noexcept {
    if (!result)
      return result.error().progress();
    return static_cast<std::size_t>(
        io::detail::OperationResultTraits<Request::kind>::progress(*result));
  }
};

/**
 *  @brief 文件服务在接纳前选择一次执行器，并持有该执行器直至交付结果。
 * @details 该对象没有协程帧，除原生请求外不创建额外任务或线程。variant 只保存
 * 选中的等待器，结果仍由原始 SQE/CQE 完成；仅在内核没有对应操作码时构造回退分支。
 */
template <class F, native_file_parameters Request>
class FileProviderService {
  using ServiceType = blocking::CallAwaiter<
      file_syscall<F, Request>>; /**< 承载该文件系统调用的类型化阻塞服务等待器。 */
  using NativeType = std::conditional_t<native_file_provider,
                                        decltype(io::native_file_op(std::declval<io::IoContext>(),
                                                                    std::declval<Request>())),
                                        std::monostate>;

 public:
  /**
   *  @brief 仅在提交前根据能力选择一次分支，已接纳请求返回错误时不会重新执行。
   * @param context 文件所属的固定服务租约，不读取恢复线程的 TLS。
   * @param request 当前操作的具体参数，fd 由外层活跃租约保护。
   * @param fallback 仅在原生操作码不可用时交给独立服务执行的系统调用。
   */
  FileProviderService(io::IoContext context, Request request, F fallback)
      : FileProviderService(
            std::move(context),
            [&request](F&) { return std::move(request); },
            std::move(fallback)) {}

  /**
   *  @brief 选择分支后才构造原生请求；两个分支共用一份独立持有的参数。
   * @details 工厂只在原生分支调用，可以把路径/向量移入稳定请求；fallback
   *          直接拥有原参数，不为未选择的原生分支复制描述符或字符串。
   */
  template <class MakeRequestType>
  FileProviderService(io::IoContext context, MakeRequestType make_request, F fallback) {
    if constexpr (native_file_provider) {
      if (io::supports_native(context, Request::kind)) {
        auto request = std::invoke(make_request, fallback);
        operation_.template emplace<1>(std::move(context), std::move(request), true);
        return;
      }
    }
    auto service = context.blocking();
    operation_.template emplace<2>(std::move(context),
                                   file_syscall<F, Request>{std::move(fallback)},
                                   std::move(service),
                                   true);
  }

  /** @brief 禁止复制此对象。 */
  FileProviderService(const FileProviderService&) = delete;

  /** @brief 转移尚未启动的服务状态和固定租约。 */
  FileProviderService(FileProviderService&&) = default;

  bool await_ready() const noexcept { return false; }

  template <class Promise>
  bool await_suspend(std::coroutine_handle<Promise> continuation) {
    return start(continuation);
  }

  Expected<std::int64_t> await_resume() { return result(); }

  /** @brief 创建成功后把预留关闭责任交给拥有型文件或目录状态。 */
  io::detail::OperationOwner take_result_cleanup() noexcept {
    return std::visit(
        [](auto& operation) -> io::detail::OperationOwner {
          if constexpr (requires { operation.take_result_cleanup(); })
            return operation.take_result_cleanup();
          return {};
        },
        operation_);
  }

  /**  @brief 直接委托所选等待器，不创建转发 task 或额外协程帧。 */
  template <class Promise>
  bool start(std::coroutine_handle<Promise> continuation) {
    return std::visit(
        [continuation](auto& operation) -> bool {
          if constexpr (std::same_as<std::remove_cvref_t<decltype(operation)>, std::monostate>)
            return false;
          else
            return operation.await_suspend(continuation);
        },
        operation_);
  }

  /**  @brief 读取已完成的原始结果，不再次提交请求或切换到回退路径。 */
  Expected<std::int64_t> result() {
    return std::visit(
        [](auto& operation) -> Expected<std::int64_t> {
          if constexpr (std::same_as<std::remove_cvref_t<decltype(operation)>, std::monostate>)
            return std::unexpected{make_error(EINVAL)};
          else
            return operation.await_resume();
        },
        operation_);
  }

  /** @brief 返回选中执行器的单次责任交接，不从错误码推测是否已经接纳。 */
  io::detail::StartDisposition start_disposition() const noexcept {
    return std::visit(
        [](const auto& operation) {
          if constexpr (std::same_as<std::remove_cvref_t<decltype(operation)>, std::monostate>)
            return io::detail::StartDisposition::NOT_STARTED;
          else
            return operation.start_disposition();
        },
        operation_);
  }

 private:
  std::variant<std::monostate, NativeType, ServiceType> operation_; /**< 只拥有所选分支的状态。 */
};

}  // namespace faio::fs::detail
