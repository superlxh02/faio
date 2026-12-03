#include <cstdlib>
#include <stdexcept>

#if FAIO_EXPERIMENTAL_HAS_REFLECTION
#include <meta>
#endif
#if FAIO_EXPERIMENTAL_HAS_EXECUTION
#include <stdexec/execution.hpp>
#include <tuple>
#endif

#if defined(FAIO_USE_HEADERS) && FAIO_USE_HEADERS
#include <faio/experimental/runtime_options.h>
#if FAIO_EXPERIMENTAL_HAS_EXECUTION
#include <faio/experimental/execution.h>
#endif
#if FAIO_EXPERIMENTAL_HAS_REFLECTION
#include <faio/experimental/reflection.h>
#endif
#else
import faio.experimental;
#endif

#if FAIO_EXPERIMENTAL_HAS_REFLECTION
struct[[= faio::experimental::runtime_options_t{.workers_ = 3}]] configured_t {};

static_assert(faio::experimental::runtime_options_of<^^configured_t>().workers_ == 3);
#endif

int main() {
  using namespace faio::experimental;
  runtime_options_t options{.mode_ = faio::runtime::Mode::CURRENT_THREAD, .workers_ = 1};
  if (validate_options(options) != OptionsError::NONE
      || to_runtime_config(options).num_workers_ != 1)
    return EXIT_FAILURE;
#if FAIO_EXPERIMENTAL_HAS_EXECUTION
  CurrentThreadRuntime runtime;
  const auto value = runtime.run(stdexec::just(42));
  if (!value || std::get<0>(*value) != 42)
    return EXIT_FAILURE;
#endif
  options.workers_ = 2;
  return validate_options(options) == OptionsError::WORKERS ? EXIT_SUCCESS : EXIT_FAILURE;
}
