/**
 * @file test_coroutine.cpp
 * @brief 协程结果、组合、等待协议、停止边界与序列的单元测试。
 */
#include <faio/coroutine/composition.hpp>
#include <faio/coroutine/lifecycle.hpp>
#include <faio/detail/coroutine/context/execution_binding.hpp>
#include <faio/detail/coroutine/lifetime/reference.hpp>
#include <faio/detail/coroutine/wait/completion_event.hpp>
#include <faio/detail/sync/latch.hpp>
#include <faio/runtime/default.hpp>
#include <faio/runtime/instance.hpp>
#include <gtest/gtest.h>
#include <array>
#include <algorithm>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <expected>
#include <latch>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>
#include <faio/detail/coroutine/context/context_scope.hpp>
#include <faio/detail/coroutine/launch/root_task.hpp>
#include <faio/detail/coroutine/task.hpp>
#include <deque>
#include <atomic>
#include <faio/coroutine/sequence.hpp>

namespace {
using faio::Task;
using faio::TaskOutcome;
using Status = faio::TaskOutcomeStatus;
using faio::runtime::CurrentThreadRuntime;

/** @brief 记录唯一待恢复句柄，由测试显式驱动。 */
class TestScheduler {
 public:
  std::coroutine_handle<> pending_;

  /** @brief 模拟单线程调度器的入队操作。 */
  void enqueue(std::coroutine_handle<> work) { pending_ = work; }
};

namespace detail = faio::detail;

static_assert(std::same_as<decltype(faio::settle(std::declval<Task<int, TestScheduler>>())),
                           Task<TaskOutcome<int>, TestScheduler>>);

/** @brief 仅在任务实际启动时记录，并返回普通值。 */
Task<int> observed_value(int& starts) {
  ++starts;
  co_return 42;
}

/** @brief 验证仍使用原静态调度器，并通过 yield 实际投递一次。 */
Task<int, TestScheduler> value_on_custom_scheduler(TestScheduler& scheduler) {
  const auto bound = co_await faio::this_coro::scheduler();
  EXPECT_EQ(bound.native_handle(), &scheduler);
  co_await faio::this_coro::yield();
  co_return 31;
}

/** @brief 正常完成一个无值任务。 */
Task<void> returns_void() {
  co_return;
}

/** @brief 抛出标准异常，供外层捕获。 */
Task<int> throws_standard() {
  throw std::runtime_error("child error");
  co_return 0;
}

/** @brief 抛出标准异常体系以外的异常，供外层捕获。 */
Task<void> throws_nonstandard() {
  throw 123;
  co_return;
}

/** @brief 直接抛出取消异常，由调用方判断是否有匹配的停止请求。 */
Task<void> throws_cancelled() {
  throw faio::OperationCancelled{};
  co_return;
}

/** @brief 返回业务层 expected，通过正常返回值传递业务错误。 */
Task<std::expected<int, int>> expected_value() {
  co_return std::unexpected{7};
}

/** @brief 构造只能移动的成功结果。 */
Task<std::unique_ptr<int>> unique_value() {
  co_return std::make_unique<int>(17);
}

/** @brief 分别记录各阶段的移动次数。 */
struct move_control_t {
  int moves_{};
  int throw_on_{};
  bool cancellation_error_{};
};

/** @brief 能在指定移动阶段失败且不可复制的结果。 */
class StagedValue {
 public:
  move_control_t& control_;

  explicit StagedValue(move_control_t& state) noexcept : control_(state) {}

  StagedValue(const StagedValue&) = delete;
  void* operator new(std::size_t) = delete;

  StagedValue(StagedValue&& previous) : control_(previous.control_) {
    ++control_.moves_;
    if (control_.moves_ != control_.throw_on_)
      return;
    if (control_.cancellation_error_)
      throw faio::OperationCancelled{};
    throw std::runtime_error("result move");
  }
};

/** @brief 直接用构造实参发布值，首次移动发生在父协程恢复时。 */
Task<StagedValue> result_move(move_control_t& control) {
  co_return control;
}

/** @brief 先记录实际使用的运行时令牌并报告即将等待，再等待可取消的门闩。 */
Task<void> wait_until_cancelled(faio::sync::Latch& entered,
                                faio::sync::Latch& gate,
                                std::stop_token& child_token) {
  child_token = co_await faio::this_coro::stop_token();
  entered.count_down();
  co_await gate.wait();
}

/** @brief 不可取消地等待正常完成，检查该任务收到停止请求后仍返回业务值。 */
Task<int> return_after_stop(faio::sync::Latch& entered, faio::detail::CompletionEvent& gate) {
  const auto child_token = co_await faio::this_coro::stop_token();
  entered.count_down();
  co_await gate.wait();
  EXPECT_TRUE(child_token.stop_requested());
  co_return 19;
}

/** @brief 测试可取消的等待是否实际停止，以及取消异常的转换。 */
Task<void> check_cancellable_wait() {
  faio::sync::Latch entered{1};
  faio::sync::Latch gate{1};
  std::stop_token child_token;
  auto job = faio::spawn(faio::settle(wait_until_cancelled(entered, gate, child_token)));

  co_await entered.wait();
  EXPECT_TRUE(child_token.stop_possible());
  EXPECT_EQ(child_token, job.stop_token());
  EXPECT_FALSE(job.done());
  job.request_stop();
  EXPECT_FALSE(gate.try_wait());

  auto result = co_await job;
  EXPECT_TRUE(child_token.stop_requested());
  EXPECT_EQ(result.status(), Status::STOPPED);
  EXPECT_NE(result.exception(), nullptr);
  EXPECT_THROW(result.value_or_throw(), faio::OperationCancelled);
  EXPECT_EQ(result.status(), Status::STOPPED);
}

/** @brief 停止请求不提前交付未完成的子任务。 */
Task<void> check_normal_value_after_stop() {
  faio::sync::Latch entered{1};
  faio::detail::CompletionEvent gate;
  auto job = faio::spawn(faio::settle(return_after_stop(entered, gate)));

  co_await entered.wait();
  EXPECT_FALSE(job.done());
  job.request_stop();
  EXPECT_FALSE(job.done());
  gate.notify();

  auto result = co_await job;
  EXPECT_EQ(result.status(), Status::VALUE);
  EXPECT_EQ(result.exception(), nullptr);
  EXPECT_EQ(result.take_value(), 19);
}

/** @brief 已请求停止时，区分子任务的实际终态与提取值时抛出的取消异常。 */
Task<void> check_cancel_shaped_transfer_error(move_control_t& control) {
  auto job = faio::spawn(faio::settle(result_move(control)));
  job.request_stop();
  auto result = co_await job;
  EXPECT_EQ(result.status(), Status::ERROR_VALUE);
  EXPECT_NE(result.exception(), nullptr);
  EXPECT_THROW(result.value_or_throw(), faio::OperationCancelled);
  EXPECT_EQ(control.moves_, control.throw_on_);
}

/** @brief 提交的根任务和入口根任务会在 block_on 返回前完成注销。 */
TEST(CoroutineLifetime, BlockOnReclaimsRegisteredRoots) {
  CurrentThreadRuntime executor;
  faio::TaskLifetimeRef roots;
  int starts = 0;
  executor.block_on([](faio::TaskLifetimeRef& roots, int& starts) -> Task<void> {
    roots = detail::current_task_lifetime();
    auto work = faio::spawn(observed_value(starts));
    EXPECT_TRUE(roots);
    if (roots) {
      EXPECT_GE(roots.native_handle()->count(), 2u);
    }
    EXPECT_EQ(co_await work, 42);
  }(roots, starts));

  ASSERT_TRUE(roots);
  EXPECT_EQ(roots.native_handle()->count(), 0u);
  EXPECT_EQ(starts, 1);
}

TEST(CoroutineOutcome, ValueAndVoidAreConsumedOnlyOnce) {
  auto result = TaskOutcome<std::unique_ptr<int>>::from_value(std::make_unique<int>(13));
  EXPECT_EQ(result.status(), Status::VALUE);
  EXPECT_EQ(result.exception(), nullptr);
  const auto value = result.take_value();
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(*value, 13);
  EXPECT_EQ(result.status(), Status::VALUE);
  EXPECT_THROW((void)result.take_value(), std::logic_error);
  EXPECT_THROW((void)result.value_or_throw(), std::logic_error);

  auto empty_value = TaskOutcome<void>::from_value();
  EXPECT_EQ(empty_value.status(), Status::VALUE);
  EXPECT_EQ(empty_value.exception(), nullptr);
  EXPECT_NO_THROW(empty_value.value_or_throw());
  EXPECT_EQ(empty_value.status(), Status::VALUE);
  EXPECT_THROW(empty_value.take_value(), std::logic_error);
}

TEST(CoroutineOutcome, ErrorAndStoppedPreserveDistinctStatesAndExceptionIdentity) {
  const auto failure = std::make_exception_ptr(std::runtime_error("outcome error"));
  auto error = TaskOutcome<int>::from_error(failure);
  EXPECT_EQ(error.status(), Status::ERROR_VALUE);
  EXPECT_EQ(error.exception(), failure);
  EXPECT_THROW((void)error.value_or_throw(), std::runtime_error);
  EXPECT_EQ(error.status(), Status::ERROR_VALUE);

  const auto cancellation = std::make_exception_ptr(faio::OperationCancelled{});
  auto stopped = TaskOutcome<void>::from_stopped(cancellation);
  EXPECT_EQ(stopped.status(), Status::STOPPED);
  EXPECT_EQ(stopped.exception(), cancellation);
  EXPECT_THROW(stopped.value_or_throw(), faio::OperationCancelled);
  EXPECT_EQ(stopped.status(), Status::STOPPED);

  auto unexplained = TaskOutcome<int>::from_stopped();
  EXPECT_EQ(unexplained.status(), Status::STOPPED);
  EXPECT_EQ(unexplained.exception(), nullptr);
  EXPECT_THROW((void)unexplained.value_or_throw(), faio::OperationCancelled);
}

TEST(CoroutineOutcome, ConsumerMoveFailureDoesNotRewritePublishedState) {
  move_control_t control;
  CurrentThreadRuntime runtime;
  auto result = runtime.block_on(faio::settle(result_move(control)));
  EXPECT_EQ(result.status(), Status::VALUE);
  EXPECT_EQ(result.exception(), nullptr);

  control.throw_on_ = control.moves_ + 1;
  EXPECT_THROW((void)result.take_value(), std::runtime_error);
  EXPECT_EQ(result.status(), Status::VALUE);
  EXPECT_EQ(result.exception(), nullptr);
  EXPECT_EQ(control.moves_, control.throw_on_);
  EXPECT_THROW((void)result.take_value(), std::logic_error);
  EXPECT_EQ(control.moves_, control.throw_on_);
}

TEST(CoroutineSettle, WrapperIsLazyAndPreservesValueAndVoid) {
  CurrentThreadRuntime runtime;
  int starts = 0;
  auto settled = faio::settle(observed_value(starts));
  EXPECT_EQ(starts, 0);
  auto value = runtime.block_on(std::move(settled));
  EXPECT_EQ(starts, 1);
  EXPECT_EQ(value.status(), Status::VALUE);
  EXPECT_EQ(value.value_or_throw(), 42);

  auto done = runtime.block_on(faio::settle(returns_void()));
  EXPECT_EQ(done.status(), Status::VALUE);
  EXPECT_EQ(done.exception(), nullptr);
  EXPECT_NO_THROW(done.value_or_throw());
}

TEST(CoroutineSettle, PreservesCustomSchedulerThroughRealEnqueueAndResume) {
  TestScheduler scheduler;
  detail::ScopedThreadContext thread;
  int local_state{};
  detail::ExecutionThreadBinding<TestScheduler> binding{
      faio::BasicSchedulerRef<TestScheduler>{scheduler}, {}, local_state, 0};
  detail::ExecutionThreadGuard attached{binding};

  auto settled = faio::settle(value_on_custom_scheduler(scheduler)).operator co_await();
  ASSERT_FALSE(settled.await_ready());
  auto started = settled.await_suspend(std::noop_coroutine());
  started.resume();
  ASSERT_NE(scheduler.pending_, nullptr);

  const auto next = std::exchange(scheduler.pending_, {});
  next.resume();
  ASSERT_TRUE(started.done());
  EXPECT_EQ(scheduler.pending_, nullptr);
  auto outcome = settled.await_resume();
  EXPECT_EQ(outcome.status(), Status::VALUE);
  EXPECT_EQ(outcome.take_value(), 31);
}

TEST(CoroutineSettle, MoveOnlyAndBusinessExpectedAreValues) {
  CurrentThreadRuntime runtime;
  auto outcome = runtime.block_on(faio::settle(unique_value()));
  EXPECT_EQ(outcome.status(), Status::VALUE);
  const auto owned = outcome.value_or_throw();
  ASSERT_NE(owned, nullptr);
  EXPECT_EQ(*owned, 17);

  auto expected = runtime.block_on(faio::settle(expected_value()));
  EXPECT_EQ(expected.status(), Status::VALUE);
  EXPECT_EQ(expected.exception(), nullptr);
  const auto business_result = expected.take_value();
  ASSERT_FALSE(business_result.has_value());
  EXPECT_EQ(business_result.error(), 7);
}

TEST(CoroutineSettle, ErrorsIncludingUnexpectedCancellationAndEmptyTaskAreObserved) {
  CurrentThreadRuntime runtime;
  auto standard = runtime.block_on(faio::settle(throws_standard()));
  EXPECT_EQ(standard.status(), Status::ERROR_VALUE);
  ASSERT_NE(standard.exception(), nullptr);
  EXPECT_THROW((void)standard.value_or_throw(), std::runtime_error);

  auto raw = runtime.block_on(faio::settle(throws_nonstandard()));
  EXPECT_EQ(raw.status(), Status::ERROR_VALUE);
  try {
    raw.value_or_throw();
    ADD_FAILURE() << "expected the child's nonstandard exception";
  } catch (int code) {
    EXPECT_EQ(code, 123);
  }

  auto unexpected_stop = runtime.block_on(faio::settle(throws_cancelled()));
  EXPECT_EQ(unexpected_stop.status(), Status::ERROR_VALUE);
  EXPECT_THROW(unexpected_stop.value_or_throw(), faio::OperationCancelled);

  auto empty = runtime.block_on(faio::settle(Task<int>{}));
  EXPECT_EQ(empty.status(), Status::ERROR_VALUE);
  EXPECT_THROW((void)empty.value_or_throw(), std::logic_error);
  EXPECT_THROW(runtime.block_on(Task<int>{}), std::logic_error);
  EXPECT_THROW(runtime.block_on(throws_standard()), std::runtime_error);
  EXPECT_THROW(runtime.block_on(throws_cancelled()), faio::OperationCancelled);
}

TEST(CoroutineSettle, MatchingCancellationBecomesStopped) {
  CurrentThreadRuntime runtime;
  runtime.block_on(check_cancellable_wait());
}

TEST(CoroutineSettle, StopRequestDoesNotPreemptReturningAValue) {
  CurrentThreadRuntime runtime;
  runtime.block_on(check_normal_value_after_stop());
}

TEST(CoroutineSettle, ProducerValueTransferFailuresPublishError) {
  CurrentThreadRuntime runtime;
  move_control_t ordinary_failure{.throw_on_ = 2};
  auto error = runtime.block_on(faio::settle(result_move(ordinary_failure)));
  EXPECT_EQ(error.status(), Status::ERROR_VALUE);
  ASSERT_NE(error.exception(), nullptr);
  EXPECT_THROW((void)error.value_or_throw(), std::runtime_error);
  EXPECT_EQ(ordinary_failure.moves_, 2);

  for (const int fail_on : {1, 2}) {
    SCOPED_TRACE(fail_on);
    move_control_t cancellation{.throw_on_ = fail_on, .cancellation_error_ = true};
    runtime.block_on(check_cancel_shaped_transfer_error(cancellation));
  }
}

/** @brief 原样重抛已有异常，供调用方检查异常对象身份。 */
Task<void> rethrow_task(std::exception_ptr failure) {
  std::rethrow_exception(failure);
  co_return;
}

/** @brief 返回当前协程帧使用的停止令牌。 */
Task<std::stop_token> read_task_stop_token() {
  co_return co_await faio::this_coro::stop_token();
}

TEST(CoroutineCleanup, FactoriesAreLazyAndRunOnceAfterStarting) {
  CurrentThreadRuntime runtime;
  int body_calls = 0;
  int cleanup_calls = 0;
  const auto body = [&] {
    ++body_calls;
    return unique_value();
  };
  const auto cleanup = [&](const faio::task_exit_t& exit) {
    ++cleanup_calls;
    EXPECT_EQ(exit.status_, faio::task_exit_t::Kind::SUCCEEDED);
    EXPECT_EQ(exit.exception_, nullptr);
    return returns_void();
  };
  {
    auto unstarted = faio::with_cleanup(body, cleanup);
    EXPECT_EQ(body_calls, 0);
    EXPECT_EQ(cleanup_calls, 0);
  }
  EXPECT_EQ(body_calls, 0);
  EXPECT_EQ(cleanup_calls, 0);

  auto owned = runtime.block_on(faio::with_cleanup(body, cleanup));
  EXPECT_EQ(body_calls, 1);
  EXPECT_EQ(cleanup_calls, 1);
  ASSERT_NE(owned, nullptr);
  EXPECT_EQ(*owned, 17);
  EXPECT_NO_THROW(runtime.block_on(faio::with_cleanup(returns_void, cleanup)));
  EXPECT_EQ(cleanup_calls, 2);
}

TEST(CoroutineCleanup, SynchronousBodyFactoryFailureStillRunsCleanupExactlyOnce) {
  CurrentThreadRuntime runtime;
  const auto failure = std::make_exception_ptr(std::runtime_error("body factory"));
  int cleanup_calls = 0;
  auto wrapped = faio::with_cleanup([&]() -> Task<int> { std::rethrow_exception(failure); },
                                    [&](const faio::task_exit_t& exit) {
                                      ++cleanup_calls;
                                      EXPECT_EQ(exit.status_, faio::task_exit_t::Kind::FAILED);
                                      EXPECT_EQ(exit.exception_, failure);
                                      return returns_void();
                                    });
  try {
    (void)runtime.block_on(std::move(wrapped));
    ADD_FAILURE() << "expected the original body factory failure";
  } catch (const std::runtime_error&) {
    EXPECT_EQ(std::current_exception(), failure);
  }
  EXPECT_EQ(cleanup_calls, 1);
}

TEST(CoroutineCleanup, SynchronousCleanupFactoryFailureSupersedesSuccess) {
  CurrentThreadRuntime runtime;
  const auto failure = std::make_exception_ptr(std::runtime_error("cleanup factory"));
  auto wrapped = faio::with_cleanup(returns_void, [&](const faio::task_exit_t& exit) -> Task<void> {
    EXPECT_EQ(exit.status_, faio::task_exit_t::Kind::SUCCEEDED);
    EXPECT_EQ(exit.exception_, nullptr);
    std::rethrow_exception(failure);
  });
  try {
    runtime.block_on(std::move(wrapped));
    ADD_FAILURE() << "expected the original cleanup factory failure";
  } catch (const std::runtime_error&) {
    EXPECT_EQ(std::current_exception(), failure);
  }
}

TEST(CoroutineCleanup, DoubleFailurePreservesBodyAndCleanupExceptionsInOrder) {
  CurrentThreadRuntime runtime;
  const auto primary = std::make_exception_ptr(33);
  const auto secondary = std::make_exception_ptr(std::runtime_error("cleanup task"));
  int cleanup_calls = 0;
  auto wrapped = faio::with_cleanup([&] { return rethrow_task(primary); },
                                    [&](const faio::task_exit_t& exit) {
                                      ++cleanup_calls;
                                      EXPECT_EQ(exit.status_, faio::task_exit_t::Kind::FAILED);
                                      EXPECT_EQ(exit.exception_, primary);
                                      return rethrow_task(secondary);
                                    });
  try {
    runtime.block_on(std::move(wrapped));
    ADD_FAILURE() << "expected both exceptions";
  } catch (const faio::CleanupError& failure) {
    EXPECT_EQ(failure.primary(), primary);
    EXPECT_EQ(failure.secondary(), secondary);
  }
  EXPECT_EQ(cleanup_calls, 1);
}

TEST(CoroutineCleanup, UnexpectedCancellationIsAnOrdinaryFailure) {
  CurrentThreadRuntime runtime;
  const auto failure = std::make_exception_ptr(faio::OperationCancelled{});
  auto wrapped = faio::with_cleanup([&] { return rethrow_task(failure); },
                                    [&](const faio::task_exit_t& exit) {
                                      EXPECT_EQ(exit.status_, faio::task_exit_t::Kind::FAILED);
                                      EXPECT_EQ(exit.exception_, failure);
                                      return returns_void();
                                    });
  try {
    runtime.block_on(std::move(wrapped));
    ADD_FAILURE() << "expected the original cancellation-shaped failure";
  } catch (const faio::OperationCancelled&) {
    EXPECT_EQ(std::current_exception(), failure);
  }
}

/** @brief 验证 cleanup 会挂起、沿用词法调度域，且不向子任务传播停止请求。 */
Task<void> check_cleanup_waits_after_body_cancellation(bool request_before_start) {
  faio::sync::Latch body_entered{1};
  faio::sync::Latch body_gate{1};
  faio::sync::Latch cleanup_entered{1};
  faio::sync::Latch cleanup_gate{1};
  std::stop_token body_token;
  std::stop_token cleanup_token;
  std::exception_ptr body_failure;
  const void* body_scope{};
  bool cleanup_done = false;
  bool body_started_with_stop = false;
  int cleanup_calls = 0;

  auto job = faio::spawn(faio::with_cleanup(
      [&]() -> Task<void> {
        body_token = co_await faio::this_coro::stop_token();
        body_scope = detail::current_task_context().scope_;
        body_started_with_stop = body_token.stop_requested();
        body_entered.count_down();
        co_await body_gate.wait();
      },
      [&](const faio::task_exit_t& exit) -> Task<void> {
        ++cleanup_calls;
        EXPECT_EQ(exit.status_, faio::task_exit_t::Kind::CANCELLED);
        body_failure = exit.exception_;
        cleanup_token = co_await faio::this_coro::stop_token();
        EXPECT_TRUE(cleanup_token.stop_possible());
        EXPECT_FALSE(cleanup_token.stop_requested());
        EXPECT_NE(cleanup_token, body_token);
        EXPECT_EQ(detail::current_task_context().scope_, body_scope);
        const auto child_token = co_await read_task_stop_token();
        EXPECT_EQ(child_token, cleanup_token);
        cleanup_entered.count_down();
        co_await cleanup_gate.wait();
        EXPECT_FALSE(exit.exception_ == nullptr);
        EXPECT_EQ(exit.exception_, body_failure);
        EXPECT_FALSE(cleanup_token.stop_requested());
        cleanup_done = true;
      }));

  const auto wrapper_token = job.stop_token();
  if (request_before_start)
    job.request_stop();
  co_await body_entered.wait();
  EXPECT_EQ(body_token, wrapper_token);
  EXPECT_EQ(body_started_with_stop, request_before_start);
  if (!request_before_start)
    job.request_stop();
  EXPECT_TRUE(wrapper_token.stop_requested());
  EXPECT_TRUE(body_token.stop_requested());
  EXPECT_FALSE(body_gate.try_wait());

  co_await cleanup_entered.wait();
  EXPECT_FALSE(job.done());
  EXPECT_FALSE(cleanup_done);
  EXPECT_FALSE(cleanup_token.stop_requested());
  job.request_stop();
  EXPECT_FALSE(cleanup_token.stop_requested());
  cleanup_gate.count_down();

  try {
    co_await job;
    ADD_FAILURE() << "expected the body's original cancellation";
  } catch (const faio::OperationCancelled&) {
    EXPECT_EQ(std::current_exception(), body_failure);
  }
  EXPECT_TRUE(cleanup_done);
  EXPECT_EQ(cleanup_calls, 1);
}

TEST(CoroutineCleanup, BeforeStartAndInFlightStopWaitForIndependentCleanup) {
  CurrentThreadRuntime runtime;
  runtime.block_on(check_cleanup_waits_after_body_cancellation(true));
  runtime.block_on(check_cleanup_waits_after_body_cancellation(false));
}

/** @brief 对仍在正常执行的 body 请求停止，确认 cleanup 不会提前启动或交付结果。 */
Task<void> check_stop_without_cancelling_body() {
  faio::sync::Latch body_entered{1};
  faio::detail::CompletionEvent body_gate;
  faio::sync::Latch cleanup_entered{1};
  faio::sync::Latch cleanup_gate{1};
  std::stop_token cleanup_token;
  int cleanup_calls = 0;
  auto job =
      faio::spawn(faio::with_cleanup([&] { return return_after_stop(body_entered, body_gate); },
                                     [&](const faio::task_exit_t& exit) -> Task<void> {
                                       ++cleanup_calls;
                                       EXPECT_EQ(exit.status_, faio::task_exit_t::Kind::SUCCEEDED);
                                       EXPECT_EQ(exit.exception_, nullptr);
                                       cleanup_token = co_await faio::this_coro::stop_token();
                                       cleanup_entered.count_down();
                                       co_await cleanup_gate.wait();
                                     }));

  co_await body_entered.wait();
  job.request_stop();
  EXPECT_FALSE(job.done());
  EXPECT_EQ(cleanup_calls, 0);
  body_gate.notify();

  co_await cleanup_entered.wait();
  job.request_stop();
  EXPECT_TRUE(cleanup_token.stop_possible());
  EXPECT_FALSE(cleanup_token.stop_requested());
  EXPECT_FALSE(job.done());
  cleanup_gate.count_down();
  EXPECT_EQ(co_await job, 19);
  EXPECT_EQ(cleanup_calls, 1);
}

TEST(CoroutineCleanup, RequestedStopAloneDoesNotChangeSuccessfulExit) {
  CurrentThreadRuntime runtime;
  runtime.block_on(check_stop_without_cancelling_body());
}

TEST(CoroutineCleanup, NestedCleanupCompletesInLexicalOrder) {
  CurrentThreadRuntime runtime;
  std::vector<int> events;
  auto wrapped = faio::with_cleanup(
      [&]() -> Task<void> {
        events.push_back(1);
        co_await faio::with_cleanup(
            [&]() -> Task<void> {
              events.push_back(2);
              co_return;
            },
            [&](const faio::task_exit_t& exit) -> Task<void> {
              EXPECT_EQ(exit.status_, faio::task_exit_t::Kind::SUCCEEDED);
              events.push_back(3);
              co_await faio::this_coro::yield();
              events.push_back(4);
            });
        events.push_back(5);
      },
      [&](const faio::task_exit_t& exit) -> Task<void> {
        EXPECT_EQ(exit.status_, faio::task_exit_t::Kind::SUCCEEDED);
        events.push_back(6);
        co_await faio::this_coro::yield();
        events.push_back(7);
      });
  runtime.block_on(std::move(wrapped));
  EXPECT_EQ(events, (std::vector{1, 2, 3, 4, 5, 6, 7}));
}

/** @brief 记录已接纳分支的实际执行次数。 */
Task<void> mark_restricted_child(int& runs) {
  ++runs;
  co_return;
}

/** @brief 填满私有队列，测试 join_all 部分接纳失败后是否排空任务。 */
Task<void> saturate_private_queue(std::array<int, 6>& runs) {
  std::vector<Task<void>> branches;
  branches.reserve(runs.size());
  for (auto& counter : runs)
    branches.push_back(mark_restricted_child(counter));
  co_await faio::join_all(std::move(branches));
}

TEST(CoroutineCleanup, RestrictedQueueFailureDrainsAndStillRunsCleanup) {
  CurrentThreadRuntime runtime{faio::ConfigBuilder{}.set_no_stealing_queue_capacity(4).build()};
  std::array<int, 6> runs{};
  bool cleanup_finished = false;
  auto wrapped =
      faio::with_cleanup([&] { return saturate_private_queue(runs); },
                         [&](const faio::task_exit_t& exit) -> Task<void> {
                           EXPECT_EQ(exit.status_, faio::task_exit_t::Kind::FAILED);
                           EXPECT_EQ(runs, (std::array{1, 1, 1, 0, 0, 0}));
                           EXPECT_TRUE(detail::current_task_context().scheduling_.no_stealing_);
                           co_await faio::this_coro::yield();
                           EXPECT_TRUE(detail::current_task_context().scheduling_.no_stealing_);
                           cleanup_finished = true;
                         });
  EXPECT_THROW(runtime.block_on(std::move(wrapped).with_no_stealing()), std::overflow_error);
  EXPECT_TRUE(cleanup_finished);
  EXPECT_EQ(runs, (std::array{1, 1, 1, 0, 0, 0}));
}

/** @brief 等待测试允许交付，再记录实际完成次序。 */
Task<std::unique_ptr<int>> group_value(faio::sync::Latch& gate,
                                       std::vector<int>& order,
                                       int value) {
  co_await gate.wait();
  order.push_back(value);
  co_return std::make_unique<int>(value);
}

/** @brief 关闭接纳后校验特定错误码，被拒绝的任务不能实际启动。 */
void expect_closed_group(faio::TaskGroupContext& context, int& starts) {
  try {
    (void)context.spawn_observed(observed_value(starts));
    ADD_FAILURE() << "closed group accepted a new child";
  } catch (const std::system_error& failure) {
    EXPECT_EQ(failure.code(), faio::make_error_code(faio::TaskGroupErrc::CLOSED));
  }
}

TEST(CoroutineGroup, ResultsFollowAdmissionOrderAndHandlesAreOneShot) {
  CurrentThreadRuntime runtime;
  faio::sync::Latch first_gate{1};
  faio::sync::Latch second_gate{1};
  std::vector<int> execution_order;
  int rejected_starts = 0;
  auto result = runtime.block_on(faio::task_group(
      faio::group_options_t{faio::GroupErrorPolicy::COLLECT_ALL},
      [&](faio::TaskGroupContext& context) -> Task<int> {
        auto first = context.spawn_observed(group_value(first_gate, execution_order, 1));
        auto second = context.spawn_observed(group_value(second_gate, execution_order, 2));
        context.close();
        context.close();
        expect_closed_group(context, rejected_starts);

        second_gate.count_down();
        auto second_result = co_await second;
        const auto second_value = second_result.take_value();
        EXPECT_EQ(second_value ? *second_value : -1, 2);
        bool duplicate_rejected = false;
        try {
          (void)co_await std::move(second);
        } catch (const std::logic_error&) {
          duplicate_rejected = true;
        }
        EXPECT_TRUE(duplicate_rejected);

        first_gate.count_down();
        auto first_result = co_await std::move(first);
        const auto first_value = first_result.take_value();
        EXPECT_EQ(first_value ? *first_value : -1, 1);
        co_return 41;
      }));
  EXPECT_EQ(result.body_.take_value(), 41);
  EXPECT_EQ(execution_order, (std::vector{2, 1}));
  EXPECT_EQ(rejected_starts, 0);
  ASSERT_EQ(result.children_.size(), 2U);
  for (std::size_t index = 0; index < result.children_.size(); ++index) {
    EXPECT_EQ(result.children_[index].index_, index);
    EXPECT_EQ(result.children_[index].status_, Status::VALUE);
    EXPECT_EQ(result.children_[index].exception_, nullptr);
  }
}

TEST(CoroutineGroup, ConcurrentCloseAndAdmissionEitherAcceptsOrRejectsExactlyOnce) {
  CurrentThreadRuntime runtime;
  for (int attempt = 0; attempt < 12; ++attempt) {
    SCOPED_TRACE(attempt);
    int starts = 0;
    bool accepted = false;
    bool rejected = false;
    auto result = runtime.block_on(faio::task_group(
        faio::group_options_t{}, [&](faio::TaskGroupContext& context) -> Task<void> {
          std::optional<faio::ScopedJoinHandle<int>> child;
          {
            std::latch start{2};
            const std::jthread closer{[&] {
              start.arrive_and_wait();
              context.close();
            }};
            start.arrive_and_wait();
            try {
              child.emplace(context.spawn_observed(observed_value(starts)));
              accepted = true;
            } catch (const std::system_error& failure) {
              EXPECT_EQ(failure.code(), faio::make_error_code(faio::TaskGroupErrc::CLOSED));
              rejected = true;
            }
          }
          if (child) {
            auto outcome = co_await *child;
            EXPECT_EQ(outcome.take_value(), 42);
          }
        }));

    EXPECT_NE(accepted, rejected);
    EXPECT_EQ(result.body_.status(), Status::VALUE);
    ASSERT_EQ(result.children_.size(), accepted ? 1U : 0U);
    EXPECT_EQ(starts, accepted ? 1 : 0);
    if (accepted) {
      EXPECT_EQ(result.children_.front().index_, 0U);
      EXPECT_EQ(result.children_.front().status_, Status::VALUE);
    }
  }
}

/** @brief 在另一词法任务中尝试领取已离开主体作用域的句柄。 */
Task<void> await_escaped_group_handle(faio::ScopedJoinHandle<int>& handle) {
  (void)co_await handle;
}

TEST(CoroutineGroup, EscapedHandleCannotBeConsumedAfterBodyExits) {
  CurrentThreadRuntime runtime;
  std::optional<faio::ScopedJoinHandle<int>> escaped;
  int starts = 0;
  auto result = runtime.block_on(
      faio::task_group(faio::group_options_t{}, [&](faio::TaskGroupContext& context) -> Task<void> {
        escaped.emplace(context.spawn_observed(observed_value(starts)));
        co_return;
      }));

  EXPECT_EQ(starts, 1);
  EXPECT_EQ(result.body_.status(), Status::VALUE);
  ASSERT_EQ(result.children_.size(), 1U);
  EXPECT_EQ(result.children_.front().status_, Status::VALUE);
  ASSERT_TRUE(escaped.has_value());
  EXPECT_THROW(runtime.block_on(await_escaped_group_handle(*escaped)), std::logic_error);
}

TEST(CoroutineGroup, CollectAllKeepsSiblingsRunningAndRetainsEveryError) {
  CurrentThreadRuntime runtime;
  auto first_failure = std::make_exception_ptr(8);
  auto second_failure = std::make_exception_ptr(std::runtime_error("second child"));
  auto body_failure = std::make_exception_ptr(std::runtime_error("group body"));
  std::stop_token token;
  bool sibling_ran = false;
  auto result = runtime.block_on(
      faio::task_group(faio::group_options_t{faio::GroupErrorPolicy::COLLECT_ALL},
                       [&](faio::TaskGroupContext& context) -> Task<void> {
                         token = context.stop_token();
                         auto first = context.spawn_observed(rethrow_task(first_failure));
                         auto second = context.spawn_observed(rethrow_task(second_failure));
                         (void)context.spawn_observed([](bool& ran) -> Task<void> {
                           EXPECT_FALSE((co_await faio::this_coro::stop_token()).stop_requested());
                           ran = true;
                         }(sibling_ran));
                         const auto first_result = co_await first;
                         EXPECT_EQ(first_result.exception(), first_failure);
                         const auto second_result = co_await second;
                         EXPECT_EQ(second_result.exception(), second_failure);
                         EXPECT_FALSE(token.stop_requested());
                         std::rethrow_exception(body_failure);
                       }));
  EXPECT_TRUE(sibling_ran);
  EXPECT_FALSE(token.stop_requested());
  EXPECT_EQ(result.body_.status(), Status::ERROR_VALUE);
  EXPECT_EQ(result.body_.exception(), body_failure);
  ASSERT_EQ(result.children_.size(), 3U);
  EXPECT_EQ(result.children_[0].status_, Status::ERROR_VALUE);
  EXPECT_EQ(result.children_[0].exception_, first_failure);
  EXPECT_EQ(result.children_[1].status_, Status::ERROR_VALUE);
  EXPECT_EQ(result.children_[1].exception_, second_failure);
  EXPECT_EQ(result.children_[2].status_, Status::VALUE);
}

TEST(CoroutineGroup, DroppedHandleFailureIsObservedAndDoesNotEscape) {
  CurrentThreadRuntime runtime;
  const auto ignored = std::make_exception_ptr(17);
  auto result =
      runtime.block_on(faio::task_group(faio::group_options_t{faio::GroupErrorPolicy::COLLECT_ALL},
                                        [&](faio::TaskGroupContext& context) -> Task<void> {
                                          (void)context.spawn_observed(rethrow_task(ignored));
                                          co_return;
                                        }));

  EXPECT_EQ(result.body_.status(), Status::VALUE);
  ASSERT_EQ(result.children_.size(), 1U);
  EXPECT_EQ(result.children_.front().index_, 0U);
  EXPECT_EQ(result.children_.front().status_, Status::ERROR_VALUE);
  EXPECT_EQ(result.children_.front().exception_, ignored);
}

/** @brief 失败时先请求同组任务停止，等清理完成并结束资源借用后，任务组才算完成。 */
Task<void> check_group_failure_drains() {
  faio::sync::Latch peer_entered{1};
  faio::sync::Latch peer_gate{1};
  faio::sync::Latch cleanup_entered{1};
  faio::sync::Latch cleanup_gate{1};
  const auto sentinel = std::make_exception_ptr(67);
  std::stop_token group_token;
  std::stop_token peer_token;
  std::exception_ptr peer_cancel;
  bool cleaned = false;
  auto completion = faio::spawn(
      faio::task_group(faio::group_options_t{}, [&](faio::TaskGroupContext& context) -> Task<void> {
        group_token = context.stop_token();
        (void)context.spawn_observed(faio::with_cleanup(
            [&] { return wait_until_cancelled(peer_entered, peer_gate, peer_token); },
            [&](const faio::task_exit_t& exit) -> Task<void> {
              peer_cancel = exit.exception_;
              EXPECT_EQ(exit.status_, faio::task_exit_t::Kind::CANCELLED);
              cleanup_entered.count_down();
              co_await cleanup_gate.wait();
              cleaned = true;
            }));
        co_await peer_entered.wait();
        auto failure = context.spawn_observed(rethrow_task(sentinel));
        const auto observed = co_await failure;
        EXPECT_EQ(observed.status(), Status::ERROR_VALUE);
        EXPECT_EQ(observed.exception(), sentinel);
        EXPECT_TRUE(group_token.stop_requested());
      }));

  co_await cleanup_entered.wait();
  EXPECT_TRUE(group_token.stop_requested());
  EXPECT_TRUE(peer_token.stop_requested());
  EXPECT_FALSE(cleaned);
  EXPECT_FALSE(completion.done());
  cleanup_gate.count_down();

  auto result = co_await completion;
  EXPECT_TRUE(cleaned);
  EXPECT_EQ(result.body_.status(), Status::VALUE);
  EXPECT_NE(peer_cancel, nullptr);
  EXPECT_EQ(result.children_.size(), 2U);
  if (result.children_.size() == 2U) {
    EXPECT_EQ(result.children_[0].status_, Status::STOPPED);
    EXPECT_EQ(result.children_[0].exception_, peer_cancel);
    EXPECT_EQ(result.children_[1].status_, Status::ERROR_VALUE);
    EXPECT_EQ(result.children_[1].exception_, sentinel);
  }
}

TEST(CoroutineGroup, FailFastStopsSiblingsButWaitsForTheirCleanup) {
  CurrentThreadRuntime runtime;
  runtime.block_on(check_group_failure_drains());
}

/** @brief 分别观察停止请求和关闭操作，确认已接纳的任务全部退出后才返回组结果。 */
Task<void> check_group_close_and_parent_cancel() {
  faio::sync::Latch child_entered{1};
  faio::detail::CompletionEvent child_gate;
  faio::sync::Latch body_closed{1};
  std::stop_token group_token;
  int rejected_starts = 0;
  auto completion = faio::spawn(faio::task_group(
      faio::group_options_t{faio::GroupErrorPolicy::COLLECT_ALL},
      [&](faio::TaskGroupContext& context) -> Task<void> {
        group_token = context.stop_token();
        auto accepted = context.spawn_observed(return_after_stop(child_entered, child_gate));
        co_await child_entered.wait();
        context.close();
        expect_closed_group(context, rejected_starts);
        body_closed.count_down();
        auto result = co_await accepted;
        EXPECT_EQ(result.take_value(), 19);
      }));
  co_await body_closed.wait();
  EXPECT_TRUE(group_token.stop_possible());
  EXPECT_FALSE(group_token.stop_requested());
  EXPECT_FALSE(completion.done());
  completion.request_stop();
  EXPECT_TRUE(group_token.stop_requested());
  EXPECT_FALSE(completion.done());
  child_gate.notify();
  auto result = co_await completion;
  EXPECT_EQ(result.body_.status(), Status::VALUE);
  EXPECT_EQ(rejected_starts, 0);
  EXPECT_EQ(result.children_.size(), 1U);
  if (result.children_.size() == 1U) {
    EXPECT_EQ(result.children_.front().status_, Status::VALUE);
  }
}

TEST(CoroutineGroup, ParentStopDoesNotConflateCloseWithDrain) {
  CurrentThreadRuntime runtime;
  runtime.block_on(check_group_close_and_parent_cancel());
}

TEST(CoroutineGroup, NestedGroupsDrainLocallyWithoutUpstreamStop) {
  CurrentThreadRuntime runtime;
  int inner_calls = 0;
  auto outer = runtime.block_on(faio::task_group(
      faio::group_options_t{}, [&](faio::TaskGroupContext& outer_context) -> Task<void> {
        const auto outer_token = outer_context.stop_token();
        auto nested = co_await faio::task_group(
            faio::group_options_t{}, [&](faio::TaskGroupContext& inner_context) -> Task<int> {
              inner_context.request_stop();
              EXPECT_TRUE(inner_context.stop_token().stop_requested());
              (void)inner_context.spawn_observed(observed_value(inner_calls));
              co_return 32;
            });
        EXPECT_EQ(nested.body_.take_value(), 32);
        EXPECT_EQ(nested.children_.size(), 1U);
        EXPECT_FALSE(outer_token.stop_requested());
      }));
  EXPECT_EQ(inner_calls, 1);
  EXPECT_EQ(outer.body_.status(), Status::VALUE);
  EXPECT_TRUE(outer.children_.empty());
}

TEST(CoroutineGroup, RestrictedAdmissionFailureRollsBackAndLeavesQueueReusable) {
  CurrentThreadRuntime runtime{faio::ConfigBuilder{}.set_no_stealing_queue_capacity(4).build()};
  std::array<int, 6> runs{};
  auto result = runtime.block_on(
      faio::task_group(faio::group_options_t{faio::GroupErrorPolicy::COLLECT_ALL},
                       [&](faio::TaskGroupContext& context) -> Task<void> {
                         for (auto& count : runs)
                           (void)context.spawn_observed(mark_restricted_child(count));
                         co_return;
                       })
          .with_no_stealing());

  EXPECT_EQ(result.body_.status(), Status::ERROR_VALUE);
  EXPECT_THROW(result.body_.value_or_throw(), std::overflow_error);
  EXPECT_GT(result.children_.size(), 0U);
  EXPECT_LT(result.children_.size(), runs.size());
  for (std::size_t i = 0; i < runs.size(); ++i) {
    EXPECT_EQ(runs[i], i < result.children_.size() ? 1 : 0);
    if (i < result.children_.size()) {
      EXPECT_EQ(result.children_[i].index_, i);
      EXPECT_EQ(result.children_[i].status_, Status::VALUE);
    }
  }

  auto subsequent = runtime.block_on(
      faio::task_group(faio::group_options_t{}, [&](faio::TaskGroupContext& context) -> Task<void> {
        (void)context.spawn_observed(mark_restricted_child(runs.back()));
        co_return;
      }).with_no_stealing());
  EXPECT_EQ(subsequent.body_.status(), Status::VALUE);
  EXPECT_EQ(subsequent.children_.size(), 1U);
  EXPECT_EQ(runs.back(), 1);
}

/** @brief 记录输入任务的启动、退出和并发数。 */
struct window_observation_t {
  faio::sync::Latch first_window_{2};
  std::array<faio::detail::CompletionEvent, 4> gates_;
  std::array<unsigned, 4> starts_{};
  std::array<std::stop_token, 4> tokens_;
  unsigned active_{};
  unsigned peak_{};
  unsigned started_{};
};

/** @brief 等待测试放行后才释放并发名额。 */
Task<int> hold_limited_window(window_observation_t& window, std::size_t index) {
  window.tokens_[index] = co_await faio::this_coro::stop_token();
  ++window.starts_[index];
  ++window.active_;
  window.peak_ = std::max(window.peak_, window.active_);
  if (++window.started_ <= 2)
    window.first_window_.count_down();
  co_await window.gates_[index].wait();
  --window.active_;
  co_return static_cast<int>(index + 10);
}

/** @brief 让窗口在两个已运行的任务均未退出时接收停止请求。 */
Task<void> check_limited_window(bool stop_requested) {
  window_observation_t window;
  std::vector<Task<int>> jobs;
  for (std::size_t i = 0; i < window.gates_.size(); ++i)
    jobs.push_back(hold_limited_window(window, i));
  auto completion = faio::spawn(faio::join_all_limited(2, std::move(jobs)));

  co_await window.first_window_.wait();
  EXPECT_EQ(window.active_, 2U);
  EXPECT_EQ(window.peak_, 2U);
  EXPECT_EQ(window.starts_, (std::array{1U, 1U, 0U, 0U}));
  EXPECT_FALSE(completion.done());
  if (stop_requested) {
    completion.request_stop();
    EXPECT_TRUE(window.tokens_[0].stop_requested());
    EXPECT_TRUE(window.tokens_[1].stop_requested());
    EXPECT_FALSE(completion.done());
  }
  for (auto& gate : window.gates_)
    gate.notify();
  auto outcomes = co_await completion;
  EXPECT_EQ(window.active_, 0U);
  EXPECT_EQ(window.peak_, 2U);
  EXPECT_EQ(outcomes.size(), window.gates_.size());
  for (std::size_t i = 0; i < outcomes.size(); ++i) {
    if (stop_requested && i >= 2) {
      EXPECT_EQ(outcomes[i].status(), Status::STOPPED);
      EXPECT_EQ(outcomes[i].stop_reason(), faio::TaskStopReason::NOT_STARTED);
      EXPECT_EQ(window.starts_[i], 0U);
    } else {
      EXPECT_EQ(outcomes[i].status(), Status::VALUE);
      EXPECT_EQ(outcomes[i].take_value(), static_cast<int>(i + 10));
      EXPECT_EQ(window.starts_[i], 1U);
    }
  }
}

TEST(CoroutineGroup, LimitedJoinHonorsCapacityAndKeepsInputOrder) {
  CurrentThreadRuntime runtime;
  EXPECT_THROW((void)faio::join_all_limited(0, std::vector<Task<void>>{}), std::invalid_argument);
  auto empty = runtime.block_on(faio::join_all_limited(2, std::vector<Task<void>>{}));
  EXPECT_TRUE(empty.empty());
  runtime.block_on(check_limited_window(false));
}

TEST(CoroutineGroup, RestrictedLimitedJoinDrainsAfterOversizedWindowAdmissionFails) {
  CurrentThreadRuntime runtime{faio::ConfigBuilder{}.set_no_stealing_queue_capacity(4).build()};
  std::array<int, 6> starts{};
  std::vector<Task<int>> jobs;
  for (auto& counter : starts)
    jobs.push_back(observed_value(counter));

  auto outcomes = runtime.block_on(faio::join_all_limited(6, std::move(jobs)).with_no_stealing());
  ASSERT_EQ(outcomes.size(), starts.size());
  std::size_t failure_position = 0;
  while (failure_position < outcomes.size()
         && outcomes[failure_position].status() == Status::VALUE) {
    EXPECT_EQ(outcomes[failure_position].take_value(), 42);
    EXPECT_EQ(starts[failure_position], 1);
    ++failure_position;
  }
  ASSERT_GT(failure_position, 0U);
  ASSERT_LT(failure_position, outcomes.size());
  EXPECT_EQ(outcomes[failure_position].status(), Status::ERROR_VALUE);
  EXPECT_THROW((void)outcomes[failure_position].value_or_throw(), std::overflow_error);
  for (std::size_t index = failure_position; index < outcomes.size(); ++index) {
    EXPECT_EQ(starts[index], 0);
    if (index != failure_position) {
      EXPECT_EQ(outcomes[index].status(), Status::STOPPED);
      EXPECT_EQ(outcomes[index].stop_reason(), faio::TaskStopReason::NOT_STARTED);
    }
  }

  int subsequent_starts = 0;
  std::vector<Task<int>> subsequent_jobs;
  subsequent_jobs.push_back(observed_value(subsequent_starts));
  auto subsequent =
      runtime.block_on(faio::join_all_limited(1, std::move(subsequent_jobs)).with_no_stealing());
  ASSERT_EQ(subsequent.size(), 1U);
  EXPECT_EQ(subsequent.front().take_value(), 42);
  EXPECT_EQ(subsequent_starts, 1);
}

TEST(CoroutineGroup, LimitedJoinMarksUnstartedChildrenAfterParentStop) {
  CurrentThreadRuntime runtime;
  runtime.block_on(check_limited_window(true));
}

/** @brief 在窗口内让一个分支实际挂起后，再触发同组分支失败。 */
Task<void> fail_after_entry(faio::sync::Latch& entered, std::exception_ptr failure) {
  co_await entered.wait();
  std::rethrow_exception(failure);
}

TEST(CoroutineGroup, LimitedFailFastPartitionsFailureCancellationAndNotStarted) {
  CurrentThreadRuntime runtime;
  faio::sync::Latch entered{1};
  faio::sync::Latch gate{1};
  std::stop_token peer_token;
  int queued_starts = 0;
  const auto failure = std::make_exception_ptr(109);
  std::vector<Task<void>> jobs;
  jobs.push_back(fail_after_entry(entered, failure));
  jobs.push_back(wait_until_cancelled(entered, gate, peer_token));
  jobs.push_back([](int& starts) -> Task<void> {
    ++starts;
    co_return;
  }(queued_starts));

  const auto outcomes = runtime.block_on(faio::join_all_limited(2, std::move(jobs)));
  ASSERT_EQ(outcomes.size(), 3U);
  EXPECT_EQ(outcomes[0].status(), Status::ERROR_VALUE);
  EXPECT_EQ(outcomes[0].exception(), failure);
  EXPECT_EQ(outcomes[1].status(), Status::STOPPED);
  EXPECT_EQ(outcomes[1].stop_reason(), faio::TaskStopReason::REQUESTED);
  EXPECT_TRUE(peer_token.stop_requested());
  EXPECT_EQ(outcomes[2].status(), Status::STOPPED);
  EXPECT_EQ(outcomes[2].stop_reason(), faio::TaskStopReason::NOT_STARTED);
  EXPECT_EQ(queued_starts, 0);
}

/** @brief 保留原异常对象，也允许动态组合使用相同的任务类型。 */
Task<int> rethrow_int_task(std::exception_ptr failure) {
  std::rethrow_exception(failure);
  co_return 0;
}

TEST(CoroutineSettled, HeterogeneousJoinKeepsRepeatedTypesVoidAndMoveOnlyValues) {
  CurrentThreadRuntime runtime;
  int starts = 0;
  auto result = runtime.block_on(faio::join_settled(
      observed_value(starts), returns_void(), unique_value(), observed_value(starts)));
  static_assert(std::same_as<decltype(result),
                             std::tuple<TaskOutcome<int>,
                                        TaskOutcome<void>,
                                        TaskOutcome<std::unique_ptr<int>>,
                                        TaskOutcome<int>>>);
  EXPECT_EQ(starts, 2);
  EXPECT_EQ(std::get<0>(result).take_value(), 42);
  EXPECT_NO_THROW(std::get<1>(result).take_value());
  auto value = std::get<2>(result).take_value();
  ASSERT_TRUE(value);
  EXPECT_EQ(*value, 17);
  EXPECT_EQ(std::get<3>(result).take_value(), 42);
}

/** @brief 正常返回前记录两个时点的令牌和实际完成顺序。 */
Task<int> hold_settled_value(faio::detail::CompletionEvent& gate,
                             faio::sync::Latch& entered,
                             faio::detail::CompletionEvent& exited,
                             std::stop_token& token,
                             int value) {
  token = co_await faio::this_coro::stop_token();
  entered.count_down();
  co_await gate.wait();
  exited.notify();
  co_return value;
}

/** @brief 较慢输入始终保持未完成，直到同组失败和后序成功已经发生。 */
Task<void> check_settled_order_and_independent_failure() {
  faio::detail::CompletionEvent first_gate;
  faio::detail::CompletionEvent last_gate;
  faio::detail::CompletionEvent first_exit;
  faio::detail::CompletionEvent last_exit;
  faio::sync::Latch entered{2};
  std::stop_token first_token;
  std::stop_token last_token;
  const auto failure = std::make_exception_ptr(515);
  std::vector<Task<int>> jobs;
  jobs.push_back(hold_settled_value(first_gate, entered, first_exit, first_token, 10));
  jobs.push_back(rethrow_int_task(failure));
  jobs.push_back(hold_settled_value(last_gate, entered, last_exit, last_token, 30));
  auto operation = faio::spawn(faio::join_all_settled(std::move(jobs)));

  co_await entered.wait();
  last_gate.notify();
  co_await last_exit.wait();
  EXPECT_FALSE(first_token.stop_requested());
  EXPECT_FALSE(last_token.stop_requested());
  EXPECT_FALSE(operation.done());
  first_gate.notify();

  auto outcomes = co_await operation;
  EXPECT_TRUE(first_exit.wait().await_ready());
  EXPECT_EQ(outcomes.size(), 3U);
  if (outcomes.size() == 3U) {
    EXPECT_EQ(outcomes[0].take_value(), 10);
    EXPECT_EQ(outcomes[1].status(), Status::ERROR_VALUE);
    EXPECT_EQ(outcomes[1].exception(), failure);
    EXPECT_EQ(outcomes[2].take_value(), 30);
  }
}

TEST(CoroutineSettled, DynamicJoinKeepsInputOrderAndDoesNotStopSiblingsOnError) {
  CurrentThreadRuntime runtime;
  runtime.block_on(check_settled_order_and_independent_failure());
  const auto empty = runtime.block_on(faio::join_all_settled(std::vector<Task<int>>{}));
  EXPECT_TRUE(empty.empty());
}

TEST(CoroutineSettled, ProducerMoveFailureIsLocalAndConsumerMoveDoesNotRewriteValue) {
  CurrentThreadRuntime runtime;
  move_control_t failed{.throw_on_ = 2};
  move_control_t consumed{.throw_on_ = 3};
  auto outcomes = runtime.block_on(faio::join_settled(result_move(failed), result_move(consumed)));
  auto& failure = std::get<0>(outcomes);
  auto& success = std::get<1>(outcomes);
  EXPECT_EQ(failure.status(), Status::ERROR_VALUE);
  EXPECT_THROW((void)failure.value_or_throw(), std::runtime_error);
  EXPECT_EQ(success.status(), Status::VALUE);
  EXPECT_THROW((void)success.take_value(), std::runtime_error);
  EXPECT_EQ(success.status(), Status::VALUE);
  EXPECT_THROW((void)success.take_value(), std::logic_error);
}

struct partial_branch_observation_t {
  int starts_{};
  int exits_{};
  bool stopped_{};
};

/** @brief 在受限执行器上实际让出一次，验证已接纳的工作全部退出后才交付结果。 */
Task<int> observe_partial_branch(partial_branch_observation_t& observation) {
  ++observation.starts_;
  const auto token = co_await faio::this_coro::stop_token();
  co_await faio::this_coro::yield();
  observation.stopped_ = token.stop_requested();
  ++observation.exits_;
  co_return 85;
}

enum class PartialStop { PRESERVE, REQUEST };

/** @brief 记录实际接纳的输入前缀，确认失败位置之后的惰性任务均未启动。 */
void expect_partial_exit(const std::array<partial_branch_observation_t, 8>& branches,
                         PartialStop stop) {
  std::size_t accepted = 0;
  while (accepted < branches.size() && branches[accepted].starts_ != 0) {
    EXPECT_EQ(branches[accepted].starts_, 1);
    EXPECT_EQ(branches[accepted].exits_, 1);
    EXPECT_EQ(branches[accepted].stopped_, stop == PartialStop::REQUEST);
    ++accepted;
  }
  EXPECT_GT(accepted, 0U);
  EXPECT_LT(accepted, branches.size());
  for (std::size_t index = accepted; index < branches.size(); ++index) {
    EXPECT_EQ(branches[index].starts_, 0);
    EXPECT_EQ(branches[index].exits_, 0);
  }
}

TEST(CoroutineSettled, PartialAdmissionFailureDrainsAcceptedBranchesBeforeThrowing) {
  CurrentThreadRuntime runtime{faio::ConfigBuilder{}.set_no_stealing_queue_capacity(4).build()};
  std::array<partial_branch_observation_t, 8> branches{};
  std::vector<Task<int>> jobs;
  for (auto& branch : branches)
    jobs.push_back(observe_partial_branch(branch));

  auto join = faio::join_all_settled(std::move(jobs)).with_no_stealing();
  EXPECT_THROW((void)runtime.block_on(std::move(join)), std::overflow_error);
  expect_partial_exit(branches, PartialStop::PRESERVE);

  std::vector<Task<void>> subsequent_jobs;
  subsequent_jobs.push_back(returns_void());
  auto subsequent =
      runtime.block_on(faio::join_all_settled(std::move(subsequent_jobs)).with_no_stealing());
  ASSERT_EQ(subsequent.size(), 1U);
  EXPECT_EQ(subsequent.front().status(), Status::VALUE);
}

TEST(CoroutineSelectSuccess, ErrorThenSuccessUsesTheRepeatedVariantIndex) {
  CurrentThreadRuntime runtime;
  int starts = 0;
  const auto failure = std::make_exception_ptr(129);
  const auto result =
      runtime.block_on(faio::select_success(rethrow_int_task(failure), observed_value(starts)));
  EXPECT_EQ(starts, 1);
  EXPECT_EQ(result.winner_index_, 1U);
  EXPECT_TRUE(result.failures_.empty());
  ASSERT_TRUE(result.value_);
  ASSERT_EQ(result.value_->index(), 1U);
  EXPECT_EQ(std::get<1>(*result.value_), 42);
}

TEST(CoroutineSelectSuccess, VoidAndMoveOnlyWinnersAreRepresented) {
  CurrentThreadRuntime runtime;
  const auto void_winner =
      runtime.block_on(faio::select_success(throws_standard(), returns_void()));
  EXPECT_EQ(void_winner.winner_index_, 1U);
  ASSERT_TRUE(void_winner.value_);
  EXPECT_EQ(void_winner.value_->index(), 1U);
  EXPECT_TRUE(void_winner.failures_.empty());

  const auto move_winner =
      runtime.block_on(faio::select_success(throws_nonstandard(), unique_value()));
  EXPECT_EQ(move_winner.winner_index_, 1U);
  ASSERT_TRUE(move_winner.value_);
  ASSERT_EQ(move_winner.value_->index(), 1U);
  ASSERT_TRUE(std::get<1>(*move_winner.value_));
  EXPECT_EQ(*std::get<1>(*move_winner.value_), 17);
}

TEST(CoroutineSelectSuccess, SlotMoveFailureCannotClaimWinnerAndFinalMoveFailureEscapes) {
  CurrentThreadRuntime runtime;
  move_control_t first_failed{.throw_on_ = 2};
  move_control_t second_moved;
  auto result =
      runtime.block_on(faio::select_success(result_move(first_failed), result_move(second_moved)));
  EXPECT_EQ(result.winner_index_, 1U);
  ASSERT_TRUE(result.value_);
  EXPECT_EQ(result.value_->index(), 1U);
  EXPECT_EQ(first_failed.moves_, 2);
  ASSERT_GE(second_moved.moves_, 3);

  move_control_t final_failed{.throw_on_ = 3};
  EXPECT_THROW((void)runtime.block_on(faio::select_success(result_move(final_failed))),
               std::runtime_error);
}

Task<int> return_after_competition_gate(faio::detail::CompletionEvent& gate,
                                        faio::sync::Latch& entered,
                                        int value,
                                        int& success_count) {
  entered.count_down();
  co_await gate.wait();
  ++success_count;
  co_return value;
}

/** @brief 放行两个竞争成功结果的分支；已收到停止请求的落选分支仍需等待清理门闩打开。 */
Task<void> check_select_success_race_and_cleanup() {
  faio::detail::CompletionEvent racing_gate;
  faio::sync::Latch racing_entered{2};
  faio::sync::Latch loser_entered{1};
  faio::sync::Latch loser_gate{1};
  faio::sync::Latch cleanup_entered{1};
  faio::sync::Latch cleanup_gate{1};
  std::stop_token loser_token;
  int successful = 0;
  int cleanup_calls = 0;
  bool cleanup_finished = false;
  auto rival = faio::with_cleanup(
      [&] { return wait_until_cancelled(loser_entered, loser_gate, loser_token); },
      [&](const faio::task_exit_t& exit) -> Task<void> {
        ++cleanup_calls;
        EXPECT_EQ(exit.status_, faio::task_exit_t::Kind::CANCELLED);
        EXPECT_NE(exit.exception_, nullptr);
        cleanup_entered.count_down();
        co_await cleanup_gate.wait();
        cleanup_finished = true;
      });
  auto race = faio::spawn(faio::select_success(
      std::move(rival),
      return_after_competition_gate(racing_gate, racing_entered, 31, successful),
      return_after_competition_gate(racing_gate, racing_entered, 47, successful)));

  co_await racing_entered.wait();
  co_await loser_entered.wait();
  EXPECT_FALSE(loser_token.stop_requested());
  EXPECT_FALSE(race.done());
  racing_gate.notify();

  co_await cleanup_entered.wait();
  EXPECT_TRUE(loser_token.stop_requested());
  EXPECT_EQ(cleanup_calls, 1);
  EXPECT_FALSE(cleanup_finished);
  EXPECT_FALSE(race.done());
  cleanup_gate.count_down();

  auto result = co_await race;
  EXPECT_TRUE(cleanup_finished);
  EXPECT_EQ(successful, 2);
  EXPECT_TRUE(result.failures_.empty());
  EXPECT_TRUE(result.winner_index_ == 1U || result.winner_index_ == 2U);
  EXPECT_TRUE(result.value_);
  if (result.winner_index_ && result.value_) {
    EXPECT_EQ(result.value_->index(), *result.winner_index_);
    if (result.value_->index() == 1U) {
      EXPECT_EQ(std::get<1>(*result.value_), 31);
    }
    if (result.value_->index() == 2U) {
      EXPECT_EQ(std::get<2>(*result.value_), 47);
    }
  }
}

TEST(CoroutineSelectSuccess, SimultaneousSuccessfulBranchesClaimOneWinnerAndDrainLateCleanup) {
  CurrentThreadRuntime runtime;
  runtime.block_on(check_select_success_race_and_cleanup());
}

Task<void> fail_after_gate(faio::detail::CompletionEvent& gate, std::exception_ptr failure) {
  co_await gate.wait();
  std::rethrow_exception(failure);
}

TEST(CoroutineSelectSuccess, AllErrorsAreInInputOrderDespiteOutOfOrderCompletion) {
  CurrentThreadRuntime runtime;
  faio::detail::CompletionEvent gate;
  const auto slow = std::make_exception_ptr(31);
  const auto fast = std::make_exception_ptr(29);
  const auto release_then_fail = [&]() -> Task<void> {
    gate.notify();
    std::rethrow_exception(fast);
    co_return;
  };
  const auto result =
      runtime.block_on(faio::select_success(fail_after_gate(gate, slow), release_then_fail()));
  EXPECT_FALSE(result.winner_index_);
  EXPECT_FALSE(result.value_);
  ASSERT_EQ(result.failures_.size(), 2U);
  for (std::size_t index = 0; index < result.failures_.size(); ++index) {
    EXPECT_EQ(result.failures_[index].index_, index);
    EXPECT_EQ(result.failures_[index].status_, Status::ERROR_VALUE);
    EXPECT_FALSE(result.failures_[index].stop_reason_);
  }
  EXPECT_EQ(result.failures_[0].exception_, slow);
  EXPECT_EQ(result.failures_[1].exception_, fast);
}

/** @brief 确认父任务的停止请求传给两个等待中的子任务，并按输入下标检查停止元数据。 */
Task<void> check_all_stopped_select() {
  faio::sync::Latch entered{2};
  faio::sync::Latch never_released{1};
  std::array<std::stop_token, 2> tokens{};
  auto race =
      faio::spawn(faio::select_success(wait_until_cancelled(entered, never_released, tokens[0]),
                                       wait_until_cancelled(entered, never_released, tokens[1])));

  co_await entered.wait();
  EXPECT_FALSE(race.done());
  race.request_stop();
  auto result = co_await race;
  EXPECT_FALSE(result.winner_index_);
  EXPECT_FALSE(result.value_);
  EXPECT_EQ(result.failures_.size(), tokens.size());
  for (std::size_t index = 0; index < result.failures_.size(); ++index) {
    EXPECT_EQ(result.failures_[index].index_, index);
    EXPECT_EQ(result.failures_[index].status_, Status::STOPPED);
    EXPECT_EQ(result.failures_[index].stop_reason_, faio::TaskStopReason::REQUESTED);
    EXPECT_NE(result.failures_[index].exception_, nullptr);
  }
  for (const auto& token : tokens)
    EXPECT_TRUE(token.stop_requested());
}

TEST(CoroutineSelectSuccess, AllStoppedBranchesKeepTheirInputPositionsAndReasons) {
  CurrentThreadRuntime runtime;
  runtime.block_on(check_all_stopped_select());
}

/** @brief 停止请求只传播令牌，继续完成的成功分支仍可以获胜。 */
Task<void> check_parent_stop_and_late_success() {
  faio::sync::Latch entered{2};
  faio::sync::Latch unrelated_gate{1};
  faio::detail::CompletionEvent value_gate;
  std::stop_token cancelled_token;
  auto operation = faio::spawn(
      faio::select_success(wait_until_cancelled(entered, unrelated_gate, cancelled_token),
                           return_after_stop(entered, value_gate)));

  co_await entered.wait();
  operation.request_stop();
  EXPECT_TRUE(cancelled_token.stop_requested());
  EXPECT_FALSE(operation.done());
  value_gate.notify();

  const auto result = co_await operation;
  EXPECT_EQ(result.winner_index_, 1U);
  EXPECT_TRUE(result.failures_.empty());
  EXPECT_TRUE(result.value_);
  if (result.value_ && result.value_->index() == 1U)
    EXPECT_EQ(std::get<1>(*result.value_), 19);
  else
    ADD_FAILURE() << "the branch that returned a value did not win";
}

TEST(CoroutineSelectSuccess, ParentStopDoesNotPreventAnActualSuccessFromWinning) {
  CurrentThreadRuntime runtime;
  runtime.block_on(check_parent_stop_and_late_success());
}

template <std::size_t... Index>
auto select_partial_branches(std::array<partial_branch_observation_t, sizeof...(Index)>& branches,
                             std::index_sequence<Index...>) {
  return faio::select_success(observe_partial_branch(branches[Index])...);
}

TEST(CoroutineSelectSuccess, PartialAdmissionFailureStopsAndDrainsAcceptedBranches) {
  CurrentThreadRuntime runtime{faio::ConfigBuilder{}.set_no_stealing_queue_capacity(4).build()};
  std::array<partial_branch_observation_t, 8> branches{};
  auto race = select_partial_branches(branches, std::make_index_sequence<branches.size()>{})
                  .with_no_stealing();
  EXPECT_THROW((void)runtime.block_on(std::move(race)), std::overflow_error);
  expect_partial_exit(branches, PartialStop::REQUEST);
  auto subsequent = runtime.block_on(faio::select_success(returns_void()).with_no_stealing());
  EXPECT_EQ(subsequent.winner_index_, 0U);
}
}  // namespace

namespace {
namespace awaiter_protocol {
namespace detail = faio::detail;

/** @brief 测试驱动仅登记任务，由调用方显式取出并恢复。 */
class ReadyQueue {
 public:
  std::deque<std::coroutine_handle<>> pending_;  ///< 未恢复的句柄。
  int submissions_{};                            ///< 成功登记次数。

  void enqueue(std::coroutine_handle<> handle) {
    pending_.push_back(handle);
    ++submissions_;
  }

  void enqueue_no_stealing(std::coroutine_handle<> handle) { enqueue(handle); }

  std::coroutine_handle<> pop() {
    const auto handle = pending_.front();
    pending_.pop_front();
    return handle;
  }
};

/** @brief 恢复线程安装独立的 worker 服务和初始任务上下文副本。 */
void resume_on(ReadyQueue& queue,
               std::coroutine_handle<> handle,
               const detail::task_context_t& initial_context,
               std::size_t worker) {
  detail::ScopedThreadContext thread;
  int local_state{};
  detail::ExecutionThreadBinding<ReadyQueue> binding{
      faio::BasicSchedulerRef<ReadyQueue>{queue}, {}, local_state, worker};
  detail::ExecutionThreadGuard attached{binding};
  detail::ScopedTaskContext initial{initial_context};
  handle.resume();
}

enum class Suspension { READY, IMMEDIATE, QUEUED, QUEUED_VOID, TRANSFERRED };

struct observation_t {
  const void* constructor_address_{};  ///< 刚构造的对象地址。
  const void* resumed_address_{};      ///< 实际执行 await_resume 的对象地址。
  int destroyed_{};                    ///< 等待器析构次数。
  int attempted_{};                    ///< 底层 await_suspend 调用次数。
  int transfers_{};                    ///< 对称转移目标运行次数。
  int factories_{};                    ///< 原生转换调用次数。
  int unused_conversion_{};            ///< 优先使用成员转换时，此计数必须为零。
  int after_expression_{};             ///< 完整表达式后观察到的析构次数。
  int result_{};                       ///< 完整表达式的结果。
  bool throws_{};                      ///< 启用 await_resume 异常。
  std::size_t resume_worker_{};        ///< 实际恢复协程的 worker。
  detail::task_context_t resumed_;     ///< await_resume 读取到的任务上下文副本。
};

/** @brief 实际执行转移目标后，再把原等待任务提交给测试驱动。 */
detail::RootTask transfer_to_queue(ReadyQueue& queue,
                                   observation_t& seen,
                                   std::coroutine_handle<> awaiting) {
  ++seen.transfers_;
  queue.enqueue(awaiting);
  co_return;
}

/** @brief 无法复制或移动的原生等待对象，可选择任一种标准挂起协议。 */
template <Suspension Mode>
class Immovable {
 public:
  observation_t& seen_;  ///< 外部观察记录在本对象之前创建。

  explicit Immovable(observation_t& report) : seen_(report) { seen_.constructor_address_ = this; }

  Immovable(const Immovable&) = delete;
  Immovable(Immovable&&) = delete;

  ~Immovable() { ++seen_.destroyed_; }

  bool await_ready() const noexcept { return Mode == Suspension::READY; }

  auto await_suspend(std::coroutine_handle<> handle) const {
    ++seen_.attempted_;
    if constexpr (Mode == Suspension::READY || Mode == Suspension::IMMEDIATE) {
      return false;
    } else {
      auto& queue = *detail::require_current_scheduler_for<ReadyQueue>().native_handle();
      if constexpr (Mode == Suspension::TRANSFERRED) {
        return transfer_to_queue(queue, seen_, handle).release_handle();
      } else {
        queue.enqueue(handle);
        if constexpr (Mode == Suspension::QUEUED)
          return true;
      }
    }
  }

  int await_resume() const {
    seen_.resumed_address_ = this;
    seen_.resumed_ = detail::capture_task_context();
    seen_.resume_worker_ = detail::current_worker_id();
    if (seen_.throws_)
      throw std::runtime_error("awaiter result error");
    return 42;
  }
};

/** @brief 同时提供成员转换和 ADL 转换，验证转换优先级及不可移动值的复制消除。 */
class MemberFactory {
 public:
  observation_t& seen_;

  Immovable<Suspension::READY> operator co_await() && {
    ++seen_.factories_;
    return Immovable<Suspension::READY>{seen_};
  }

  [[maybe_unused]] friend Immovable<Suspension::READY> operator co_await(MemberFactory&& input) {
    ++input.seen_.unused_conversion_;
    return Immovable<Suspension::READY>{input.seen_};
  }
};

/** @brief 单独通过 ADL 返回一个不可移动值。 */
struct adl_factory_t {
  observation_t& seen_;

  friend Immovable<Suspension::READY> operator co_await(adl_factory_t&& input) {
    ++input.seen_.factories_;
    return Immovable<Suspension::READY>{input.seen_};
  }
};

/** @brief 对象仍归调用者持有，转换返回稳定左值借用。 */
class MemberReference {
 public:
  Immovable<Suspension::READY>& target_;

  auto& operator co_await() && {
    ++target_.seen_.factories_;
    return target_;
  }
};

/** @brief 检查 ADL 返回无法构造成值对象的 const 右值引用。 */
struct adl_reference_t {
  const Immovable<Suspension::READY>& target_;

  friend const Immovable<Suspension::READY>&& operator co_await(adl_reference_t&& input) {
    ++input.target_.seen_.factories_;
    return std::move(input.target_);
  }
};

using TestTask = faio::Task<void, ReadyQueue>;
using RootTask = detail::RootTask;

template <class Coroutine, Suspension Mode>
Coroutine wait_temporary(observation_t& seen) {
  seen.result_ = co_await Immovable<Mode>{seen};
  seen.after_expression_ = seen.destroyed_;
}

/** @brief 直接等待和转换后等待都应保留借用目标直到原始作用域结束。 */
template <class Coroutine>
Coroutine wait_named(std::array<observation_t, 5>& inputs) {
  Immovable<Suspension::READY> named{inputs[0]};
  const Immovable<Suspension::READY> const_named{inputs[1]};
  const Immovable<Suspension::READY> const_rvalue{inputs[2]};
  Immovable<Suspension::READY> member_target{inputs[3]};
  const Immovable<Suspension::READY> adl_target{inputs[4]};
  inputs[0].result_ = co_await named;
  inputs[1].result_ = co_await const_named;
  inputs[2].result_ = co_await std::move(const_rvalue);
  inputs[3].result_ = co_await MemberReference{member_target};
  inputs[4].result_ = co_await adl_reference_t{adl_target};
  for (auto& input : inputs)
    input.after_expression_ = input.destroyed_;
}

template <class Coroutine>
Coroutine wait_factories(std::array<observation_t, 2>& inputs) {
  inputs[0].result_ = co_await MemberFactory{inputs[0]};
  inputs[0].after_expression_ = inputs[0].destroyed_;
  inputs[1].result_ = co_await adl_factory_t{inputs[1]};
  inputs[1].after_expression_ = inputs[1].destroyed_;
}

enum class MoveEvent { CREATED, MOVED, RESUMED, DESTROY_OWNER, DESTROY_ORIGINAL, AFTER_EXPRESSION };

/** @brief 检查适配器仍持有可移动右值，且析构顺序保持不变。 */
class Movable {
 public:
  std::vector<MoveEvent>& events_;
  bool original_{true};

  explicit Movable(std::vector<MoveEvent>& audit) : events_(audit) {
    events_.push_back(MoveEvent::CREATED);
  }

  Movable(Movable&& other) noexcept : events_(other.events_), original_(false) {
    events_.push_back(MoveEvent::MOVED);
  }

  ~Movable() {
    events_.push_back(original_ ? MoveEvent::DESTROY_ORIGINAL : MoveEvent::DESTROY_OWNER);
  }

  bool await_ready() const noexcept { return true; }

  void await_suspend(std::coroutine_handle<>) const noexcept {}

  void await_resume() const { events_.push_back(MoveEvent::RESUMED); }
};

template <class Coroutine>
Coroutine wait_movable(std::vector<MoveEvent>& events) {
  co_await Movable{events};
  events.push_back(MoveEvent::AFTER_EXPRESSION);
}

/** @brief 根任务的异常必须在自身边界内观察，普通 task 的异常在消费结果时重抛。 */
RootTask wait_throwing_root(observation_t& seen) {
  try {
    (void)co_await Immovable<Suspension::QUEUED>{seen};
    ADD_FAILURE() << "expected await_resume exception";
  } catch (const std::runtime_error& error) {
    EXPECT_STREQ(error.what(), "awaiter result error");
    seen.after_expression_ = seen.destroyed_;
  }
}

template <class Coroutine>
class Driver {
 public:
  Driver()
      : owner_(std::make_shared<detail::CancellationState>(std::stop_token{}, nullptr)),
        expected_{.scope_ = &scope_,
                  .stop_token_ = owner_->source_.get_token(),
                  .cancellation_policy_ = detail::CancellationErrorPolicy::NORMAL_IF_STOP_REQUESTED,
                  .scheduling_ = {.no_stealing_ = true},
                  .cancellation_owner_ = owner_},
        unrelated_{.stop_token_ = other_source_.get_token(), .cancellation_owner_ = {}} {}

  void start(Coroutine operation) {
    std::coroutine_handle<> initial;
    if constexpr (std::is_same_v<Coroutine, RootTask>) {
      operation.set_context(expected_);
      scope_.add();
      {
        detail::ScopedThreadContext thread;
        int local_state{};
        const faio::BasicSchedulerRef<ReadyQueue> scheduler{queue_};
        detail::ExecutionThreadBinding<ReadyQueue> binding{scheduler, {}, local_state, 0};
        detail::ExecutionThreadGuard attached{binding};
        detail::ScopedTaskContext active{expected_};
        detail::schedule_task(std::move(operation), scheduler, &scope_, {});
      }
      initial = queue_.pop();
      queue_.submissions_ = 0;
    } else {
      task_frame_ = operation.take();
      task_frame_.promise().context_ = expected_;
      initial = task_frame_;
    }
    resume_on(queue_, initial, expected_, 0);
  }

  void resume_cross_thread() {
    ASSERT_EQ(queue_.pending_.size(), 1U);
    const auto next = queue_.pop();
    const std::jthread worker{[this, next] { resume_on(queue_, next, unrelated_, 1); }};
  }

  void check_context(const observation_t& seen, std::size_t worker) const {
    EXPECT_EQ(seen.resumed_.scope_, expected_.scope_);
    EXPECT_EQ(seen.resumed_.stop_token_, expected_.stop_token_);
    EXPECT_EQ(seen.resumed_.cancellation_policy_, expected_.cancellation_policy_);
    EXPECT_EQ(seen.resumed_.scheduling_, expected_.scheduling_);
    EXPECT_EQ(seen.resumed_.cancellation_owner_, expected_.cancellation_owner_);
    EXPECT_EQ(seen.resume_worker_, worker);
  }

  void check_finished() const {
    EXPECT_TRUE(queue_.pending_.empty());
    if constexpr (std::is_same_v<Coroutine, RootTask>)
      EXPECT_EQ(scope_.pending_.load(std::memory_order_acquire), 0U);
    else
      EXPECT_TRUE(task_frame_.done());
  }

  void consume_result() const {
    if constexpr (std::is_same_v<Coroutine, TestTask>)
      task_frame_.promise().take_result();
  }

  ~Driver() {
    if (task_frame_)
      task_frame_.destroy();
  }

  ReadyQueue queue_;

 private:
  TestTask::HandleType task_frame_{};
  detail::TaskTracker scope_;
  std::shared_ptr<detail::CancellationState> owner_;
  std::stop_source other_source_;
  const detail::task_context_t expected_;
  const detail::task_context_t unrelated_;
};

template <class Coroutine, Suspension Mode>
void check_temporary() {
  observation_t seen;
  Driver<Coroutine> run;
  run.start(wait_temporary<Coroutine, Mode>(seen));
  constexpr bool waits = Mode == Suspension::QUEUED || Mode == Suspension::QUEUED_VOID
                         || Mode == Suspension::TRANSFERRED;
  EXPECT_EQ(run.queue_.submissions_, waits ? 1 : 0);
  EXPECT_EQ(seen.attempted_, Mode == Suspension::READY ? 0 : 1);
  EXPECT_EQ(seen.transfers_, Mode == Suspension::TRANSFERRED ? 1 : 0);
  if constexpr (waits) {
    EXPECT_EQ(seen.destroyed_, 0);
    EXPECT_EQ(seen.resumed_address_, nullptr);
    run.resume_cross_thread();
  }
  run.check_finished();
  run.consume_result();
  run.check_context(seen, waits ? 1 : 0);
  EXPECT_NE(seen.constructor_address_, nullptr);
  EXPECT_EQ(seen.resumed_address_, seen.constructor_address_);
  EXPECT_EQ(seen.result_, 42);
  EXPECT_EQ(seen.destroyed_, 1);
  EXPECT_EQ(seen.after_expression_, 1);
  EXPECT_EQ(run.queue_.submissions_, waits ? 1 : 0);
}

template <class Coroutine>
void check_named_and_converted() {
  std::array<observation_t, 5> inputs{};
  Driver<Coroutine> borrowed;
  borrowed.start(wait_named<Coroutine>(inputs));
  borrowed.check_finished();
  borrowed.consume_result();
  for (std::size_t i = 0; i < inputs.size(); ++i) {
    const auto& seen = inputs[i];
    EXPECT_EQ(seen.result_, 42) << i;
    EXPECT_EQ(seen.resumed_address_, seen.constructor_address_) << i;
    EXPECT_EQ(seen.destroyed_, 1) << i;
    EXPECT_EQ(seen.after_expression_, 0) << i;
    EXPECT_EQ(seen.factories_, i >= 3 ? 1 : 0) << i;
  }

  std::array<observation_t, 2> converted{};
  Driver<Coroutine> values;
  values.start(wait_factories<Coroutine>(converted));
  values.check_finished();
  values.consume_result();
  for (const auto& seen : converted) {
    EXPECT_EQ(seen.result_, 42);
    EXPECT_EQ(seen.factories_, 1);
    EXPECT_EQ(seen.unused_conversion_, 0);
    EXPECT_EQ(seen.destroyed_, 1);
    EXPECT_EQ(seen.after_expression_, 1);
  }
}

template <class Coroutine>
void check_movable() {
  std::vector<MoveEvent> events;
  events.reserve(6);
  Driver<Coroutine> run;
  run.start(wait_movable<Coroutine>(events));
  run.check_finished();
  run.consume_result();
  EXPECT_EQ(events,
            (std::vector<MoveEvent>{MoveEvent::CREATED,
                                    MoveEvent::MOVED,
                                    MoveEvent::RESUMED,
                                    MoveEvent::DESTROY_OWNER,
                                    MoveEvent::DESTROY_ORIGINAL,
                                    MoveEvent::AFTER_EXPRESSION}));
}

TEST(CoroutineContractAwaiter, TaskTemporaryProtocols) {
  check_temporary<TestTask, Suspension::READY>();
  check_temporary<TestTask, Suspension::IMMEDIATE>();
  check_temporary<TestTask, Suspension::QUEUED>();
  check_temporary<TestTask, Suspension::QUEUED_VOID>();
  check_temporary<TestTask, Suspension::TRANSFERRED>();
}

TEST(CoroutineContractAwaiter, DetachedRootTemporaryProtocols) {
  check_temporary<RootTask, Suspension::READY>();
  check_temporary<RootTask, Suspension::IMMEDIATE>();
  check_temporary<RootTask, Suspension::QUEUED>();
  check_temporary<RootTask, Suspension::QUEUED_VOID>();
  check_temporary<RootTask, Suspension::TRANSFERRED>();
}

TEST(CoroutineContractAwaiter, NamedAndConvertedNativeAwaiters) {
  check_named_and_converted<TestTask>();
  check_named_and_converted<RootTask>();
}

TEST(CoroutineContractAwaiter, MovableTemporaryPreservesOwnershipAndDestructionOrder) {
  check_movable<TestTask>();
  check_movable<RootTask>();
}

TEST(CoroutineContractAwaiter, ThrowingResumeDestroysTemporaryAndPreservesContext) {
  observation_t ordinary;
  ordinary.throws_ = true;
  Driver<TestTask> task;
  task.start(wait_temporary<TestTask, Suspension::QUEUED>(ordinary));
  EXPECT_EQ(ordinary.destroyed_, 0);
  task.resume_cross_thread();
  task.check_finished();
  EXPECT_THROW(task.consume_result(), std::runtime_error);
  EXPECT_EQ(ordinary.destroyed_, 1);
  task.check_context(ordinary, 1);

  observation_t root_seen;
  root_seen.throws_ = true;
  Driver<RootTask> root;
  root.start(wait_throwing_root(root_seen));
  EXPECT_EQ(root_seen.destroyed_, 0);
  root.resume_cross_thread();
  root.check_finished();
  EXPECT_EQ(root_seen.destroyed_, 1);
  EXPECT_EQ(root_seen.after_expression_, 1);
  root.check_context(root_seen, 1);
}
}  // namespace awaiter_protocol
}  // namespace

namespace {
namespace stop_boundary {
using faio::DeadlineStatus;
using faio::runtime::CurrentThreadRuntime;
using faio::Task;
using faio::detail::CompletionEvent;
using faio::sync::Latch;

Task<void> wait_on(Latch& gate) {
  co_await gate.wait();
}

Task<void> wait_on(Latch& gate, CompletionEvent& entered, std::stop_token& token) {
  token = co_await faio::this_coro::stop_token();
  entered.notify();
  co_await gate.wait();
}

Task<bool> sees_stop(int& starts) {
  ++starts;
  co_return (co_await faio::this_coro::stop_token()).stop_requested();
}

TEST(CoroutineStopBoundary, PreRequestedExtraTokenIsVisibleWhenLazyChildStarts) {
  CurrentThreadRuntime runtime;
  std::stop_source extra;
  extra.request_stop();
  int starts = 0;

  {
    auto cold = faio::with_stop_token(extra.get_token(), sees_stop(starts));
    EXPECT_EQ(starts, 0);
  }
  EXPECT_EQ(starts, 0);
  EXPECT_TRUE(runtime.block_on(faio::with_stop_token(extra.get_token(), sees_stop(starts))));
  EXPECT_EQ(starts, 1);
}

enum class RequestOrigin { PARENT, EXTRA };

Task<void> check_stop_sources(RequestOrigin origin) {
  Latch gate{1};
  CompletionEvent entered;
  std::stop_source extra;
  const auto upstream = co_await faio::this_coro::stop_token();
  std::stop_token actual;
  auto operation =
      faio::spawn(faio::with_stop_token(extra.get_token(), wait_on(gate, entered, actual)));

  co_await entered.wait();
  EXPECT_TRUE(actual.stop_possible());
  EXPECT_NE(actual, extra.get_token());
  EXPECT_NE(actual, operation.stop_token());
  EXPECT_FALSE(actual.stop_requested());
  if (origin == RequestOrigin::PARENT) {
    operation.request_stop();
    EXPECT_FALSE(extra.stop_requested());
  } else {
    extra.request_stop();
    EXPECT_FALSE(operation.stop_token().stop_requested());
  }
  EXPECT_FALSE(upstream.stop_requested());
  EXPECT_TRUE(actual.stop_requested());
  EXPECT_FALSE(gate.try_wait());

  try {
    co_await operation;
    ADD_FAILURE() << "the cancellation-aware child should throw operation_cancelled";
  } catch (const faio::OperationCancelled&) {
  }
}

TEST(CoroutineStopBoundary, EitherSourceCancelsActualWaitWithoutStoppingTheOther) {
  CurrentThreadRuntime runtime;
  runtime.block_on(check_stop_sources(RequestOrigin::PARENT));
  runtime.block_on(check_stop_sources(RequestOrigin::EXTRA));
}

Task<int> hold_value(CompletionEvent& gate, CompletionEvent& entered, std::stop_token& token) {
  token = co_await faio::this_coro::stop_token();
  entered.notify();
  co_await gate.wait();
  co_return 19;
}

TEST(CoroutineStopBoundary, RequestDoesNotPreemptAnEventuallySuccessfulChild) {
  CurrentThreadRuntime runtime;
  const auto probe = []() -> Task<void> {
    std::stop_source extra;
    CompletionEvent entered;
    CompletionEvent gate;
    std::stop_token actual;
    auto operation =
        faio::spawn(faio::with_stop_token(extra.get_token(), hold_value(gate, entered, actual)));
    co_await entered.wait();
    extra.request_stop();
    EXPECT_TRUE(actual.stop_requested());
    EXPECT_FALSE(operation.done());
    gate.notify();
    EXPECT_EQ(co_await operation, 19);
  };
  runtime.block_on(probe());
}

Task<std::unique_ptr<int>> move_only_value() {
  co_return std::make_unique<int>(41);
}

Task<void> no_result() {
  co_return;
}

TEST(CoroutineDeadline, WorkWinnerReturnsMoveOnlyAndVoidValuesOnce) {
  CurrentThreadRuntime runtime;
  Latch absent_trigger{1};
  auto result = runtime.block_on(faio::complete_before(move_only_value(), wait_on(absent_trigger)));
  EXPECT_EQ(result.status(), DeadlineStatus::VALUE);
  EXPECT_EQ(result.exception(), nullptr);
  const auto value = result.take_value();
  ASSERT_TRUE(value);
  EXPECT_EQ(*value, 41);
  EXPECT_THROW((void)result.take_value(), std::logic_error);

  auto void_result = runtime.block_on(faio::complete_before(no_result(), wait_on(absent_trigger)));
  EXPECT_EQ(void_result.status(), DeadlineStatus::VALUE);
  EXPECT_NO_THROW(void_result.take_value());
  EXPECT_THROW(void_result.take_value(), std::logic_error);
}

Task<void> fail_with(std::exception_ptr exception) {
  std::rethrow_exception(exception);
  co_return;
}

TEST(CoroutineDeadline, BothErrorChannelsPreserveExactExceptionIdentity) {
  CurrentThreadRuntime runtime;
  Latch no_result_gate{1};
  const auto work_error = std::make_exception_ptr(29);
  const auto trigger_error = std::make_exception_ptr(std::runtime_error("trigger failure"));
  const auto work_result =
      runtime.block_on(faio::complete_before(fail_with(work_error), wait_on(no_result_gate)));
  EXPECT_EQ(work_result.status(), DeadlineStatus::WORK_ERROR);
  EXPECT_EQ(work_result.exception(), work_error);
  const auto trigger_result =
      runtime.block_on(faio::complete_before(wait_on(no_result_gate), fail_with(trigger_error)));
  EXPECT_EQ(trigger_result.status(), DeadlineStatus::TRIGGER_ERROR);
  EXPECT_EQ(trigger_result.exception(), trigger_error);
}

class ScopedBorrow {
 public:
  unsigned& active_;

  explicit ScopedBorrow(unsigned& count) : active_(count) { ++active_; }

  ~ScopedBorrow() { --active_; }
};

enum class WinningBranch { WORK, TRIGGER };

Task<void> check_loser_cleanup(WinningBranch winner) {
  Latch winning_gate{1};
  Latch losing_gate{1};
  Latch cleanup_gate{1};
  CompletionEvent loser_entered;
  CompletionEvent cleanup_entered;
  std::stop_token loser_token;
  unsigned borrows = 0;
  auto delayed =
      faio::with_cleanup([&] { return wait_on(losing_gate, loser_entered, loser_token); },
                         [&](const faio::task_exit_t& exit) -> Task<void> {
                           EXPECT_EQ(exit.status_, faio::task_exit_t::Kind::CANCELLED);
                           EXPECT_NE(exit.exception_, nullptr);
                           ScopedBorrow borrow{borrows};
                           cleanup_entered.notify();
                           co_await cleanup_gate.wait();
                         });
  auto operation =
      winner == WinningBranch::WORK
          ? faio::spawn(faio::complete_before(wait_on(winning_gate), std::move(delayed)))
          : faio::spawn(faio::complete_before(std::move(delayed), wait_on(winning_gate)));

  co_await loser_entered.wait();
  EXPECT_FALSE(loser_token.stop_requested());
  winning_gate.count_down();
  co_await cleanup_entered.wait();
  EXPECT_TRUE(loser_token.stop_requested());
  EXPECT_EQ(borrows, 1U);
  EXPECT_FALSE(operation.done());
  cleanup_gate.count_down();

  const auto result = co_await operation;
  EXPECT_EQ(result.status(),
            winner == WinningBranch::WORK ? DeadlineStatus::VALUE : DeadlineStatus::DEADLINE);
  EXPECT_EQ(result.exception(), nullptr);
  EXPECT_EQ(borrows, 0U);
}

TEST(CoroutineDeadline, TriggerWinnerDrainsWorkCleanupAndReleasesBorrow) {
  CurrentThreadRuntime runtime;
  runtime.block_on(check_loser_cleanup(WinningBranch::TRIGGER));
}

TEST(CoroutineDeadline, WorkWinnerDrainsTriggerCleanupAndReleasesBorrow) {
  CurrentThreadRuntime runtime;
  runtime.block_on(check_loser_cleanup(WinningBranch::WORK));
}

Task<void> check_stopped_first(WinningBranch first) {
  CompletionEvent cooperative_entered;
  CompletionEvent other_entered;
  CompletionEvent cooperative_exits;
  CompletionEvent release_other;
  Latch cancellable{1};
  std::stop_token cooperative_token;
  std::stop_token other_token;

  const auto cooperate = [&]() -> Task<void> {
    cooperative_token = co_await faio::this_coro::stop_token();
    cooperative_entered.notify();
    try {
      co_await cancellable.wait();
    } catch (const faio::OperationCancelled&) {
      cooperative_exits.notify();
      throw;
    }
  };
  const auto finish_later = [&]() -> Task<void> {
    other_token = co_await faio::this_coro::stop_token();
    other_entered.notify();
    co_await release_other.wait();
  };
  auto operation = first == WinningBranch::WORK
                       ? faio::spawn(faio::complete_before(cooperate(), finish_later()))
                       : faio::spawn(faio::complete_before(finish_later(), cooperate()));

  co_await cooperative_entered.wait();
  co_await other_entered.wait();
  operation.request_stop();
  EXPECT_TRUE(cooperative_token.stop_requested());
  EXPECT_TRUE(other_token.stop_requested());
  co_await cooperative_exits.wait();
  EXPECT_FALSE(operation.done());
  release_other.notify();

  const auto result = co_await operation;
  EXPECT_EQ(result.status(), DeadlineStatus::STOPPED);
  EXPECT_NE(result.exception(), nullptr);
}

TEST(CoroutineDeadline, EitherBranchCanPublishStoppedBeforeTheOtherExits) {
  CurrentThreadRuntime runtime;
  runtime.block_on(check_stopped_first(WinningBranch::WORK));
  runtime.block_on(check_stopped_first(WinningBranch::TRIGGER));
}

TEST(CoroutineDeadline, RestrictedTriggerAdmissionFailureStopsAndDrainsAcceptedWork) {
  CurrentThreadRuntime runtime{faio::ConfigBuilder{}.set_no_stealing_queue_capacity(2).build()};
  Latch work_gate{1};
  unsigned work_starts = 0;
  unsigned trigger_starts = 0;
  unsigned cleanup_starts = 0;
  unsigned cleanup_exits = 0;
  unsigned borrows = 0;
  bool observed_stop = false;

  const auto work = [&]() -> Task<void> {
    ++work_starts;
    observed_stop = (co_await faio::this_coro::stop_token()).stop_requested();
    co_await work_gate.wait();
  };
  const auto cleanup = [&](const faio::task_exit_t& exit) -> Task<void> {
    ++cleanup_starts;
    EXPECT_EQ(exit.status_, faio::task_exit_t::Kind::CANCELLED);
    EXPECT_NE(exit.exception_, nullptr);
    ScopedBorrow borrow{borrows};
    co_await faio::this_coro::yield();
    ++cleanup_exits;
  };
  const auto trigger = [&]() -> Task<void> {
    ++trigger_starts;
    co_return;
  };

  auto operation =
      faio::complete_before(faio::with_cleanup(work, cleanup), trigger()).with_no_stealing();
  EXPECT_THROW((void)runtime.block_on(std::move(operation)), std::overflow_error);
  EXPECT_EQ(work_starts, 1U);
  EXPECT_EQ(trigger_starts, 0U);
  EXPECT_TRUE(observed_stop);
  EXPECT_FALSE(work_gate.try_wait());
  EXPECT_EQ(cleanup_starts, 1U);
  EXPECT_EQ(cleanup_exits, 1U);
  EXPECT_EQ(borrows, 0U);

  const auto group = [](faio::TaskGroupContext& context) -> Task<void> {
    (void)context.spawn_observed(no_result());
    co_return;
  };
  auto subsequent = runtime.block_on(faio::task_group(group).with_no_stealing());
  EXPECT_EQ(subsequent.body_.status(), faio::TaskOutcomeStatus::VALUE);
  ASSERT_EQ(subsequent.children_.size(), 1U);
  EXPECT_EQ(subsequent.children_.front().status_, faio::TaskOutcomeStatus::VALUE);
}
}  // namespace stop_boundary
}  // namespace

namespace {
namespace shared_task {
faio::Task<std::unique_ptr<int>> unique_value(std::atomic<int>& starts) {
  ++starts;
  co_return std::make_unique<int>(37);
}

faio::Task<void> inspect(faio::SharedTask<std::unique_ptr<int>> observer) {
  auto result = co_await observer.observe_uncancellable();
  EXPECT_EQ(*result.value(), 37);
}

faio::Task<void> multicast(std::atomic<int>& starts) {
  auto group = co_await faio::task_group([&](faio::TaskGroupContext& owner) -> faio::Task<void> {
    const auto observer = owner.spawn_shared_uncancellable(unique_value(starts));
    for (std::size_t i = 0; i < 64; ++i)
      (void)owner.spawn_observed(inspect(observer));
    co_return;
  });
  EXPECT_EQ(group.children_.size(), 65);
  for (const auto& result : group.children_)
    EXPECT_EQ(result.status_, faio::TaskOutcomeStatus::VALUE);
}

faio::Task<int> fails() {
  throw std::runtime_error("shared failure");
  co_return 0;
}

faio::Task<void> repeated_error() {
  auto group = co_await faio::task_group(
      {faio::GroupErrorPolicy::COLLECT_ALL}, [](faio::TaskGroupContext& owner) -> faio::Task<void> {
        const auto observer = owner.spawn_shared_uncancellable(fails());
        auto first = co_await observer.observe_uncancellable();
        auto second = co_await observer.observe_uncancellable();
        EXPECT_THROW((void)first.value(), std::runtime_error);
        EXPECT_THROW((void)second.value(), std::runtime_error);
        EXPECT_EQ(first.exception(), second.exception());
      });
  EXPECT_EQ(group.children_.size(), 1);
  if (group.children_.empty())
    co_return;
  EXPECT_EQ(group.children_[0].status_, faio::TaskOutcomeStatus::ERROR_VALUE);
}

TEST(CoroutineSharedTask, MulticastAndRepeatableError) {
  auto config = faio::ConfigBuilder{}.set_num_workers(4).build();
  faio::runtime::MultiThreadRuntime runtime{config};
  std::atomic<int> starts{};
  runtime.block_on(multicast(starts));
  EXPECT_EQ(starts, 1);
  runtime.block_on(repeated_error());
}
}  // namespace shared_task
}  // namespace

namespace {
namespace early_race {
faio::Task<int> value(int n) {
  co_return n;
}

faio::Task<int> late(faio::detail::CompletionEvent& release, std::atomic<bool>& exited) {
  co_await release.wait();
  EXPECT_TRUE((co_await faio::this_coro::stop_token()).stop_requested());
  exited = true;
  throw std::logic_error("late loser");
}

faio::Task<void> first_result() {
  faio::detail::CompletionEvent release;
  std::atomic<bool> exited{};
  auto group = co_await faio::task_group(
      [&](faio::TaskGroupContext& owner) -> faio::Task<faio::RaceResult<int, int>> {
        auto result = co_await faio::race_in(owner, value(9), late(release, exited));
        EXPECT_EQ(result.index_, 0);
        EXPECT_EQ(std::get<0>(result.outcome_).take_value(), 9);
        EXPECT_FALSE(exited);
        EXPECT_FALSE(result.loser_error(1));
        release.notify();
        co_return result;
      });
  EXPECT_TRUE(exited);
  EXPECT_TRUE(group.children_.empty());
  auto result = group.body_.take_value();
  auto error = result.loser_error(1);
  EXPECT_TRUE(error);
  if (!error)
    co_return;
  EXPECT_THROW(std::rethrow_exception(error), std::logic_error);
}

faio::Task<void> rejected_race() {
  auto group = co_await faio::task_group([](faio::TaskGroupContext& owner) -> faio::Task<void> {
    owner.close();
    try {
      (void)co_await faio::race_in(owner, value(42));
      ADD_FAILURE() << "closed group accepted the race";
    } catch (const std::system_error& error) {
      EXPECT_EQ(error.code(), faio::make_error_code(faio::TaskGroupErrc::CLOSED));
    }
  });
  EXPECT_TRUE(group.children_.empty());
}

TEST(CoroutineEarlyRace, ReadyBeforeLoserAndDrainBeforeGroupReturn) {
  faio::runtime::CurrentThreadRuntime runtime;
  runtime.block_on(first_result());
  runtime.block_on(rejected_race());
}
}  // namespace early_race
}  // namespace

namespace {
namespace runtime_transfer {
using faio::AnchoredRuntime;
using faio::BasicRuntimeAnchor;
using faio::on;
using faio::Task;

void verify(bool value) {
  if (!value)
    throw std::logic_error("F07 coroutine assertion failed");
}

Task<std::unique_ptr<int>> read_on(faio::SchedulerRef source) {
  verify((co_await faio::this_coro::scheduler()) != source);
  co_return std::make_unique<int>(41);
}

Task<void> throws() {
  throw std::runtime_error("target error");
  co_return;
}

Task<int> chain(BasicRuntimeAnchor<> anchor) {
  auto source = co_await faio::this_coro::scheduler();
  auto result = co_await on(anchor, read_on(source));
  verify((co_await faio::this_coro::scheduler()) == source);
  try {
    co_await on(anchor, throws());
    ADD_FAILURE() << "expected cross-runtime failure";
  } catch (const std::runtime_error& error) {
    verify(std::string_view(error.what()) == "target error");
  }
  verify((co_await faio::this_coro::scheduler()) == source);
  co_return *result;
}

Task<void> require_same(faio::SchedulerRef selected) {
  verify((co_await faio::this_coro::scheduler()) == selected);
}

Task<void> same(BasicRuntimeAnchor<> handle) {
  auto selected = co_await faio::this_coro::scheduler();
  co_await on(handle, require_same(selected));
}

Task<void> restricted(BasicRuntimeAnchor<> anchor) {
  auto selected = co_await faio::this_coro::scheduler();
  try {
    co_await on(anchor, require_same(selected));
    ADD_FAILURE() << "expected cross-runtime failure";
  } catch (const std::logic_error&) {
  }
  verify((co_await faio::this_coro::scheduler()) == selected);
}

Task<void> not_started(bool& started) {
  started = true;
  co_return;
}

Task<void> reject(BasicRuntimeAnchor<> handle, bool& started) {
  try {
    co_await on(handle, not_started(started));
    ADD_FAILURE() << "expected cross-runtime failure";
  } catch (const std::logic_error&) {
    verify(!started);
  }
}

Task<bool> wait_for_stop(std::atomic<bool>& armed) {
  const auto token = co_await faio::this_coro::stop_token();
  armed.store(true, std::memory_order_release);
  armed.notify_all();
  while (!token.stop_requested())
    co_await faio::this_coro::yield();
  co_return true;
}

Task<bool> forward_stop(BasicRuntimeAnchor<> handle, std::atomic<bool>& armed) {
  co_return co_await on(handle, wait_for_stop(armed));
}

void ready(std::atomic<bool>& value) {
  value.wait(false, std::memory_order_acquire);
}

TEST(CoroutineOn, TransferAndStop) {
  const auto cfg = faio::ConfigBuilder{}.set_num_workers(2).build();
  faio::runtime::CurrentThreadRuntime current;
  AnchoredRuntime target{cfg};
  verify(current.block_on(chain(target.anchor())) == 41);
  target.block_on(same(target.anchor()));
  target.block_on(std::move(same(target.anchor())).with_no_stealing());
  current.block_on(std::move(restricted(target.anchor())).with_no_stealing());
  bool started{};
  BasicRuntimeAnchor<> expired;
  {
    AnchoredRuntime scoped{cfg};
    expired = scoped.anchor();
  }
  current.block_on(reject(expired, started));
  std::atomic<bool> armed{};
  std::jthread cancel_target{[&] {
    ready(armed);
    target.stop(faio::io::ShutdownPolicy::CANCEL_ALL);
  }};
  verify(current.block_on(forward_stop(target.anchor(), armed)));
  cancel_target.join();
  current.block_on(reject(target.anchor(), started));

  AnchoredRuntime another{cfg};
  faio::runtime::MultiThreadRuntime source{cfg};
  std::atomic<bool> source_armed{};
  std::jthread cancel_source{[&] {
    ready(source_armed);
    source.stop(faio::io::ShutdownPolicy::CANCEL_ALL);
  }};
  verify(source.block_on(forward_stop(another.anchor(), source_armed)));
  cancel_source.join();
}
}  // namespace runtime_transfer
}  // namespace

namespace {
namespace stream_sequence {
using faio::StreamProducer;
using faio::StreamReader;
using faio::with_stream;

faio::Task<void> no_prefetch() {
  int produced = 0;
  co_await with_stream<std::unique_ptr<int>>(
      [&](StreamProducer<std::unique_ptr<int>>& output) -> faio::Task<void> {
        ++produced;
        co_await output.emit(std::make_unique<int>(5));
        ++produced;
        co_await output.emit(std::make_unique<int>(7));
        ++produced;
      },
      [&](StreamReader<std::unique_ptr<int>>& input) -> faio::Task<void> {
        EXPECT_EQ(produced, 0);
        auto first = co_await input.next();
        EXPECT_EQ(**first, 5);
        EXPECT_EQ(produced, 1);
        auto second = co_await input.next();
        EXPECT_EQ(**second, 7);
        EXPECT_EQ(produced, 2);
        EXPECT_FALSE(co_await input.next());
        EXPECT_FALSE(co_await input.next());
        EXPECT_EQ(produced, 3);
      });
}

faio::Task<void> early_exit() {
  std::atomic<bool> advanced_after_emit{};
  co_await with_stream<int>(
      [&](StreamProducer<int>& output) -> faio::Task<void> {
        co_await output.emit(9);
        advanced_after_emit = true;
      },
      [](StreamReader<int>& input) -> faio::Task<void> {
        EXPECT_EQ((co_await input.next()).value(), 9);
      });
  EXPECT_FALSE(advanced_after_emit);
  try {
    co_await with_stream<int>(
        [](StreamProducer<int>&) -> faio::Task<void> {
          throw std::runtime_error("producer");
          co_return;
        },
        [](StreamReader<int>& input) -> faio::Task<void> { (void)co_await input.next(); });
    ADD_FAILURE() << "missing producer error";
  } catch (const std::runtime_error& error) {
    EXPECT_STREQ(error.what(), "producer");
  }
}

TEST(CoroutineStream, NoPrefetchMoveOnlyAndEof) {
  faio::runtime::CurrentThreadRuntime runtime;
  runtime.block_on(no_prefetch());
}

TEST(CoroutineStream, EarlyExitAndUpstreamException) {
  faio::runtime::MultiThreadRuntime runtime{faio::ConfigBuilder{}.set_num_workers(4).build()};
  runtime.block_on(early_exit());
}
}  // namespace stream_sequence
}  // namespace

namespace {
namespace serial_domain {
faio::Task<void> serial() {
  faio::SerialDomain domain;
  std::atomic<int> inside{};
  std::atomic<int> completed{};
  (co_await faio::task_group([&](faio::TaskGroupContext& group) -> faio::Task<void> {
    for (int i = 0; i < 32; ++i) {
      (void)group.spawn_observed(domain.run([&]() -> faio::Task<void> {
        EXPECT_EQ(inside.fetch_add(1), 0);
        co_await faio::this_coro::yield();
        EXPECT_EQ(inside.fetch_sub(1), 1);
        ++completed;
      }));
    }
    co_return;
  })).body_.value_or_throw();
  co_await domain.close();
  EXPECT_EQ(completed, 32);
  try {
    co_await domain.run([]() -> faio::Task<void> { co_return; });
    ADD_FAILURE() << "closed domain accepted new work";
  } catch (const std::logic_error&) {
  }
}

TEST(CoroutineSerial, HoldsExclusionAcrossYield) {
  faio::runtime::MultiThreadRuntime runtime{faio::ConfigBuilder{}.set_num_workers(4).build()};
  runtime.block_on(serial());
}
}  // namespace serial_domain
}  // namespace

namespace {
namespace async_sequence {
class Item {
 public:
  explicit Item(int& live, int& high) : live_(&live) { high = std::max(high, ++live); }

  Item(Item&& other) noexcept : live_(std::exchange(other.live_, nullptr)) {}

  Item& operator=(Item&&) = delete;

  ~Item() {
    if (live_)
      --*live_;
  }

  int* live_{};
};

faio::Task<void> limited(std::size_t limit) {
  int live = 0, high = 0, done = 0;
  co_await faio::for_each_concurrent<Item>(
      limit,
      [&](faio::StreamProducer<Item>& sink) -> faio::Task<void> {
        for (int i = 0; i < 30; ++i)
          co_await sink.emit(Item{live, high});
      },
      [&](Item value) -> faio::Task<void> {
        EXPECT_TRUE(value.live_);
        co_await faio::this_coro::yield();
        ++done;
      });
  EXPECT_EQ(done, 30);
  EXPECT_EQ(live, 0);
  EXPECT_LE(high, static_cast<int>(limit));
}

faio::Task<void> fails() {
  std::size_t emitted = 0;
  try {
    co_await faio::for_each_concurrent<int>(
        2,
        [&](faio::StreamProducer<int>& sink) -> faio::Task<void> {
          while (true) {
            ++emitted;
            co_await sink.emit(3);
          }
        },
        [](int) -> faio::Task<void> {
          throw std::runtime_error("operation");
          co_return;
        });
    ADD_FAILURE() << "operation failure was not propagated";
  } catch (const std::runtime_error& error) {
    EXPECT_STREQ(error.what(), "operation");
  }
  EXPECT_LE(emitted, 2);
}

TEST(CoroutineAsyncSequence, BoundedMoveOnlyAndErrors) {
  faio::runtime::CurrentThreadRuntime runtime;
  for (const auto n : {1u, 2u, 32u})
    runtime.block_on(limited(n));
  runtime.block_on(fails());
}
}  // namespace async_sequence
}  // namespace
