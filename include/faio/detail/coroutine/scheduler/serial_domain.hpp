/**
 * @file faio/detail/coroutine/scheduler/serial_domain.hpp
 * @brief 跨挂起独占的协程串行域。
 */
#pragma once
#include "faio/detail/coroutine/task.hpp"
#include "faio/detail/coroutine/wait/completion_event.hpp"
#include "faio/detail/sync/mutex.hpp"
#include <functional>
#include <memory>
#include <mutex>

namespace faio::experimental {
/** @brief 串行化整个用户任务。域内任务不得等待自己的域或排在自身之后的工作。 */
template <class S = DefaultScheduler>
class SerialDomain {
  class Control {
   public:
    sync::BasicMutex<S> body_;
    std::mutex admission_;
    ::faio::detail::BasicCompletionEvent<S> drained_;
    std::size_t pending_{};
    bool closed_{};

    /** @brief 关闭接纳后，最后一个调用归还计数时发布排空状态。 */
    void finish() {
      const auto wake = [&] {
        std::lock_guard lock(admission_);
        return --pending_ == 0 && closed_;
      }();
      if (wake)
        drained_.notify();
    }
  };

  class Ticket {
   public:
    Control& owner_;

    ~Ticket() { owner_.finish(); }
  };

 public:
  SerialDomain() = default;
  SerialDomain(const SerialDomain&) = delete;
  SerialDomain& operator=(const SerialDomain&) = delete;

  /** @brief 同步取得域状态的共享所有权，使惰性任务可以安全地晚于外层对象销毁。 */
  template <class Factory>
  auto run(Factory factory) {
    return run_owned(owner_, std::move(factory));
  }

  /** @brief 关闭接纳，并等待所有已接纳的调用退出。 */
  Task<void, S> close() { return close_owned(owner_); }

 private:
  template <class Factory>
  static auto run_owned(std::shared_ptr<Control> owner, Factory factory)
      -> std::invoke_result_t<Factory&> {
    using R = typename std::invoke_result_t<Factory&>::value_type;
    {
      std::lock_guard lock(owner->admission_);
      if (owner->closed_)
        throw std::logic_error("串行域已关闭");
      ++owner->pending_;
    }
    const Ticket active{*owner};
    const auto guard = co_await owner->body_.scoped_lock();
    if ((co_await this_coro::stop_token()).stop_requested())
      throw OperationCancelled{};
    if constexpr (std::is_void_v<R>)
      co_await std::invoke(factory);
    else
      co_return co_await std::invoke(factory);
  }

  static Task<void, S> close_owned(std::shared_ptr<Control> owner) {
    auto target = ::faio::detail::capture_current_resume_target<S>();
    const auto empty = [&] {
      std::lock_guard lock(owner->admission_);
      owner->closed_ = true;
      return owner->pending_ == 0;
    }();
    if (empty)
      owner->drained_.notify();
    co_await owner->drained_.wait(std::move(target));
  }

  std::shared_ptr<Control> owner_ = std::make_shared<Control>();
};
}  // namespace faio::experimental

namespace faio {
using experimental::SerialDomain;
}  // namespace faio
