#ifndef FAIO_IMPORT_MODULE
#define FAIO_IMPORT_MODULE faio
#endif

import FAIO_IMPORT_MODULE;

#if defined(FAIO_IMPORT_HAS_TASK)
namespace {

struct completed_coroutine_t {
  class promise_type {
   public:
    completed_coroutine_t get_return_object() noexcept { return {}; }

    std::suspend_never initial_suspend() noexcept { return {}; }

    std::suspend_never final_suspend() noexcept { return {}; }

    void return_void() noexcept {}

    void unhandled_exception() noexcept {}
  };
};

completed_coroutine_t check_coroutine(int& result) {
  co_await std::suspend_never{};
  result = 42;
  co_return;
}

static_assert(sizeof(std::coroutine_handle<>) > 0);

faio::Task<int> value() {
  co_return 42;
}

faio::Task<int> nested() {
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
  const faio::Expected<int> expected{42};
  if (!expected || *expected != 42)
    return 1;
#elif defined(FAIO_IMPORT_IO)
  const faio::io::MemoryStream stream;
  if (!stream.bytes().empty())
    return 1;
#elif defined(FAIO_IMPORT_STDIO)
  if (!faio::block_on(faio::stdio::println("stdio={}", 42)))
    return 1;
  auto stream = faio::stdio::out();
  if (!faio::block_on(stream.flush()))
    return 1;
#elif defined(FAIO_IMPORT_NET)
  static_assert(requires(faio::io::IoContext context) {
    faio::net::TcpListener::bind("127.0.0.1:0");
    faio::net::UdpSocket::bind(context, "127.0.0.1:0");
    faio::net::TcpStream::connect(context, "localhost:80");
  });
#if !defined(_WIN32)
  static_assert(requires(faio::io::IoContext context) {
    faio::net::unix::Endpoint::pathname("/tmp/faio-import.sock");
    faio::net::unix::UnixListener::bind("/tmp/faio-import.sock", context);
    faio::net::unix::UnixStream::connect(context, "/tmp/faio-import.sock");
    faio::net::unix::UnixDatagram::bind("/tmp/faio-import.sock", context);
  });
#endif
  const auto address = faio::net::Endpoint::parse("127.0.0.1", 42);
  if (!address || address->port() != 42)
    return 1;
#elif defined(FAIO_IMPORT_FS)
  const faio::fs::Path path{"."};
  if (path.empty())
    return 1;
#elif defined(FAIO_IMPORT_SYNC)
  faio::sync::Mutex mutex;
  if (!mutex.try_lock())
    return 1;
  mutex.unlock();
#elif defined(FAIO_IMPORT_TIME)
  static_assert(faio::time::MissedTickBehavior::BURST != faio::time::MissedTickBehavior::SKIP);
#elif defined(FAIO_IMPORT_LOG)
  if (faio::log::logger().get_level() != faio::log::Level::INFO)
    return 1;
  faio::log::set_level(faio::log::Level::OFF);
  faio::log::info("imported logger {}", 42);
  faio::log::set_level(faio::log::Level::INFO);
#elif defined(FAIO_IMPORT_TLS)
  if (!faio::tls::ServerName::parse("localhost"))
    return 1;
#elif defined(FAIO_IMPORT_PROCESS)
  const faio::process::Command command{"unused-command"};
#endif
}
