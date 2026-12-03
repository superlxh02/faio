module;

#include <faio/experimental/runtime.h>
#include <faio/experimental/runtime_options.h>

#if FAIO_EXPERIMENTAL_HAS_REFLECTION
#include <faio/experimental/reflection.h>
#include <faio/detail/experimental/async_entry.hpp>
#endif
#if FAIO_EXPERIMENTAL_TASK_LIFECYCLE
#include <faio/experimental/lifecycle.h>
#endif
#if FAIO_EXPERIMENTAL_HAS_EXECUTION
#include <faio/experimental/execution.h>
#endif

export module faio.experimental;
export import faio;

export namespace faio::experimental {
using ::faio::experimental::current_thread_defaults;
using ::faio::experimental::CurrentThreadRuntime;
using ::faio::experimental::CurrentThreadScheduler;
using ::faio::experimental::EntryExitPolicy;
using ::faio::experimental::ExecutionScheduler;
using ::faio::experimental::IoBackendOption;
using ::faio::experimental::multi_thread_defaults;
using ::faio::experimental::MultiThreadRuntime;
using ::faio::experimental::MultiThreadScheduler;
using ::faio::experimental::OptionsError;
using ::faio::experimental::runtime_options_t;
using ::faio::experimental::RuntimeRef;
using ::faio::experimental::SenderJoinHandle;
using ::faio::experimental::this_runtime;
using ::faio::experimental::to_runtime_config;
using ::faio::experimental::validate_options;

#if FAIO_EXPERIMENTAL_HAS_REFLECTION
using ::faio::experimental::main;
using ::faio::experimental::MainAnnotationType;
using ::faio::experimental::runtime_options_of;

namespace detail {
using ::faio::experimental::detail::entry_function_of;
using ::faio::experimental::detail::run_main;
}  // namespace detail
#endif
#if FAIO_EXPERIMENTAL_TASK_LIFECYCLE
using ::faio::experimental::lifecycle_t;
#endif
#if FAIO_EXPERIMENTAL_HAS_EXECUTION
using ::faio::experimental::as_sender;
using ::faio::experimental::ExecutionError;
using ::faio::experimental::ScheduleSender;
using ::faio::experimental::spawn_sender;
using ::faio::experimental::with_default_runtime;
#endif
}  // namespace faio::experimental
