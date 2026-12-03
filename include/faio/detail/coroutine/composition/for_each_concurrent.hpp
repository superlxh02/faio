/**
 * @file faio/detail/coroutine/composition/for_each_concurrent.hpp
 * @brief 在词法异步流上以固定窗口处理元素。
 */
#pragma once
#include "faio/detail/coroutine/stream/async_generator.hpp"
#include <limits>

namespace faio::experimental {
namespace stream_detail {
/** @brief 只保存第一个处理异常，避免为整个数据流积累结果。 */
class ProcessingError {
 public:
  std::mutex mutex_;
  std::exception_ptr first_;

  void record(std::exception_ptr error) {
    std::lock_guard lock(mutex_);
    if (!first_)
      first_ = std::move(error);
  }
};

template <class Factory, class T, class S>
::faio::detail::RootTask stream_item_root_task_wrapper(
    Factory& operation,
    std::optional<T> value,
    typename sync::BasicSemaphore<S>::Permit permit,
    ::faio::detail::BasicTaskGroupState<S>* owner,
    ProcessingError* failures) {
  {
    auto active_slot = std::move(permit);
    try {
      co_await std::invoke(operation, std::move(*value));
    } catch (const OperationCancelled&) {
      if (!owner->stop_owner_->source_.stop_requested()) {
        failures->record(std::current_exception());
        owner->request_stop();
      }
    } catch (...) {
      failures->record(std::current_exception());
      owner->request_stop();
    }
    value.reset();
  }
  owner->finish();
}
}  // namespace stream_detail

/**
 * @brief 进行中的拉取与已接纳的处理合计最多为 limit 个。
 * @details 借用与 with_stream 主体同寿命的读端。首次处理出错时，停止其他处理和待完成的 next，
 * 当前函数退出前排空已接纳的操作，外层 with_stream 随后停止并排空生产者。
 * operation 工厂由调用方按值传入，多个处理可以并行调用它。
 */
template <class T, class S, class Factory>
  requires std::same_as<std::invoke_result_t<Factory&, T>, Task<void, S>>
Task<void, S> for_each_concurrent(std::size_t limit, StreamReader<T, S>& input, Factory operation) {
  if (limit == 0 || limit > std::numeric_limits<std::ptrdiff_t>::max())
    throw std::invalid_argument("处理窗口大小无效");
  sync::BasicSemaphore<S> permits{static_cast<std::ptrdiff_t>(limit)};
  stream_detail::ProcessingError failures;
  auto result = co_await task_group<S>([&](BasicTaskGroupContext<S>& group) -> Task<void, S> {
    auto& owner = ::faio::detail::GroupLifetimeAccess::state(group);
    try {
      for (;;) {
        if (group.stop_token().stop_requested())
          throw OperationCancelled{};
        auto permit = co_await permits.acquire_permit();
        if (group.stop_token().stop_requested())
          throw OperationCancelled{};
        auto value = co_await input.next();
        if (!value)
          co_return;
        auto root = stream_detail::stream_item_root_task_wrapper<Factory, T, S>(
            operation, std::move(value), std::move(permit), &owner, &failures);
        ::faio::detail::GroupLifetimeAccess::schedule_task(
            group, std::move(root), owner.stop_owner_);
      }
    } catch (const OperationCancelled&) {
      if (!group.stop_token().stop_requested())
        failures.record(std::current_exception());
      throw;
    } catch (...) {
      failures.record(std::current_exception());
      throw;
    }
  });
  if (failures.first_)
    std::rethrow_exception(failures.first_);
  result.body_.value_or_throw();
}

/**
 * @brief 持有流工厂，启动后拉取并处理元素，并在本次调用结束前完成关停。
 */
template <class T, class S = DefaultScheduler, class StreamFactoryType, class OperationFactoryType>
Task<void, S> for_each_concurrent(std::size_t limit,
                                  StreamFactoryType factory,
                                  OperationFactoryType operation) {
  co_await with_stream<T, S>(
      std::move(factory),
      [limit, operation = std::move(operation)](StreamReader<T, S>& input) mutable {
        return for_each_concurrent(limit, input, std::move(operation));
      });
}
}  // namespace faio::experimental

namespace faio {
using experimental::for_each_concurrent;
}  // namespace faio
