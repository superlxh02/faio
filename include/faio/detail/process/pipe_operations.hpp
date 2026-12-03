/**
 * @file faio/detail/process/pipe_operations.hpp
 * @brief 将子进程管道接入既有异步 IO 与取消排空协议。
 */
#pragma once
#include "faio/detail/process/child_stdio.hpp"
#include "faio/detail/process/exit_wait_operation.hpp"
#include "faio/detail/io/stream/operation.hpp"
#include "faio/detail/io/awaiter/read.hpp"
#include "faio/detail/io/awaiter/write.hpp"
#include "faio/detail/io/awaiter/close.hpp"
#include "faio/detail/io/core/direction_lease.hpp"
#include "faio/detail/io/core/services.hpp"

namespace faio::process::detail {
/** @brief 检测管道最初所属的 IO 域是否已停止。 */
inline bool pipe_runtime_stopped(const std::shared_ptr<PipeState>& pipe) noexcept {
  return pipe && io::detail::resource_stopped(pipe->resource());
}

/** @brief 先分配地址固定的状态，再将原生管道所有权交给 I/O 域。 */
inline auto PipeState::adopt(io::IoContext context,
                             io::detail::NativeDescriptor descriptor,
                             bool writer) -> Expected<std::shared_ptr<PipeState>> {
  try {
    if (!context || context.stopped())
      return std::unexpected{process_error(Errc::RUNTIME_SHUTDOWN)};

    class Factory final : public PipeState {
     public:
      /** @brief 原样转发构造参数，通过 make_shared 在一次分配中创建地址固定的状态。 */
      explicit Factory(bool writing) : PipeState({}, writing) {}
    };

    auto state = std::make_shared<Factory>(writer);
    auto resource = io::detail::adopt_pipe(context, descriptor);
    state->resource_ = std::move(resource);
    return state;
  } catch (const std::bad_alloc&) {
    return std::unexpected{make_error(ENOMEM)};
  } catch (const std::system_error& error) {
    return std::unexpected{make_error(error.code().value())};
  }
}

/** @brief 提交管道读取；管道不能按偏移寻址，截止时间由既有 I/O 请求处理。 */
inline auto raw_pipe_read(std::shared_ptr<PipeState> pipe,
                          std::span<char> bytes,
                          io::operation_options_t options) -> Task<Expected<std::size_t>> {
  auto awaiter =
      io::read(
          pipe->resource(), bytes.data(), bytes.size(), std::numeric_limits<std::uint64_t>::max())
          .empty_success();
  if (options.deadline_)
    awaiter.set_timeout_at(*options.deadline_);
  co_return co_await awaiter;
}

/** @brief 提交管道写入；管道不能按偏移寻址，截止时间由既有 I/O 请求处理。 */
inline auto raw_pipe_write(std::shared_ptr<PipeState> pipe,
                           std::span<const char> bytes,
                           io::operation_options_t options) -> Task<Expected<std::size_t>> {
  auto awaiter =
      io::write(
          pipe->resource(), bytes.data(), bytes.size(), std::numeric_limits<std::uint64_t>::max())
          .empty_success();
  if (options.deadline_)
    awaiter.set_timeout_at(*options.deadline_);
  co_return co_await awaiter;
}

/** @brief 首块接纳时取得方向，后续短读写和协作让步始终保留同一租约。 */
template <bool Writing>
inline auto raw_pipe_transfer_exact(std::shared_ptr<PipeState> pipe,
                                    std::span<std::conditional_t<Writing, const char, char>> bytes,
                                    io::operation_options_t options)
    -> Task<Expected<std::size_t>> {
  const auto& resource = pipe->resource();
  if (!resource)
    co_return std::unexpected{make_error(EBADF)};
  char owner_identity{};
  io::detail::BorrowedDirectionLease reservation{
      *resource, Writing ? io::Interest::WRITABLE : io::Interest::READABLE, &owner_identity};
  std::size_t transferred{};
  bool first_operation = true;
  while (!bytes.empty()) {
    {
      auto operation = [&] {
        if constexpr (Writing)
          return io::write(
              resource, bytes.data(), bytes.size(), std::numeric_limits<std::uint64_t>::max());
        else
          return io::read(
              resource, bytes.data(), bytes.size(), std::numeric_limits<std::uint64_t>::max());
      }();
      if (first_operation) {
        operation.establish_reservation(&owner_identity);
        first_operation = false;
      } else
        operation.reservation(&owner_identity);
      operation.empty_success();
      if (options.deadline_)
        operation.set_timeout_at(*options.deadline_);
      auto result = co_await operation;
      if (!result)
        co_return std::unexpected{
            result.error().with_progress(transferred + result.error().progress())};
      if (!*result)
        co_return std::unexpected{::faio::Error{
            Writing ? ::faio::Error::WRITE_ZERO : ::faio::Error::UNEXPECTED_EOF, transferred}};
      transferred += *result;
      bytes = bytes.subspan(*result);
    }
    co_await this_coro::yield_if_needed();
  }
  co_return transferred;
}

/** @brief 完整管道传输只建立一次停止绑定，选项覆盖整个组合操作。 */
template <bool Writing>
inline auto pipe_transfer_exact(std::shared_ptr<PipeState> pipe,
                                std::span<std::conditional_t<Writing, const char, char>> bytes,
                                io::operation_options_t options) -> Task<Expected<std::size_t>> {
  if (!pipe)
    co_return std::unexpected{make_error(EBADF)};
  if (pipe_runtime_stopped(pipe))
    co_return std::unexpected{process_error(Errc::RUNTIME_SHUTDOWN)};
  if (!pipe->is_open())
    co_return std::unexpected{make_error(EBADF)};
  auto parent = co_await this_coro::stop_token();
  if (auto checked = preflight(options, parent); !checked)
    co_return std::unexpected{checked.error()};
  std::stop_source combined;
  auto forward = [&combined] {
    combined.request_stop();
  };
  std::stop_callback from_parent{parent, forward};
  std::stop_callback from_explicit{options.stop_, forward};
  co_return co_await io::detail::bind_stop(
      raw_pipe_transfer_exact<Writing>(std::move(pipe), bytes, options), combined.get_token());
}

/** @brief 完整读取保留整个方向租约和累计字节数。 */
inline auto pipe_read_exact(std::shared_ptr<PipeState> pipe,
                            std::span<char> bytes,
                            io::operation_options_t options) -> Task<Expected<std::size_t>> {
  return pipe_transfer_exact<false>(std::move(pipe), bytes, options);
}

/** @brief 完整写入保留整个方向租约，错误中的进度不被转发层覆盖。 */
inline auto pipe_write_all(std::shared_ptr<PipeState> pipe,
                           std::span<const char> bytes,
                           io::operation_options_t options) -> Task<Expected<void>> {
  auto result = co_await pipe_transfer_exact<true>(std::move(pipe), bytes, options);
  if (!result)
    co_return std::unexpected{result.error()};
  co_return Expected<void>{};
}

/** @brief 验证管道状态，合并父级与显式取消请求，再等待底层读取排空。 */
inline auto pipe_read(std::shared_ptr<PipeState> pipe,
                      std::span<char> bytes,
                      io::operation_options_t options) -> Task<Expected<std::size_t>> {
  if (!pipe)
    co_return std::unexpected{make_error(EBADF)};
  if (pipe_runtime_stopped(pipe))
    co_return std::unexpected{process_error(Errc::RUNTIME_SHUTDOWN)};
  if (!pipe->is_open())
    co_return std::unexpected{make_error(EBADF)};
  auto parent = co_await this_coro::stop_token();
  if (auto checked = preflight(options, parent); !checked)
    co_return std::unexpected{checked.error()};
  std::stop_source combined;
  auto forward = [&combined] {
    combined.request_stop();
  };
  std::stop_callback from_parent{parent, forward};
  std::stop_callback from_explicit{options.stop_, forward};
  co_return co_await io::detail::bind_stop(raw_pipe_read(pipe, bytes, options),
                                           combined.get_token());
}

/** @brief 验证管道状态，合并父级与显式取消请求，再等待底层写入排空。 */
inline auto pipe_write(std::shared_ptr<PipeState> pipe,
                       std::span<const char> bytes,
                       io::operation_options_t options) -> Task<Expected<std::size_t>> {
  if (!pipe)
    co_return std::unexpected{make_error(EBADF)};
  if (pipe_runtime_stopped(pipe))
    co_return std::unexpected{process_error(Errc::RUNTIME_SHUTDOWN)};
  if (!pipe->is_open())
    co_return std::unexpected{make_error(EBADF)};
  auto parent = co_await this_coro::stop_token();
  if (auto checked = preflight(options, parent); !checked)
    co_return std::unexpected{checked.error()};
  std::stop_source combined;
  auto forward = [&combined] {
    combined.request_stop();
  };
  std::stop_callback from_parent{parent, forward};
  std::stop_callback from_explicit{options.stop_, forward};
  co_return co_await io::detail::bind_stop(raw_pipe_write(pipe, bytes, options),
                                           combined.get_token());
}

/** @brief 持有 io_buffer 到读取结束，并按实际字节数更新有效长度。 */
inline auto pipe_read_owned(std::shared_ptr<PipeState> pipe,
                            io::IoBuffer buffer,
                            io::operation_options_t options) -> Task<Expected<io::io_transfer_t>> {
  auto result = co_await pipe_read(
      std::move(pipe), std::span<char>{buffer.data(), buffer.capacity()}, options);
  if (!result)
    co_return std::unexpected{result.error()};
  buffer.set_size(*result);
  co_return io::io_transfer_t{std::move(buffer), *result};
}

/** @brief 只写入 io_buffer 的有效字节，同时保留其所有权。 */
inline auto pipe_write_owned(std::shared_ptr<PipeState> pipe,
                             io::IoBuffer buffer,
                             io::operation_options_t options) -> Task<Expected<io::io_transfer_t>> {
  auto result = co_await pipe_write(
      std::move(pipe), std::span<const char>{buffer.data(), buffer.size()}, options);
  if (!result)
    co_return std::unexpected{result.error()};
  co_return io::io_transfer_t{std::move(buffer), *result};
}

/** @brief 等待 IO 域关闭并排空已经接纳的管道请求。 */
inline auto raw_pipe_close(io::detail::ResourcePtr resource) -> Task<Expected<void>> {
  co_return co_await io::close(std::move(resource));
}

/** @brief 提交已接纳的关闭结果。 */
inline auto pipe_close_body(const io::detail::ResourcePtr& resource,
                            io::detail::StreamOperationState<void>& state) -> Task<void> {
  auto result = co_await io::detail::bind_stop(raw_pipe_close(resource), std::stop_token{});
  state.try_commit([&]() noexcept -> Expected<void> { return std::move(result); });
}

/** @brief 先请求关闭，再等待 IO 域排空；取消不撤销已接纳的关闭责任。 */
inline auto PipeState::close(io::operation_options_t options) -> Task<Expected<void>> {
  request_close();
  if (!resource_)
    co_return Expected<void>{};
  auto body = [resource = resource_](io::detail::StreamOperationState<void>& state) -> Task<void> {
    return pipe_close_body(resource, state);
  };
  co_return co_await io::detail::run_operation<void>(options, std::move(body));
}

/** @brief 将关闭请求交给地址固定的管道状态处理；包装为空时返回 EBADF。 */
inline auto pipe_close(std::shared_ptr<PipeState> pipe, io::operation_options_t options)
    -> Task<Expected<void>> {
  if (!pipe)
    co_return std::unexpected{make_error(EBADF)};
  co_return co_await pipe->close(options);
}

/** @brief 管道无用户态缓存，仅检查有效性、取消及截止时间。 */
inline auto pipe_flush(std::shared_ptr<PipeState> pipe, io::operation_options_t options)
    -> Task<Expected<void>> {
  if (!pipe)
    co_return std::unexpected{make_error(EBADF)};
  if (pipe_runtime_stopped(pipe))
    co_return std::unexpected{process_error(Errc::RUNTIME_SHUTDOWN)};
  if (!pipe->is_open())
    co_return std::unexpected{make_error(EBADF)};
  co_return preflight(options, co_await this_coro::stop_token());
}
}  // namespace faio::process::detail
