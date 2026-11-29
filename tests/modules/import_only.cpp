#ifndef FAIO_IMPORT_MODULE
#define FAIO_IMPORT_MODULE faio
#endif

import FAIO_IMPORT_MODULE;

#if defined(FAIO_IMPORT_HAS_TASK)
namespace {

struct completed_coroutine {
  struct promise_type {
    completed_coroutine get_return_object() noexcept { return {}; }

    std::suspend_never initial_suspend() noexcept { return {}; }

    std::suspend_never final_suspend() noexcept { return {}; }

    void return_void() noexcept {}

    void unhandled_exception() noexcept {}
  };
};

completed_coroutine check_coroutine(int& result) {
  co_await std::suspend_never{};
  result = 42;
  co_return;
}

static_assert(sizeof(std::coroutine_handle<>) > 0);

faio::task<int> value() {
  co_return 42;
}

faio::task<int> nested() {
  const auto [left, right] = co_await faio::join(value(), value());
  co_return (left + right) / 2;
}

}  // namespace
#endif

int main() {
#if defined(FAIO_IMPORT_HAS_TASK)
  int result{};
  check_coroutine(result);
  if (result != 42)
    return 1;
#endif

#if defined(FAIO_IMPORT_HAS_RUNTIME)
  if (faio::block_on(nested()) != 42)
    return 1;
#elif defined(FAIO_IMPORT_HAS_TASK)
  const auto task = nested();
#endif

#if defined(FAIO_IMPORT_COMMON)
  const faio::expected<int> expected{42};
  if (!expected || *expected != 42)
    return 1;
#elif defined(FAIO_IMPORT_IO)
  const faio::io::memory_stream stream;
  if (!stream.bytes().empty())
    return 1;
#elif defined(FAIO_IMPORT_STDIO)
  if (!faio::block_on(faio::stdio::println("stdio={}", 42)))
    return 1;
  auto stream = faio::stdio::out();
  if (!faio::block_on(stream.flush()))
    return 1;
#elif defined(FAIO_IMPORT_NET)
  static_assert(requires(faio::io::io_context context) {
    faio::net::tcp_listener::bind("127.0.0.1:0");
    faio::net::udp_socket::bind(context, "127.0.0.1:0");
    faio::net::tcp_stream::connect(context, "localhost:80");
  });
#if !defined(_WIN32)
  static_assert(requires(faio::io::io_context context) {
    faio::net::unix::endpoint::pathname("/tmp/faio-import.sock");
    faio::net::unix::unix_listener::bind("/tmp/faio-import.sock", context);
    faio::net::unix::unix_stream::connect(context, "/tmp/faio-import.sock");
    faio::net::unix::unix_datagram::bind("/tmp/faio-import.sock", context);
  });
#endif
  const auto address = faio::net::endpoint::parse("127.0.0.1", 42);
  if (!address || address->port() != 42)
    return 1;
#elif defined(FAIO_IMPORT_FS)
  const faio::fs::path path{"."};
  if (path.empty())
    return 1;
#elif defined(FAIO_IMPORT_SYNC)
  faio::sync::mutex mutex;
  if (!mutex.try_lock())
    return 1;
  mutex.unlock();
#elif defined(FAIO_IMPORT_TIME)
  static_assert(faio::time::missed_tick_behavior::BURST != faio::time::missed_tick_behavior::SKIP);
#elif defined(FAIO_IMPORT_LOG)
  if (faio::log::logger().get_level() != faio::log::level::info)
    return 1;
  faio::log::set_level(faio::log::level::off);
  faio::log::info("imported logger {}", 42);
  faio::log::set_level(faio::log::level::info);
#elif defined(FAIO_IMPORT_TLS)
  if (!faio::tls::server_name::parse("localhost"))
    return 1;
#elif defined(FAIO_IMPORT_PROCESS)
  const faio::process::command command{"unused-command"};
#endif
}
