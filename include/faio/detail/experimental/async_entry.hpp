/**
 * @file faio/detail/experimental/async_entry.hpp
 * @brief 反射异步入口。
 */
#ifndef FAIO_DETAIL_EXPERIMENTAL_ASYNC_ENTRY_HPP
#define FAIO_DETAIL_EXPERIMENTAL_ASYNC_ENTRY_HPP

#include "faio/detail/coroutine/context/thread_context.hpp"
#include "faio/detail/experimental/reflection.hpp"
#include "faio/detail/coroutine/launch/root_task.hpp"
#include "faio/detail/runtime/default.hpp"
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <optional>
#include <stop_token>
#include <type_traits>

namespace faio::experimental {
/** @brief 标识并关联反射异步入口函数的注解值。 */
class MainAnnotationType {
 public:
  /** @brief 构造标记给定异步入口的注解。 */
  consteval MainAnnotationType operator()(faio::Task<int> (&)(int, char**)) const { return {}; }
};

inline constexpr MainAnnotationType main{};

namespace detail {

/** @brief 反射给定异步入口函数。 */
consteval std::meta::info entry_function_of(faio::Task<int> (&entry)(int, char**)) {
  return std::meta::reflect_function(entry);
}

/** @brief 异步入口及其派生任务的停止、结果与排空状态。 */
struct entry_scope_t {
  std::stop_source stop_{}; /**< 入口停止源，向已登记的等待者广播协作取消请求。 */
  faio::detail::TaskTracker
      tracker_{}; /**< 跟踪本任务及其派生任务的完成数量，计数归零后才允许排空操作返回。 */
  std::optional<int> result_{}; /**< 异步入口完成后保存的返回值。 */
  std::exception_ptr error_{};  /**< 跨异步边界保存异常，在领取结果时重新抛出。 */
  EntryExitPolicy exit_policy_{
      EntryExitPolicy::CANCEL_AND_DRAIN}; /**< 入口任务返回后对派生任务采用的取消或排空策略。 */
  faio::detail::CancellationErrorPolicy cancellation_policy_{
      faio::detail::CancellationErrorPolicy::
          NORMAL_IF_STOP_REQUESTED}; /**< 随任务上下文传递的策略，用于处理未观察的取消异常。 */
};

/** @brief 将运行时停止请求转发给入口停止源。 */
class EntryForwardStop {
 public:
  std::stop_source* source_; /**< 入口停止源，向已登记的等待者广播协作取消请求。 */

  /** @brief 向入口停止源转发停止请求。 */
  void operator()() const noexcept { source_->request_stop(); }
};

/** @brief 验证异步入口，读取显式选项或使用默认选项。 */
template <std::meta::info Entity>
consteval runtime_options_t entry_options() {
  if (std::meta::annotations_of_with_type(Entity, ^^MainAnnotationType).size() != 1)
    throw "faio experimental: entry requires exactly one faio::experimental::main annotation";
  static_assert(std::meta::is_function(Entity),
                "faio experimental: entry signature must be faio::Task<int>(int, char**)");
  if constexpr (std::meta::is_function(Entity)) {
    if (std::meta::parent_of(Entity) != ^^::)
      throw "faio experimental: entry must be in global namespace";
    static_assert(std::is_same_v<decltype(&[:Entity:]), faio::Task<int> (*)(int, char**)>,
                  "faio experimental: entry signature must be faio::Task<int>(int, char**)");
  }
  return runtime_options_of<Entity>();
}

/** @brief 执行异步入口并保存结果，按退出策略向派生任务请求协作停止。 */
template <std::meta::info Entity>
faio::detail::RootTask entry_root_task_wrapper(entry_scope_t* scope, int argc, char** argv) {
  try {
    scope->result_.emplace(co_await [:Entity:](argc, argv));
  } catch (...) {
    scope->error_ = std::current_exception();
  }
  if (scope->error_ || scope->exit_policy_ == EntryExitPolicy::CANCEL_AND_DRAIN)
    scope->stop_.request_stop();
}

/** @brief 构造入口根任务，并安装任务组、停止令牌与取消策略上下文。 */
template <std::meta::info Entity>
faio::detail::RootTask make_entry_root_task(entry_scope_t* scope, int argc, char** argv) {
  auto root = entry_root_task_wrapper<Entity>(scope, argc, argv);
  root.set_context({.scope_ = &scope->tracker_,
                    .stop_token_ = scope->stop_.get_token(),
                    .cancellation_policy_ = scope->cancellation_policy_});
  return root;
}

template <std::meta::info Entity>
int run_main(int faio_argc, char** faio_argv) noexcept {
  constexpr auto options = entry_options<Entity>();
  faio::runtime::detail::DefaultRuntimeService* service{};
  std::exception_ptr error;
  int result = EXIT_FAILURE;
  try {
    const auto config = to_runtime_config(options);
    service = &faio::runtime::detail::default_service();
    service->configure(config);
    result = service->with_context([&](faio::runtime::detail::RuntimeContext& context) {
      entry_scope_t scope{.exit_policy_ = options.exit_policy_};
      std::stop_callback parent_stop{context.stop_token(), EntryForwardStop{&scope.stop_}};
      auto root = make_entry_root_task<Entity>(&scope, faio_argc, faio_argv);
      scope.tracker_.add();
      context.run_entry(root, scope.tracker_);
      if (scope.error_)
        std::rethrow_exception(scope.error_);
      return scope.result_.value();
    });
  } catch (...) {
    error = std::current_exception();
  }
  if (service) {
    try {
      service->shutdown(faio::io::ShutdownPolicy::CANCEL_ALL);
    } catch (...) {
      if (!error)
        error = std::current_exception();
    }
  }
  if (error) {
    try {
      std::rethrow_exception(error);
    } catch (const std::exception& failure) {
      std::fprintf(stderr, "faio experimental: entry failed: %s\n", failure.what());
    } catch (...) {
      std::fputs("faio experimental: entry failed with unknown exception\n", stderr);
    }
    return EXIT_FAILURE;
  }
  return result;
}
}  // namespace detail
}  // namespace faio::experimental
#endif
