module;

#include <faio/runtime/default.hpp>
#include <faio/runtime/instance.hpp>
#include <faio/coroutine/awaiter.hpp>

export module faio.runtime;
export import faio.io;

export namespace faio {
using ::faio::AnchoredRuntime;
using ::faio::BasicRuntimeAnchor;
using ::faio::block_on;
using ::faio::ConfigBuilder;
using ::faio::on;
using ::faio::spawn;
using ::faio::spawn_blocking;
using ::faio::spawn_detached;
}  // namespace faio

export namespace faio::runtime {
using ::faio::runtime::BasicRuntime;
using ::faio::runtime::BlockingPoolPolicy;
using ::faio::runtime::Config;
using ::faio::runtime::configure;
using ::faio::runtime::CurrentThreadRuntime;
using ::faio::runtime::Mode;
using ::faio::runtime::MultiThreadRuntime;
using ::faio::runtime::shutdown;
#if defined(__linux__)
using ::faio::runtime::IoBackend;
#endif
}  // namespace faio::runtime

export namespace faio::experimental {
using ::faio::experimental::AnchoredRuntime;
using ::faio::experimental::BasicRuntimeAnchor;
using ::faio::experimental::on;
}  // namespace faio::experimental
