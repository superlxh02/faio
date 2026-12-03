/**
 * @file faio/detail/tls/detail/drive.hpp
 * @brief 借助调用方协程推进 TLS 握手、读写、取消和安全关闭。
 */
#pragma once
#include "faio/detail/io/stream/operation.hpp"
#include "faio/detail/tls/stream.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <stop_token>

namespace faio::tls::detail {

/** @brief 把一个停止通知转发到组合停止源。 */
class forward_request {
 public:
  std::stop_source* target_; /**< 停止通知要转发到的目标源。 */

  /** @brief 向组合停止源转发停止请求。 */
  void operator()() const noexcept { target_->request_stop(); }
};

/** @brief 把操作取消、连接终止及本地关闭合并为同一个停止令牌。 */
class CombinedStop {
 public:
  std::stop_source source_; /**< 供内部驱动使用的组合停止源。 */
  std::optional<std::stop_callback<forward_request>> first_{}, second_{},
      third_{}; /**< 本地关闭通知的可选转发注册。 */

  /**
   * @brief 注册各停止源的转发回调，任意源触发都会停止内部驱动。
   * @param a 当前操作继承的停止令牌。
   * @param b 连接终止令牌。
   * @param c 可选的本地读关闭令牌。
   */
  CombinedStop(std::stop_token a, std::stop_token b, std::stop_token c = {}) {
    if (a.stop_possible())
      first_.emplace(a, forward_request{&source_});
    if (b.stop_possible())
      second_.emplace(b, forward_request{&source_});
    if (c.stop_possible())
      third_.emplace(c, forward_request{&source_});
  }
};

/**
 * @brief 区分取消或超时与真正的传输失败；取消或超时应保留连接状态记录。
 * @param error 底层操作错误。
 * @return POSIX 取消或超时返回 true。
 */
inline bool interrupted(const Error& error) noexcept {
  return error.domain() == ErrorDomain::POSIX
         && (error.value() == ECANCELED || error.value() == ETIMEDOUT);
}

/** @brief 向组合操作提交 TLS 结果，由终态仲裁决定是否接纳。 */
template <class T>
void commit_result(io::detail::StreamOperationState<T>& operation, Expected<T> result) {
  operation.try_commit([&]() noexcept -> Expected<T> { return std::move(result); });
}

/** @brief 绑定停止令牌驱动 TLS，并转换连接终止原因。 */
template <class S, class T>
auto drive_bound(std::shared_ptr<TlsState<S>> state,
                 io::detail::StreamOperationState<T>& operation,
                 Task<void> drive,
                 std::stop_token token) -> Task<void> {
  try {
    co_await io::detail::bind_stop(std::move(drive), std::move(token));
  } catch (const OperationCancelled&) {
    std::optional<Error> failure;
    {
      std::lock_guard lock(state->mutex_);
      failure = state->failure_;
    }
    if (!failure)
      throw;
    commit_result(operation, Expected<T>{std::unexpected{failure->with_progress(0)}});
  }
}

/** @brief 读取一次密文并更新 TLS 输入状态。 */
template <class S>
auto wire_read_step(std::shared_ptr<TlsState<S>> state) -> Task<void> {
  const auto observed = state->changed_.snapshot();
  auto lease = GateLease::try_acquire(state->wire_read_gate_, &state->changed_);
  if (!lease) {
    co_await state->changed_.wait_change(observed);
    co_return;
  }
  std::size_t capacity{};
  {
    std::lock_guard lock(state->mutex_);
    if (state->failure_ || state->closed_ || state->transport_eof_)
      co_return;
    capacity = std::min<std::size_t>(16 * 1024, state->engine_.input_capacity());
  }
  if (!capacity) {
    co_await state->changed_.wait_change(observed);
    co_return;
  }
  std::array<char, 16 * 1024> input{};
  auto result = co_await state->transport_.read(std::span<char>{input}.first(capacity));
  std::optional<Error> failure;
  {
    std::lock_guard lock(state->mutex_);
    const auto bytes =
        result ? *result : std::min<std::uint64_t>(result.error().progress(), capacity);
    if (bytes) {
      auto fed = state->engine_.feed_ciphertext(std::span<const char>{input}.first(bytes));
      if (!fed)
        failure = fed.error();
      else if (*fed != bytes)
        failure = Error{static_cast<int>(Errc::PROTOCOL_ERROR), 0, ErrorDomain::TLS};
    }
    if (result && *result == 0) {
      state->transport_eof_ = true;
      state->engine_.notify_transport_eof();
    }
    if (!result && !interrupted(result.error()))
      failure = result.error();
  }
  if (failure)
    state->request_abort(*failure);
  state->changed_.notify_all();
}

/** @brief 发送待写密文并更新 TLS 输出进度。 */
template <class S>
auto wire_write_step(std::shared_ptr<TlsState<S>> state) -> Task<void> {
  const auto observed = state->changed_.snapshot();
  auto lease = GateLease::try_acquire(state->wire_write_gate_, &state->changed_);
  if (!lease) {
    co_await state->changed_.wait_change(observed);
    co_return;
  }
  std::span<const char> output;
  std::optional<Error> failure;
  {
    std::lock_guard lock(state->mutex_);
    if (state->failure_ || state->closed_)
      co_return;
    if (state->wire_offset_ == state->wire_size_) {
      state->wire_offset_ = state->wire_size_ = 0;
      auto bytes = state->engine_.take_ciphertext(state->wire_output_);
      if (!bytes)
        failure = bytes.error();
      else
        state->wire_size_ = *bytes;
    }
    output = std::span<const char>{state->wire_output_}.subspan(
        state->wire_offset_, state->wire_size_ - state->wire_offset_);
  }
  if (failure) {
    state->request_abort(*failure);
    co_return;
  }
  if (output.empty()) {
    co_await state->changed_.wait_change(observed);
    co_return;
  }
  auto result = co_await state->transport_.write(output);
  {
    std::lock_guard lock(state->mutex_);
    const auto bytes =
        result ? *result : std::min<std::uint64_t>(result.error().progress(), output.size());
    if (bytes > output.size())
      failure = Error{static_cast<int>(Errc::PROTOCOL_ERROR), 0, ErrorDomain::TLS};
    else
      state->wire_offset_ += bytes;
    if (result && !*result)
      failure = Error{Error::WRITE_ZERO, 0, ErrorDomain::FAIO};
    if (!result && !interrupted(result.error()))
      failure = result.error();
  }
  if (failure)
    state->request_abort(*failure);
  state->changed_.notify_all();
}

/** @brief 推进所需的传输方向或等待连接状态变化。 */
template <class S>
auto network_progress(std::shared_ptr<TlsState<S>> state, bool read) -> Task<void> {
  auto token = co_await this_coro::stop_token();
  if (token.stop_requested())
    throw OperationCancelled{};
  const auto observed = state->changed_.snapshot();
  if (read)
    co_await select(
        wire_read_step(state), wire_write_step(state), state->changed_.wait_change(observed));
  else
    co_await select(wire_write_step(state), state->changed_.wait_change(observed));
  co_await this_coro::yield_if_needed();
}

/** @brief 发送全部待写密文并刷新底层传输。 */
template <class S>
auto flush_output(std::shared_ptr<TlsState<S>> state) -> Task<Expected<void>> {
  while (true) {
    bool pending;
    {
      std::lock_guard lock(state->mutex_);
      if (state->failure_)
        co_return std::unexpected{*state->failure_};
      pending = state->wire_offset_ != state->wire_size_ || state->engine_.output_pending() != 0;
    }
    if (!pending)
      break;
    co_await network_progress(state, false);
  }
  co_return co_await detail::transport_flush(state->transport_);
}

/** @brief 驱动握手并返回验证完成的 TLS 流。 */
template <class S>
auto tls_handshake(std::shared_ptr<TlsState<S>> state, io::operation_options_t options)
    -> Task<Expected<TlsStream<S>>> {
  if (!state)
    co_return std::unexpected{Error{EBADF}};
  auto result = co_await io::detail::run_operation<void>(
      options, [state](io::detail::StreamOperationState<void>& operation) -> Task<void> {
        auto parent = co_await this_coro::stop_token();
        CombinedStop stop{parent, state->abort_stop_.get_token()};
        auto drive = [state, &operation]() -> Task<void> {
          while (!operation.done()) {
            Expected<step_result_t> step = std::unexpected{Error{EIO}};
            {
              std::lock_guard lock(state->mutex_);
              step = state->failure_ ? Expected<step_result_t>{std::unexpected{*state->failure_}}
                                     : state->engine_.handshake_step();
            }
            if (!step) {
              commit_result(operation, Expected<void>{std::unexpected{step.error()}});
              co_return;
            }
            if (step->status_ == StepStatus::COMPLETE) {
              auto flushed = co_await flush_output(state);
              commit_result(operation, std::move(flushed));
              co_return;
            }
            co_await network_progress(state, step->status_ == StepStatus::WANT_READ);
          }
        };
        co_await drive_bound(state, operation, drive(), stop.source_.get_token());
      });
  if (!result) {
    state->request_abort(result.error());
    static_cast<void>(co_await io::detail::bind_stop(detail::transport_close(state->transport_),
                                                     std::stop_token{}));
    co_return std::unexpected{result.error().with_progress(0)};
  }
  co_return StreamAccess::stream(std::move(state));
}

/** @brief 读取明文字节，维护读取租约与取消进度。 */
template <class S>
auto tls_read(std::shared_ptr<TlsState<S>> state,
              std::span<char> bytes,
              io::operation_options_t options) -> Task<Expected<std::size_t>> {
  if (!state)
    co_return std::unexpected{Error{EBADF}};
  auto lease = state->try_enter(AppDirection::READ);
  if (!lease)
    co_return std::unexpected{lease.error()};
  auto result = co_await io::detail::run_operation<std::size_t>(
      options,
      [state, bytes](io::detail::StreamOperationState<std::size_t>& operation) -> Task<void> {
        auto parent = co_await this_coro::stop_token();
        CombinedStop stop{parent, state->abort_stop_.get_token(), state->read_close_.get_token()};
        auto drive = [state, bytes, &operation]() -> Task<void> {
          if (bytes.empty()) {
            operation.try_commit([&]() noexcept -> Expected<std::size_t> {
              std::lock_guard lock(state->mutex_);
              if (state->failure_)
                return std::unexpected{*state->failure_};
              if (state->closing_)
                return std::unexpected{Error{ECANCELED}};
              return std::size_t{};
            });
            co_return;
          }
          while (!operation.done()) {
            StepStatus status = StepStatus::WANT_READ;
            std::optional<Error> failure;
            bool ready = false;
            {
              std::lock_guard lock(state->mutex_);
              if (state->failure_)
                failure = state->failure_;
              else if (state->plain_offset_ < state->plain_size_ || state->peer_shutdown_)
                ready = true;
              else {
                auto step = state->engine_.read_step(state->plain_read_);
                if (!step)
                  failure = step.error();
                else {
                  status = step->status_;
                  if (status == StepStatus::COMPLETE) {
                    state->plain_offset_ = 0;
                    state->plain_size_ = step->plaintext_bytes_;
                    ready = true;
                  }
                  if (status == StepStatus::PEER_CLOSED) {
                    state->peer_shutdown_ = true;
                    ready = true;
                  }
                }
              }
            }
            state->changed_.notify_all();
            if (failure) {
              state->request_abort(*failure);
              commit_result(operation, Expected<std::size_t>{std::unexpected{*failure}});
              co_return;
            }
            if (ready) {
              operation.try_commit([&]() noexcept -> Expected<std::size_t> {
                std::lock_guard lock(state->mutex_);
                if (state->failure_)
                  return std::unexpected{*state->failure_};
                if (state->closing_)
                  return std::unexpected{Error{ECANCELED}};
                const auto count =
                    std::min(bytes.size(), state->plain_size_ - state->plain_offset_);
                if (count)
                  std::memcpy(
                      bytes.data(), state->plain_read_.data() + state->plain_offset_, count);
                state->plain_offset_ += count;
                return count;
              });
              co_return;
            }
            co_await network_progress(state, status == StepStatus::WANT_READ);
          }
        };
        co_await drive_bound(state, operation, drive(), stop.source_.get_token());
      });
  if (!result)
    co_return std::unexpected{result.error().with_progress(0)};
  co_return result;
}

/** @brief 读取明文并随结果归还拥有型缓冲区。 */
template <class S>
auto tls_read_buffer(std::shared_ptr<TlsState<S>> state,
                     io::IoBuffer buffer,
                     io::operation_options_t options) -> Task<Expected<io::io_transfer_t>> {
  auto result = co_await tls_read(std::move(state), buffer.writable_bytes(), std::move(options));
  if (!result)
    co_return std::unexpected{result.error()};
  buffer.set_size(*result);
  co_return io::io_transfer_t{std::move(buffer), *result};
}

/** @brief 写入明文字节并维护加密传输进度。 */
template <class S>
auto tls_write(std::shared_ptr<TlsState<S>> state,
               std::span<const char> bytes,
               io::operation_options_t options) -> Task<Expected<std::size_t>> {
  if (!state)
    co_return std::unexpected{Error{EBADF}};
  auto lease = state->try_enter(AppDirection::WRITE);
  if (!lease)
    co_return std::unexpected{lease.error()};
  {
    std::lock_guard lock(state->mutex_);
    if (state->local_shutdown_ || state->peer_shutdown_)
      co_return std::unexpected{Error{static_cast<int>(Errc::CLOSED), 0, ErrorDomain::TLS}};
  }
  bool dirty = false;
  std::size_t accepted{};
  auto result = co_await io::detail::run_operation<std::size_t>(
      options,
      [state, bytes, &dirty, &accepted](
          io::detail::StreamOperationState<std::size_t>& operation) -> Task<void> {
        auto parent = co_await this_coro::stop_token();
        CombinedStop stop{parent, state->abort_stop_.get_token()};
        auto drive = [state, bytes, &dirty, &accepted, &operation]() -> Task<void> {
          if (bytes.empty()) {
            operation.try_commit([&]() noexcept -> Expected<std::size_t> {
              std::lock_guard lock(state->mutex_);
              if (state->failure_)
                return std::unexpected{*state->failure_};
              if (state->closing_)
                return std::unexpected{Error{ECANCELED}};
              return std::size_t{};
            });
            co_return;
          }
          {
            std::lock_guard lock(state->mutex_);
            state->write_size_ = std::min(bytes.size(), state->plain_write_.size());
            std::memcpy(state->plain_write_.data(), bytes.data(), state->write_size_);
          }
          while (!operation.done()) {
            StepStatus status = StepStatus::WANT_WRITE;
            std::optional<Error> failure;
            bool retry_application = false;
            {
              std::lock_guard lock(state->mutex_);
              if (state->failure_)
                failure = state->failure_;
              else {
                const auto pending = state->engine_.pending_call();
                if (pending && pending->call_ == PendingCall::READ
                    && pending->last_status_ == StepStatus::WANT_WRITE) {
                  auto step = state->engine_.read_step(state->plain_read_);
                  if (!step)
                    failure = step.error();
                  else {
                    status = step->status_;
                    if (status == StepStatus::COMPLETE) {
                      state->plain_size_ = step->plaintext_bytes_;
                      state->plain_offset_ = 0;
                    }
                    retry_application =
                        status == StepStatus::COMPLETE || status == StepStatus::WANT_READ;
                    if (status == StepStatus::PEER_CLOSED) {
                      state->peer_shutdown_ = true;
                      failure = Error{static_cast<int>(Errc::CLOSED), 0, ErrorDomain::TLS};
                    }
                  }
                } else {
                  dirty = true;
                  auto step = state->engine_.write_step(
                      std::span<const char>{state->plain_write_}.first(state->write_size_));
                  if (!step)
                    failure = step.error();
                  else {
                    status = step->status_;
                    if (status == StepStatus::COMPLETE)
                      accepted = step->plaintext_bytes_;
                  }
                }
              }
            }
            state->changed_.notify_all();
            if (failure) {
              state->request_abort(*failure);
              commit_result(
                  operation,
                  Expected<std::size_t>{std::unexpected{failure->with_progress(accepted)}});
              co_return;
            }
            if (accepted) {
              commit_result(operation, Expected<std::size_t>{accepted});
              co_return;
            }
            if (retry_application) {
              co_await this_coro::yield_if_needed();
              continue;
            }
            co_await network_progress(state, status == StepStatus::WANT_READ);
          }
        };
        co_await drive_bound(state, operation, drive(), stop.source_.get_token());
      });
  if (!result && dirty)
    state->request_abort(result.error().with_progress(accepted));
  if (!result)
    co_return std::unexpected{result.error().with_progress(accepted)};
  co_return result;
}

/** @brief 写入有效缓冲字节并随结果归还缓冲区。 */
template <class S>
auto tls_write_buffer(std::shared_ptr<TlsState<S>> state,
                      io::IoBuffer buffer,
                      io::operation_options_t options) -> Task<Expected<io::io_transfer_t>> {
  auto result = co_await tls_write(std::move(state), buffer.bytes(), std::move(options));
  if (!result)
    co_return std::unexpected{result.error()};
  co_return io::io_transfer_t{std::move(buffer), *result};
}

/** @brief 在写方向租约下刷新 TLS 与底层传输。 */
template <class S>
auto tls_flush(std::shared_ptr<TlsState<S>> state, io::operation_options_t options)
    -> Task<Expected<void>> {
  if (!state)
    co_return std::unexpected{Error{EBADF}};
  auto lease = state->try_enter(AppDirection::WRITE);
  if (!lease)
    co_return std::unexpected{lease.error()};
  bool started = false;
  auto result = co_await io::detail::run_operation<void>(
      options, [state, &started](io::detail::StreamOperationState<void>& operation) -> Task<void> {
        auto parent = co_await this_coro::stop_token();
        CombinedStop stop{parent, state->abort_stop_.get_token()};
        started = true;
        auto drive = [state, &operation]() -> Task<void> {
          auto flushed = co_await flush_output(state);
          commit_result(operation, std::move(flushed));
        };
        co_await drive_bound(state, operation, drive(), stop.source_.get_token());
      });
  if (!result && started)
    state->request_abort(result.error());
  if (!result)
    co_return std::unexpected{result.error().with_progress(0)};
  co_return result;
}

/** @brief 发送 close_notify 并刷新本地 TLS 输出。 */
template <class S>
auto shutdown_output(std::shared_ptr<TlsState<S>> state) -> Task<Expected<void>> {
  auto flushed = co_await flush_output(state);
  if (!flushed)
    co_return flushed;
  while (true) {
    Expected<step_result_t> step = std::unexpected{Error{EIO}};
    bool finishing_read = false;
    {
      std::lock_guard lock(state->mutex_);
      if (state->failure_)
        co_return std::unexpected{*state->failure_};
      if (state->local_shutdown_)
        co_return Expected<void>{};
      const auto pending = state->engine_.pending_call();
      finishing_read = pending && pending->call_ == PendingCall::READ
                       && pending->last_status_ == StepStatus::WANT_WRITE;
      if (finishing_read) {
        step = state->engine_.read_step(state->plain_read_);
        if (step && step->status_ == StepStatus::COMPLETE) {
          state->plain_offset_ = 0;
          state->plain_size_ = step->plaintext_bytes_;
        }
        if (step && step->status_ == StepStatus::PEER_CLOSED)
          state->peer_shutdown_ = true;
      } else {
        step = state->engine_.shutdown_step();
        if (step
            && (step->status_ == StepStatus::COMPLETE
                || step->status_ == StepStatus::LOCAL_SHUTDOWN))
          state->local_shutdown_ = true;
        if (step && step->status_ == StepStatus::COMPLETE)
          state->peer_shutdown_ = true;
      }
    }
    state->changed_.notify_all();
    if (!step)
      co_return std::unexpected{step.error()};
    if (finishing_read && step->status_ != StepStatus::WANT_WRITE) {
      co_await this_coro::yield_if_needed();
      continue;
    }
    if (!finishing_read
        && (step->status_ == StepStatus::COMPLETE || step->status_ == StepStatus::LOCAL_SHUTDOWN))
      co_return co_await flush_output(state);
    co_await network_progress(state, step->status_ == StepStatus::WANT_READ);
  }
}

/** @brief 在写方向租约下完成 TLS 写端关闭。 */
template <class S>
auto tls_shutdown(std::shared_ptr<TlsState<S>> state, io::operation_options_t options)
    -> Task<Expected<void>> {
  if (!state)
    co_return std::unexpected{Error{EBADF}};
  {
    std::lock_guard lock(state->mutex);
    if (state->local_shutdown && !state->failure)
      co_return Expected<void>{};
  }
  auto lease = state->try_enter(AppDirection::WRITE);
  if (!lease)
    co_return std::unexpected{lease.error()};
  bool started = false;
  auto result = co_await io::detail::run_operation<void>(
      options, [state, &started](io::detail::StreamOperationState<void>& operation) -> Task<void> {
        auto parent = co_await this_coro::stop_token();
        CombinedStop stop{parent, state->abort_stop.get_token()};
        started = true;
        auto drive = [state, &operation]() -> Task<void> {
          auto shutdown = co_await shutdown_output(state);
          commit_result(operation, std::move(shutdown));
        };
        co_await drive_bound(state, operation, drive(), stop.source_.get_token());
      });
  if (!result && started)
    state->request_abort(result.error());
  if (!result)
    co_return std::unexpected{result.error().with_progress(0)};
  co_return result;
}

/** @brief 协调活动操作退出并完成 TLS 连接关闭。 */
template <class S>
auto close_connection(std::shared_ptr<TlsState<S>> state) -> Task<Expected<void>> {
  while (true) {
    const auto observed = state->changed_.snapshot();
    if (!state->read_gate_.load(std::memory_order_acquire)
        && !state->write_gate_.load(std::memory_order_acquire))
      break;
    co_await state->changed_.wait_change(observed);
  }
  auto shutdown = co_await shutdown_output(state);
  if (!shutdown)
    co_return shutdown;
  while (true) {
    Expected<step_result_t> step = std::unexpected{Error{EIO}};
    {
      std::lock_guard lock(state->mutex_);
      if (state->failure_)
        co_return std::unexpected{*state->failure_};
      if (state->plain_offset_ < state->plain_size_)
        co_return std::unexpected{
            tls_error(Errc::UNREAD_APPLICATION_DATA, "Unread application data during TLS close")};
      if (state->peer_shutdown_)
        break;
      step = state->engine_.read_step(state->plain_read_);
      if (step && step->status_ == StepStatus::COMPLETE && step->plaintext_bytes_)
        co_return std::unexpected{
            tls_error(Errc::UNREAD_APPLICATION_DATA, "Unread application data during TLS close")};
      if (step && step->status_ == StepStatus::PEER_CLOSED)
        state->peer_shutdown_ = true;
    }
    if (!step)
      co_return std::unexpected{step.error()};
    if (step->status_ == StepStatus::PEER_CLOSED)
      break;
    co_await network_progress(state, step->status_ == StepStatus::WANT_READ);
  }
  auto flushed = co_await flush_output(state);
  if (!flushed)
    co_return flushed;
  co_return co_await detail::transport_close(state->transport_);
}

/** @brief 在截止时间和停止约束下关闭 TLS 连接。 */
template <class S>
auto tls_close(std::shared_ptr<TlsState<S>> state, io::operation_options_t options)
    -> Task<Expected<void>> {
  if (!state)
    co_return std::unexpected{Error{EBADF}};
  const auto parent = co_await this_coro::stop_token();
  if (parent.stop_requested() || options.stop_.stop_requested())
    co_return std::unexpected{Error{ECANCELED}};
  if (options.deadline_ && std::chrono::steady_clock::now() >= *options.deadline_)
    co_return std::unexpected{Error{ETIMEDOUT}};
  const bool owner = state->begin_close();
  auto result = co_await io::detail::run_operation<void>(
      options, [state, owner](io::detail::StreamOperationState<void>& operation) -> Task<void> {
        if (!owner) {
          while (!operation.done()) {
            const auto observed = state->changed_.snapshot();
            std::optional<Expected<void>> result;
            {
              std::lock_guard lock(state->mutex_);
              if (state->close_result_)
                result = *state->close_result_;
            }
            if (result) {
              commit_result(operation, std::move(*result));
              co_return;
            }
            co_await state->changed_.wait_change(observed);
          }
          co_return;
        }
        auto parent = co_await this_coro::stop_token();
        CombinedStop stop{parent, state->abort_stop_.get_token()};
        auto drive = [state, &operation]() -> Task<void> {
          auto closed = co_await close_connection(state);
          commit_result(operation, std::move(closed));
        };
        co_await drive_bound(state, operation, drive(), stop.source_.get_token());
      });
  if (!owner && !result)
    state->request_abort(result.error());
  if (owner) {
    if (!result) {
      state->request_abort(result.error());
      static_cast<void>(co_await io::detail::bind_stop(detail::transport_close(state->transport_),
                                                       std::stop_token{}));
    }
    {
      std::lock_guard lock(state->mutex_);
      state->close_result_ = result;
      if (result) {
        state->closed_ = true;
        state->terminal_.store(true, std::memory_order_release);
      }
    }
    state->changed_.notify_all();
  }
  if (!result)
    co_return std::unexpected{result.error().with_progress(0)};
  co_return result;
}
}  // namespace faio::tls::detail
