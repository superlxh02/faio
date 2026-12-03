/**
 * @file faio/detail/fs/provider/file_request.hpp
 * @brief 文件请求路由。
 */
#pragma once

#include "faio/detail/coroutine/task.hpp"
#include "faio/detail/blocking/call.hpp"
#include "faio/detail/fs/provider/file_service.hpp"
#include <concepts>
#include <cstdint>
#include <functional>
#include <optional>
#include <type_traits>
#include <variant>

namespace faio::fs::detail {
/** @brief 协程适配只委托窄文件服务，不判断原生能力或重新选择执行方式。 */
template <class F, native_file_parameters Request>
class FileRequestAwaiter {
 public:
  FileRequestAwaiter(io::IoContext context, Request request, F fallback)
      : service_(std::move(context), std::move(request), std::move(fallback)) {}

  template <class MakeRequestType>
  FileRequestAwaiter(io::IoContext context, MakeRequestType make_request, F fallback)
      : service_(std::move(context), std::move(make_request), std::move(fallback)) {}

  FileRequestAwaiter(const FileRequestAwaiter&) = delete;
  FileRequestAwaiter(FileRequestAwaiter&&) = default;

  bool await_ready() const noexcept { return false; }

  template <class Promise>
  bool await_suspend(std::coroutine_handle<Promise> continuation) {
    return service_.start(continuation);
  }

  Expected<std::int64_t> await_resume() { return service_.result(); }

  io::detail::StartDisposition start_disposition() const noexcept {
    return service_.start_disposition();
  }

 private:
  FileProviderService<F, Request> service_;
};

/**  @brief 返回直接等待文件操作的等待器，原生路径不会调用 fallback。 */
template <native_file_parameters Request, class F>
auto execute_file_request(io::IoContext context, Request request, F fallback) {
  return FileRequestAwaiter<F, Request>{
      std::move(context), std::move(request), std::move(fallback)};
}

/**
 *  @brief 参数对象同时描述原生请求和回退调用，选择分支前无需创建第二份参数。
 * @details native_parameters() 只处理参数，operator() 仅在文件服务中执行系统调用。
 */
template <class Operation>
  requires requires(Operation& operation) {
    { std::move(operation).native_parameters() };
    requires native_file_parameters<decltype(std::move(operation).native_parameters())>;
  }
auto execute_file_request(io::IoContext context, Operation operation) {
  using RequestType = decltype(std::move(operation).native_parameters());
  return FileRequestAwaiter<Operation, RequestType>{
      std::move(context),
      [](Operation& parameters) { return std::move(parameters).native_parameters(); },
      std::move(operation)};
}

/**  @brief 将文件操作返回的原生有符号结果转换为字节数；负值须先由协程桥接逻辑转换为 Error。 */
inline Expected<std::size_t> file_byte_count(Expected<std::int64_t> result) {
  if (!result)
    return std::unexpected{result.error()};
  if (*result < 0)
    return std::unexpected{make_error(EIO)};
  return static_cast<std::size_t>(*result);
}

/**
 *  @brief 直接适配单块文件 I/O 的结果，无需为整数转换创建转发协程帧。
 * @details 参数错误和空缓冲区立即完成；只有有效的非空请求才构造 provider。
 */
template <class Operation>
class FileByteAwaiter {
  using RequestType = decltype(std::declval<Operation&&>().native_parameters());

 public:
  /** @brief 包装文件请求并交付字节数结果。 */
  explicit FileByteAwaiter(Expected<std::size_t> result) : immediate_(std::move(result)) {}

  /** @brief 包装文件请求并交付字节数结果。 */
  FileByteAwaiter(io::IoContext context, Operation operation) {
    operation_.emplace(
        std::move(context),
        [](Operation& parameters) { return std::move(parameters).native_parameters(); },
        std::move(operation));
  }

  /** @brief 检查等待条件是否已满足；返回 true 时，编译器跳过挂起登记。 */
  bool await_ready() const noexcept { return !operation_; }

  /** @brief 登记恢复目标，并按等待协议交接挂起和完成责任。 */
  template <class Promise>
  bool await_suspend(std::coroutine_handle<Promise> continuation) {
    return operation_->await_suspend(continuation);
  }

  /** @brief 完成交接后领取结果，并按接口约定传播失败或取消。 */
  Expected<std::size_t> await_resume() {
    return operation_ ? file_byte_count(operation_->await_resume()) : std::move(immediate_);
  }

  io::detail::StartDisposition start_disposition() const noexcept {
    if (operation_)
      return operation_->start_disposition();
    return immediate_ ? io::detail::StartDisposition::COMPLETED
                      : io::detail::StartDisposition::REJECTED;
  }

 private:
  std::optional<FileRequestAwaiter<Operation, RequestType>>
      operation_; /**< 地址固定的底层异步操作，由本等待器负责启动、等待和交付结果。 */
  Expected<std::size_t> immediate_{
      std::size_t{0}}; /**< 无需挂起时保存的即时结果，也用于空读写快速返回。 */
};

/**  @brief 将原生零值结果转换为 void；该协程是路径 API 唯一的操作帧。 */
template <class Operation>
Task<Expected<void>> void_file_request(io::IoContext context, Operation operation) {
  auto result = co_await execute_file_request(std::move(context), std::move(operation));
  if (!result)
    co_return std::unexpected{result.error()};
  co_return Expected<void>{};
}
}  // namespace faio::fs::detail
