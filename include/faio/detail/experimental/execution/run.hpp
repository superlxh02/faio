/**
 * @file faio/detail/experimental/execution/run.hpp
 * @brief 发送器同步运行与排空。
 */
#ifndef FAIO_DETAIL_EXPERIMENTAL_EXECUTION_RUN_HPP
#define FAIO_DETAIL_EXPERIMENTAL_EXECUTION_RUN_HPP
#include "faio/detail/coroutine/context/thread_context.hpp"
#include "faio/detail/experimental/execution/bind_sender.hpp"
#include <atomic>
#include <exception>
#include <optional>
#include <system_error>
#include <tuple>

namespace faio::experimental {
/** @brief 包装 sender 返回的非 exception_ptr 错误值。 */
template <class Error>
class ExecutionError : public std::runtime_error {
 public:
  /** @brief 保存 sender 的原始错误值。 */
  explicit ExecutionError(Error error)
      : std::runtime_error("faio experimental: sender error"), error_(std::move(error)) {}

  /** @brief 返回 sender 携带的原始错误值。 */
  const Error& error() const noexcept { return error_; }

 private:
  Error error_; /**< 保存的操作错误，供完成或重复查询返回。 */
};

namespace detail {
/** @brief 要求 sender 恰好有一种值完成签名。 */
template <class... Tuples>
struct one_value_tuple_t {
  static_assert(
      sizeof...(Tuples) == 1,
      "faio experimental: run requires one value tuple; use into_variant to normalize signatures");
};

/** @brief 提取 sender 唯一的值元组类型。 */
template <class Tuple>
struct one_value_tuple_t<Tuple> {
  using type = Tuple; /**< sender 唯一的值元组类型。 */
};
template <class... Tuples>
using SingleValueTuple = typename one_value_tuple_t<Tuples...>::type;
template <class... Values>
using DecayedTuple = std::tuple<std::decay_t<Values>...>;
template <class Sender>
using ResultTuple =
    stdexec::value_types_of_t<Sender, stdexec::env<>, DecayedTuple, SingleValueTuple>;

/** @brief 保存 sender 的终态，并通知同步等待者。 */
template <class Tuple>
class ExecutionResult {
 public:
  std::optional<Tuple> value_;    /**< 保存 sender 的结果值，读取前须确认操作已完成。 */
  std::exception_ptr error_;      /**< 跨异步边界保存异常，在领取结果时重新抛出。 */
  std::atomic<bool> done_{false}; /**< 标记 sender 是否已结束。 */
  ExternalHost* host_;            /**< 借用外部任务宿主，登记、发布和排空期间由运行时保持存活。 */

  /** @brief 关联完成通知所需的外部任务宿主。 */
  explicit ExecutionResult(ExternalHost& target) noexcept : host_(&target) {}

  /** @brief 发布同步等待结果的完成状态，并通知原子等待者和宿主检查排空状态。 */
  void finish() noexcept {
    done_.store(true, std::memory_order_release);
    done_.notify_all();
    host_->notify_completion();
  }

  /** @brief 领取 sender 的值，或重新抛出已保存的异常。 */
  auto take() -> std::optional<Tuple> {
    if (error_)
      std::rethrow_exception(error_);
    return std::move(value_);
  }
};

/** @brief 将 sender 的终态写入共享执行结果。 */
template <class Tuple>
class ResultReceiver {
 public:
  using receiver_concept =
      stdexec::receiver_tag;       /**< 标记该类型为 sender/receiver 协议中的接收器。 */
  ExecutionResult<Tuple>* result_; /**< 借用共享执行结果，用于保存 sender 的终态。 */

  /** @brief 返回同步结果接收器的空环境。 */
  auto get_env() const noexcept { return stdexec::env<>{}; }

  /** @brief 向接收器交付成功值，交付后不再访问可被回调销毁的操作。 */
  template <class... Values>
  void set_value(Values&&... values) && noexcept {
    try {
      result_->value_.emplace(std::forward<Values>(values)...);
    } catch (...) {
      result_->error_ = std::current_exception();
    }
    result_->finish();
  }

  /** @brief 向接收器交付失败，交付后不再访问可被回调销毁的操作。 */
  template <class Error>
  void set_error(Error&& error) && noexcept {
    try {
      if constexpr (std::same_as<std::decay_t<Error>, std::exception_ptr>)
        result_->error_ = std::forward<Error>(error);
      else if constexpr (std::same_as<std::decay_t<Error>, std::error_code>)
        throw std::system_error(std::forward<Error>(error));
      else
        throw ExecutionError<std::decay_t<Error>>(std::forward<Error>(error));
    } catch (...) {
      result_->error_ = std::current_exception();
    }
    result_->finish();
  }

  /** @brief 记录停止终态，并通知同步等待者。 */
  void set_stopped() && noexcept { result_->finish(); }
};
}  // namespace detail

/** @brief 同步驱动 sender，待所属任务图排空后领取结果。 */
template <class Sender>
auto RuntimeRef::run(Sender&& sender) const {
  if (faio::detail::on_runtime_worker())
    throw std::logic_error("faio experimental: run cannot block a runtime worker");
  auto bound = bind(std::forward<Sender>(sender));
  using Tuple = detail::ResultTuple<decltype(bound)>;
  detail::ExecutionResult<Tuple> result{context().external_host()};
  auto operation = stdexec::connect(std::move(bound), detail::ResultReceiver<Tuple>{&result});
  auto root = operation.root();
  stdexec::start(operation);
  context().drive_until(
      [&] { return result.done_.load(std::memory_order_acquire) && root->drained(); });
  return result.take();
}

/** @brief 取得当前 faio 执行线程所属的运行时；未绑定时抛出异常。 */
inline auto this_runtime() -> RuntimeRef {
  auto* host = ::faio::detail::current_execution_binding()
                   ? ::faio::detail::current_execution_binding()->external_host()
                   : nullptr;
  if (!host || !host->context())
    throw std::logic_error(
        "faio experimental: this_runtime requires an active faio execution thread");
  return RuntimeRef{*host->context()};
}
}  // namespace faio::experimental
#endif
