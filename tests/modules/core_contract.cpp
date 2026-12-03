#include <array>
#include <cerrno>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>
#if !defined(_WIN32)
#include <unistd.h>
#if defined(unix)
#undef unix
#endif
#endif

#if defined(FAIO_EXPERIMENTAL_HAS_REFLECTION) && FAIO_EXPERIMENTAL_HAS_REFLECTION
#include <meta>
#endif

#if defined(FAIO_USE_HEADERS) && FAIO_USE_HEADERS
#include <faio/faio.hpp>
#else
import faio;
#endif

namespace {

constexpr bool match_values() {
  const std::optional<int> value{21};
  const auto doubled = faio::match(
      value, faio::some([](int number) { return number * 2; }), faio::none([] { return 0; }));
  const std::expected<void, int> completed;
  return doubled == 42 && faio::match(completed, faio::ok([] { return true; }), faio::err([](int) {
                                        return false;
                                      }));
}

static_assert(match_values());

#if !defined(FAIO_USE_HEADERS) || !FAIO_USE_HEADERS
static_assert(requires(const faio::io::IoContext& context,
                       const faio::io::IoEngine& engine,
                       const faio::io::IoDriverRef& driver) {
  { context.failure_error() } noexcept -> std::same_as<int>;
  { engine.failure_error() } noexcept -> std::same_as<int>;
  { driver.failure_error() } noexcept -> std::same_as<int>;
});

static_assert(requires(int descriptor, char* bytes, int option) {
  { faio::io::cancel(descriptor).await_resume() } -> std::same_as<faio::Expected<void>>;
  { faio::io::fsync(descriptor).await_resume() } -> std::same_as<faio::Expected<void>>;
  {
    faio::io::getsockopt(descriptor, 0, 0, &option, sizeof(option)).await_resume()
  } -> std::same_as<faio::Expected<std::size_t>>;
  {
    faio::io::setsockopt(descriptor, 0, 0, &option, sizeof(option)).await_resume()
  } -> std::same_as<faio::Expected<std::size_t>>;
  {
    faio::io::readv(descriptor, nullptr, 0).await_resume()
  } -> std::same_as<faio::Expected<std::size_t>>;
  {
    faio::io::writev(descriptor, nullptr, 0).await_resume()
  } -> std::same_as<faio::Expected<std::size_t>>;
  {
    faio::io::recvfrom(descriptor, bytes, 1, 0, nullptr, nullptr).await_resume()
  } -> std::same_as<faio::Expected<std::size_t>>;
  {
    faio::io::sendto(descriptor, bytes, 1, 0, nullptr, 0).await_resume()
  } -> std::same_as<faio::Expected<std::size_t>>;
});

#if defined(__linux__)
static_assert(requires {
  { faio::io::open2("", nullptr).await_resume() } -> std::same_as<faio::Expected<int>>;
  { faio::io::openat2(0, "", nullptr).await_resume() } -> std::same_as<faio::Expected<int>>;
});
#endif

#if defined(_WIN32)
using NativeSocketResult = decltype(faio::io::socket(0, 0, 0).await_resume());
static_assert(sizeof(NativeSocketResult::value_type) == sizeof(std::intptr_t));
static_assert(requires(faio::io::windows::FileHandle handle) {
  {
    faio::io::open("", 0).await_resume()
  } -> std::same_as<faio::Expected<faio::io::windows::FileHandle>>;
  {
    faio::io::read(handle, nullptr, 0).await_resume()
  } -> std::same_as<faio::Expected<std::size_t>>;
  {
    faio::io::write(handle, nullptr, 0).await_resume()
  } -> std::same_as<faio::Expected<std::size_t>>;
  {
    faio::io::readv(handle, nullptr, 0).await_resume()
  } -> std::same_as<faio::Expected<std::size_t>>;
  {
    faio::io::writev(handle, nullptr, 0).await_resume()
  } -> std::same_as<faio::Expected<std::size_t>>;
  { faio::io::fsync(handle).await_resume() } -> std::same_as<faio::Expected<void>>;
  { faio::io::close(handle).await_resume() } -> std::same_as<faio::Expected<void>>;
});
#endif
#endif

faio::Task<int> delayed_value(int value) {
  co_await faio::time::sleep(std::chrono::milliseconds{10});
  co_return value;
}

faio::Task<int> joined_answer() {
  auto first = faio::spawn(delayed_value(20));
  const auto first_value = co_await first;
  const auto [second_value, third_value] =
      co_await faio::join(delayed_value(11), delayed_value(11));
  co_return first_value + second_value + third_value;
}

class ImmediateValue {
 public:
  template <class Completion>
  void on_suspend(Completion completion) noexcept {
    std::move(completion).complete();
  }

  int on_resume() && noexcept { return 42; }
};

faio::Task<int> limited_child(int value, int& active, int& peak) {
  ++active;
  if (active > peak)
    peak = active;
  co_await faio::this_coro::yield();
  --active;
  co_return value;
}

faio::Task<void> stable_contract() {
  using namespace std::chrono_literals;

  int active{};
  int peak{};
  std::vector<faio::Task<int>> children;
  for (int value = 0; value != 5; ++value)
    children.push_back(limited_child(value, active, peak));
  auto outcomes = co_await faio::join_all_limited(2, std::move(children));
  if (outcomes.size() != 5 || active != 0 || peak != 2)
    throw std::runtime_error("limited join violated its concurrency window");
  for (std::size_t index = 0; index != outcomes.size(); ++index)
    if (outcomes[index].value_or_throw() != static_cast<int>(index))
      throw std::runtime_error("limited join changed input order");

  const std::variant<int, int> value{std::in_place_index<1>, 42};
  const auto selected = faio::match(value,
                                    faio::index_case<0>([](int) { return 0; }),
                                    faio::index_case<1>([](int number) { return number; }));
  if (selected != 42)
    throw std::runtime_error("variant matching returned the wrong value");

  const faio::Expected<int> result{42};
  const auto printed =
      co_await faio::stdio::println("match={} optional={}", result, std::optional<int>{7});
  if (!printed)
    throw std::runtime_error("formatted standard output failed");
  auto output = faio::stdio::out();
  if (!(co_await output.flush()))
    throw std::runtime_error("standard output flush failed");

  co_await faio::time::sleep(1ms);
  auto endpoints = faio::sync::Mpsc<int>::make(1);
  (co_await endpoints.first.send(co_await faio::make_awaiter(ImmediateValue{}))).value();
  if ((co_await endpoints.second.recv()).value() != 42)
    throw std::runtime_error("channel lost the awaiter result");

  const std::array<char, 4> payload{'f', 'a', 'i', 'o'};
  std::array<char, 4> bytes{};
  faio::io::MemoryStream stream;
  (co_await faio::io::write_all(stream, payload)).value();
  const auto offset = (co_await stream.seek(0)).value();
  const auto read = (co_await faio::io::read_exact(stream, bytes)).value();
  if (offset != 0 || read != payload.size() || bytes != payload)
    throw std::runtime_error("stream round trip failed");

  auto [left, right] = faio::io::duplex(payload.size());
  const auto written = (co_await left.write(payload)).value();
  (co_await left.shutdown_write()).value();
  bytes.fill(0);
  const auto consumed = (co_await right.read(bytes)).value();
  const auto eof = (co_await right.read(bytes)).value();
  if (written != payload.size() || consumed != payload.size() || bytes != payload || eof != 0)
    throw std::runtime_error("duplex stream round trip failed");

  auto directory = (co_await faio::fs::read_dir(std::filesystem::temp_directory_path())).value();
  (co_await directory.close()).value();

#if !defined(_WIN32)
  constexpr std::string_view socket_path = "/tmp/faio-contract.sock";
  if (faio::net::unix::Endpoint::pathname(socket_path).value().path() != socket_path)
    throw std::runtime_error("Unix socket address lost its path");

  auto unix_directory = (std::filesystem::temp_directory_path() / "fc-XXXXXX").string();
  if (!::mkdtemp(unix_directory.data()))
    throw std::runtime_error("Unix socket temporary directory creation failed");

  class UnixCleanup {
   public:
    std::filesystem::path directory_;

    ~UnixCleanup() {
      std::error_code ignored;
      std::filesystem::remove_all(directory_, ignored);
    }
  } unix_files{unix_directory};

  const auto unix_path = (unix_files.directory_ / "s").string();
  auto unix_listener = faio::net::unix::UnixListener::bind(unix_path).value();
  auto unix_client = (co_await faio::net::unix::UnixStream::connect(unix_path)).value();
  auto unix_accepted = (co_await unix_listener.accept()).value();
  (co_await unix_client.write_all(payload)).value();
  bytes.fill(0);
  (co_await unix_accepted.first.read_exact(bytes)).value();
  if (bytes != payload)
    throw std::runtime_error("Unix text endpoint round trip failed");

  int pipe_fds[2];
  if (::pipe(pipe_fds) != 0)
    throw std::runtime_error("pipe creation failed");
  faio::io::unix::OwnedFd writer{pipe_fds[1]};
  faio::io::unix::AsyncFd<> reader{faio::io::unix::OwnedFd{pipe_fds[0]}};
  if (::write(writer.get(), "x", 1) != 1)
    throw std::runtime_error("pipe write failed");
  const auto readiness = (co_await reader.readable()).value();
  char byte{};
  if (!readiness.ready().is_readable() || ::read(reader.native_handle(), &byte, 1) != 1
      || byte != 'x')
    throw std::runtime_error("native descriptor readiness failed");
#endif

  const auto loopback = faio::net::Endpoint::parse("127.0.0.1", 0).value();
  const auto addresses = (co_await faio::net::lookup_host("127.0.0.1", 0)).value();
  if (addresses.size() != 1 || addresses.front() != loopback)
    throw std::runtime_error("numeric address resolution failed");
  const auto invalid_host = co_await faio::net::lookup_host(std::string{"x\0y", 3}, 0);
  if (invalid_host || invalid_host.error().native_code() != EINVAL)
    throw std::runtime_error("resolver accepted an embedded NUL");
  auto receiver = faio::net::UdpDatagram::bind("127.0.0.1:0").value();
  auto sender = faio::net::UdpDatagram::bind(loopback).value();
  (co_await sender.connect(receiver.local_addr().value().to_string())).value();
  const auto sent = (co_await sender.send(payload)).value();
  bytes.fill(0);
  const auto [count, source] = (co_await receiver.recv_from(bytes).set_timeout(3s)).value();
  if (sent != payload.size() || count != payload.size() || bytes != payload
      || source != sender.local_addr().value())
    throw std::runtime_error("UDP datagram round trip failed");

  auto listener = faio::net::TcpListener::bind("127.0.0.1:0").value();
  auto client =
      (co_await faio::net::TcpStream::connect(listener.local_addr().value().to_string())).value();
  auto accepted = (co_await listener.accept()).value();
  (co_await faio::io::write_all(client, std::span<const char>{payload})).value();
  bytes.fill(0);
  const auto tcp_read =
      (co_await faio::io::read_exact(accepted.first, std::span<char>{bytes})).value();
  if (tcp_read != bytes.size() || bytes != payload)
    throw std::runtime_error("TCP text endpoint round trip failed");
  (co_await faio::io::write_all(client, std::span<const char>{"x", 1})).value();
  (co_await client.shutdown(faio::io::ShutdownBehavior::WRITE)).value();
  std::array<char, 2> partial{};
  const auto partial_eof = co_await faio::io::read_exact(accepted.first, std::span<char>{partial});
  if (partial_eof || partial_eof.error().value() != faio::Error::UNEXPECTED_EOF
      || partial_eof.error().domain() != faio::ErrorDomain::FAIO
      || partial_eof.error().progress() != 1 || partial.front() != 'x')
    throw std::runtime_error("TCP reserved read delegation lost its partial EOF contract");
}

}  // namespace

int main() {
  try {
    if (faio::log::logger().name() != "faio")
      throw std::runtime_error("logger unavailable");
    const auto result = faio::block_on(joined_answer());
    faio::log::logger().info("The answer is {}", result);
    if (result != 42)
      throw std::runtime_error("spawned and joined tasks returned the wrong result");
    faio::runtime::CurrentThreadRuntime runtime;
    runtime.block_on(stable_contract());
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}
