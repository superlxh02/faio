/**
 * @file faio/detail/coroutine/stream/async_generator.hpp
 * @brief 容量为一、无预取的词法拉取流。
 */
#pragma once

#include "faio/detail/coroutine/composition/task_group.hpp"
#include "faio/detail/coroutine/composition/with_cleanup.hpp"
#include "faio/detail/coroutine/composition/with_stop_token.hpp"
#include "faio/detail/sync/semaphore.hpp"

namespace faio::experimental {
namespace stream_detail {
/** @brief 每次拉取与产出都通过单个任务的许可交接，close 负责排空生产者和正在进行的 next。 */
template <class T, class S>
struct state_t {
  sync::BasicSemaphore<S> demand_;
  sync::BasicSemaphore<S> response_;
  sync::BasicSemaphore<S> next_returned_;
  std::mutex mutex_;
  std::stop_source stop_;
  std::optional<T> value_;
  std::exception_ptr failure_;
  bool pending_{};
  bool closing_{};
  bool read_eof_{};
  bool failure_delivered_{};
};

template <class T, class S>
class Producer {
 public:
  explicit Producer(std::shared_ptr<state_t<T, S>> stream) : stream_(std::move(stream)) {}

  /** @brief 交付一个值，并等到下一次拉取许可才让生产者继续。 */
  Task<void, S> emit(T value) {
    if (stream_->stop_.stop_requested())
      throw OperationCancelled{};
    stream_->value_.emplace(std::move(value));
    stream_->response_.release();
    co_await stream_->demand_.acquire();
    if (stream_->stop_.stop_requested())
      throw OperationCancelled{};
  }

 private:
  std::shared_ptr<state_t<T, S>> stream_;
};

template <class T, class S, class Factory>
Task<void, S> produce(std::shared_ptr<state_t<T, S>> stream, Factory factory) {
  try {
    co_await stream->demand_.acquire();
    if (stream->stop_.stop_requested())
      throw OperationCancelled{};
    Producer<T, S> output{stream};
    co_await std::invoke(factory, output);
  } catch (...) {
    stream->failure_ = std::current_exception();
  }
  stream->response_.release();
}
}  // namespace stream_detail

/** @brief 工厂参数，顺序调用 emit，每一项由对应 next 驱动。 */
template <class T, class S = DefaultScheduler>
using StreamProducer = stream_detail::Producer<T, S>;

/** @brief 只能在 with_stream 词法主体中使用的单消费者。 */
template <class T, class S = DefaultScheduler>
class StreamReader {
 public:
  explicit StreamReader(std::shared_ptr<stream_detail::state_t<T, S>> state,
                        SchedulerRefFor<S> scheduler)
      : state_(std::move(state)), scheduler_(scheduler) {}

  StreamReader(const StreamReader&) = delete;
  StreamReader& operator=(const StreamReader&) = delete;

  /** @brief 无预取地拉取一项；EOF 返回 nullopt，生产异常原样传播。 */
  Task<std::optional<T>, S> next() { return pull(state_, scheduler_); }

 private:
  template <class U, class Scheduler, class Factory, class BodyType>
  friend auto with_stream(Factory, BodyType)
      -> std::invoke_result_t<BodyType&, StreamReader<U, Scheduler>&>;

  /** @brief 词法清理时请求停止，并等待进行中的 next 结束；外层任务组负责排空生产者协程帧。 */
  Task<void, S> close() {
    if (!::faio::detail::current_scheduler_matches(scheduler_))
      throw std::logic_error("流的关闭必须在所属调度器内进行");
    const bool pending = [&] {
      std::lock_guard lock(state_->mutex_);
      if (state_->closing_)
        throw std::logic_error("流的关闭只允许执行一次");
      state_->closing_ = true;
      return state_->pending_;
    }();
    state_->stop_.request_stop();
    if (pending)
      co_await state_->next_returned_.acquire_uncancellable();
  }

  class PullGuard {
   public:
    stream_detail::state_t<T, S>& state_;

    ~PullGuard() {
      const auto closing = [&] {
        std::lock_guard lock(state_.mutex_);
        state_.pending_ = false;
        return state_.closing_;
      }();
      if (closing)
        state_.next_returned_.release();
    }
  };

  static Task<std::optional<T>, S> pull(std::shared_ptr<stream_detail::state_t<T, S>> state,
                                        SchedulerRefFor<S> scheduler) {
    if (!::faio::detail::current_scheduler_matches(scheduler))
      throw std::logic_error("流的拉取必须在所属调度器内进行");
    {
      std::lock_guard lock(state->mutex_);
      if (state->pending_ || state->closing_)
        throw std::logic_error("已有拉取在进行或流已关闭");
      state->pending_ = true;
    }
    PullGuard guard{*state};
    const auto token = co_await this_coro::stop_token();
    const std::stop_callback stop_waiter{token, [&] { state->stop_.request_stop(); }};
    if (token.stop_requested())
      throw OperationCancelled{};
    if (state->read_eof_) {
      if (state->failure_)
        std::rethrow_exception(state->failure_);
      co_return std::nullopt;
    }
    state->demand_.release();
    co_await state->response_.acquire_uncancellable();
    if (state->value_) {
      try {
        auto value = std::move(state->value_);
        state->value_.reset();
        co_return value;
      } catch (...) {
        state->value_.reset();
        state->stop_.request_stop();
        throw;
      }
    }
    state->read_eof_ = true;
    if (state->failure_) {
      state->failure_delivered_ = true;
      std::rethrow_exception(state->failure_);
    }
    co_return std::nullopt;
  }

  std::shared_ptr<stream_detail::state_t<T, S>> state_;
  SchedulerRefFor<S> scheduler_;
};

/**
 * @brief 控制无预取的生产者和单消费者的生命周期。
 * @details 生产者支持显式 emit，按值创建惰性工厂，离开主体时协作停止并排空。
 */
template <class T, class S = DefaultScheduler, class Factory, class BodyType>
auto with_stream(Factory factory, BodyType body)
    -> std::invoke_result_t<BodyType&, StreamReader<T, S>&> {
  using WorkType = std::invoke_result_t<BodyType&, StreamReader<T, S>&>;
  using R = typename WorkType::value_type;
  auto result = co_await task_group<S>([&](BasicTaskGroupContext<S>& group) -> WorkType {
    auto stream = std::make_shared<stream_detail::state_t<T, S>>();
    StreamReader<T, S> input{stream, co_await this_coro::scheduler()};
    auto producer = stream_detail::produce<T, S>(stream, std::move(factory));
    auto handle =
        group.spawn_observed(with_stop_token(stream->stop_.get_token(), std::move(producer)));
    auto operation = with_cleanup([&] { return std::invoke(body, input); },
                                  [&](const task_exit_t&) -> Task<void, S> {
                                    co_await input.close();
                                    (co_await handle).value_or_throw();
                                    if (stream->failure_ && !stream->failure_delivered_) {
                                      try {
                                        std::rethrow_exception(stream->failure_);
                                      } catch (const OperationCancelled&) {
                                        if (!stream->stop_.stop_requested())
                                          throw;
                                      }
                                    }
                                  });
    if constexpr (std::is_void_v<R>)
      co_await std::move(operation);
    else
      co_return co_await std::move(operation);
  });
  if constexpr (std::is_void_v<R>)
    result.body_.value_or_throw();
  else
    co_return result.body_.value_or_throw();
}
}  // namespace faio::experimental

namespace faio {
using experimental::StreamProducer;
using experimental::StreamReader;
using experimental::with_stream;
}  // namespace faio
