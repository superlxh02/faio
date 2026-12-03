module;

#include <coroutine>
#include <tuple>
#include <vector>
#include <faio/coroutine/awaiter.hpp>
#include <faio/coroutine/composition.hpp>
#include <faio/coroutine/lifecycle.hpp>
#include <faio/coroutine/sequence.hpp>
#include <faio/coroutine/task.hpp>

export module faio.coroutine;
export import faio.common;

// Coroutine syntax and structured bindings perform lookup in std at the
// importing call site. Keep their protocol names visible without a std module.
export namespace std {
using ::std::coroutine_handle;
using ::std::coroutine_traits;
using ::std::get;
using ::std::noop_coroutine;
using ::std::noop_coroutine_handle;
using ::std::noop_coroutine_promise;
using ::std::suspend_always;
using ::std::suspend_never;
using ::std::tuple_element;
using ::std::tuple_element_t;
using ::std::tuple_size;
using ::std::tuple_size_v;
#if defined(FAIO_EXPERIMENTAL_HAS_REFLECTION) && FAIO_EXPERIMENTAL_HAS_REFLECTION
// GCC 的 annotations_of 在调用方查找 std::vector，惰性任务构造也会触发该查询。
using ::std::vector;
#endif
}  // namespace std

export namespace faio {
using ::faio::await_operation;
using ::faio::await_operation_for;
using ::faio::AwaiterFacade;
using ::faio::BasicSchedulerRef;
using ::faio::BasicScopeContext;
using ::faio::BasicTaskGroupContext;
using ::faio::BasicTaskLifetimeRef;
using ::faio::branch_failure_t;
using ::faio::CleanupError;
using ::faio::complete_before;
using ::faio::CoroutineAwaiter;
using ::faio::coroutine_scheduler;
using ::faio::DeadlineOutcome;
using ::faio::DeadlineStatus;
using ::faio::DefaultScheduler;
using ::faio::for_each_concurrent;
using ::faio::group_child_result_t;
using ::faio::GroupErrorPolicy;
using ::faio::group_options_t;
using ::faio::group_result_t;
using ::faio::join;
using ::faio::join_all;
using ::faio::join_all_limited;
using ::faio::join_all_settled;
using ::faio::JoinHandle;
using ::faio::join_settled;
using ::faio::make_awaiter;
using ::faio::make_error_code;
using ::faio::race_in;
using ::faio::RaceResult;
using ::faio::ready_sink;
using ::faio::same_scheduler;
using ::faio::SchedulerApi;
using ::faio::SchedulerRef;
using ::faio::SchedulerRefFor;
using ::faio::scope;
using ::faio::ScopeContext;
using ::faio::ScopedJoinHandle;
using ::faio::select;
using ::faio::select_result_t;
using ::faio::select_success;
using ::faio::select_success_result_t;
using ::faio::SerialDomain;
using ::faio::settle;
using ::faio::SharedResult;
using ::faio::SharedTask;
using ::faio::StreamProducer;
using ::faio::StreamReader;
using ::faio::Task;
using ::faio::task_exit_t;
using ::faio::task_group;
using ::faio::TaskGroupContext;
using ::faio::TaskGroupErrc;
using ::faio::task_group_error_category;
using ::faio::task_lifecycle_policy;
using ::faio::task_lifetime;
using ::faio::TaskLifetimeApi;
using ::faio::TaskLifetimeRef;
using ::faio::TaskOutcome;
using ::faio::TaskOutcomeStatus;
using ::faio::TaskStopReason;
using ::faio::with_cleanup;
using ::faio::with_stop_token;
using ::faio::with_stream;
}  // namespace faio

export namespace faio::experimental {
using ::faio::experimental::for_each_concurrent;
using ::faio::experimental::SerialDomain;
using ::faio::experimental::StreamProducer;
using ::faio::experimental::StreamReader;
using ::faio::experimental::with_stream;
}  // namespace faio::experimental

export namespace faio::this_coro {
using ::faio::this_coro::scheduler;
using ::faio::this_coro::scheduler_t;
using ::faio::this_coro::stop_token;
using ::faio::this_coro::stop_token_t;
using ::faio::this_coro::worker_id;
using ::faio::this_coro::worker_id_t;
using ::faio::this_coro::yield;
using ::faio::this_coro::yield_if_needed;
using ::faio::this_coro::yield_if_needed_t;
using ::faio::this_coro::yield_t;
}  // namespace faio::this_coro
