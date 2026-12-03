/**
 * @file test_io.cpp
 * @brief I/O 参数、完整传输、服务、资源生命周期与原生后端的单元测试。
 */
#include "test_helpers.hpp"
#include "faio/detail/io/stream/endian.hpp"
#include <gtest/gtest.h>
#include <array>
#include <string_view>
#include "faio/detail/io/awaiter/native_file.hpp"
#include "faio/detail/io/awaiter/socket_option.hpp"
#include <chrono>
#include <concepts>
#include <memory>
#include <stop_token>
#include <type_traits>
#include "faio/detail/io/awaiter/open.hpp"
#include <cstdio>
#include <semaphore>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "test_support.hpp"
#include "faio/detail/io/service/socket_service.hpp"
#include "faio/detail/io/engine.hpp"
#include "faio/detail/fs/provider/file_request.hpp"
#include <atomic>
#include <climits>
#include "faio/detail/io/traits/reserved_transfer.hpp"
#include "faio/detail/io/core/operation_registry.hpp"
#include <barrier>
#include <fstream>
#include <limits>
#include <optional>
#include <span>
#include <cstdint>
#include <cstring>
#include <system_error>
#include "faio/detail/io/backend/uring/execution_storage.hpp"
#include "faio/detail/io/core/operation_result.hpp"
#include <exception>

#if defined(_WIN32)
#include "faio/detail/io/backend/iocp/backend.hpp"
#include <io.h>
#endif

#if !defined(_WIN32)
#include <sys/ioctl.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#if defined(__linux__) && defined(FAIO_HAS_IO_URING) && FAIO_HAS_IO_URING
#include "faio/detail/io/backend/uring/backend.hpp"
#include "faio/detail/io/platform/unix/owned_fd.hpp"
#include <netinet/in.h>
#endif

namespace {
/** @brief 验证内存流的完整读写、游标及整数编码。 */
faio::Task<bool> memory_roundtrip() {
  faio::io::MemoryStream stream;
  faio_test::take(co_await faio::io::write_u32(stream, 0x12345678u));
  faio_test::take(co_await faio::io::write_all(stream, std::string_view{"faio"}));
  faio_test::take(co_await stream.seek(0));
  if (faio_test::take(co_await faio::io::read_u32(stream)) != 0x12345678u)
    co_return false;
  std::array<char, 4> bytes{};
  faio_test::take(co_await faio::io::read_exact(stream, bytes));
  co_return std::string_view(bytes.data(), bytes.size()) == "faio";
}

/** @brief EOF 错误携带此前已完成的读取进度。 */
faio::Task<bool> eof_progress() {
  faio::io::MemoryStream stream{std::string_view{"abc"}};
  std::array<char, 5> output{};
  const auto result = co_await faio::io::read_exact(stream, output);
  co_return !result && result.error().value() == faio::Error::UNEXPECTED_EOF
      && result.error().progress() == 3;
}

}  // namespace

/** @brief 内存流支持组合读写与整数编码。 */
TEST(Io, memory_stream) {
  faio::runtime::detail::RuntimeContext context{faio_test::config()};
  EXPECT_TRUE(context.block_on(memory_roundtrip()));
}

/** @brief 读取不足指定长度时报告 EOF 和已读取的字节数。 */
TEST(Io, PartialReadError) {
  faio::runtime::detail::RuntimeContext context{faio_test::config()};
  EXPECT_TRUE(context.block_on(eof_progress()));
}

namespace {
using LowRead = decltype(faio::io::recv(faio::io::detail::NativeDescriptor{}, nullptr, 0));
using StreamRead = decltype(std::declval<faio::net::TcpStream&>().read(std::span<char>{}));
using ClockType = std::chrono::steady_clock;
static_assert(std::same_as<decltype(std::declval<LowRead&>().set_timeout_at(
                               std::declval<ClockType::time_point>())),
                           LowRead&>);
static_assert(std::same_as<decltype(std::declval<LowRead&&>().set_timeout_at(
                               std::declval<ClockType::time_point>())),
                           LowRead>);
static_assert(
    std::same_as<decltype(std::declval<StreamRead&>().set_timeout(std::chrono::milliseconds{1})),
                 StreamRead&>);
static_assert(
    std::same_as<decltype(std::declval<StreamRead&&>().set_timeout(std::chrono::milliseconds{1})),
                 StreamRead>);
using NativeReadRequest = faio::io::detail::TypedRequest<faio::io::detail::OperationKind::READ>;
using NativeRead = decltype(faio::io::native_file_op(std::declval<faio::io::IoContext>(),
                                                     std::declval<NativeReadRequest>()));
using ResourceClose = decltype(faio::io::close(faio::io::detail::NativeDescriptor{}));
static_assert(std::constructible_from<NativeRead, faio::io::IoContext, NativeReadRequest, bool>);
static_assert(std::constructible_from<ResourceClose, faio::io::detail::NativeDescriptor>);

/** @brief 已过期的具体读取立即返回超时。 */
faio::Task<faio::Expected<std::int64_t>> read_with_expired_deadline(
    faio::io::IoContext context, faio::io::detail::NativeDescriptor descriptor) {
  char byte{};
  NativeReadRequest request;
  request.fd_ = descriptor;
  request.buffer_ = &byte;
  request.length_ = 1;
  auto operation = faio::io::native_file_op(std::move(context), std::move(request));
  operation.set_timeout_at(ClockType::now() - std::chrono::seconds{1});
  co_return co_await operation;
}

TEST(IoOptions, ExpiredTypedDeadlineReturnsTimeout) {
  faio::io::IoEngine engine;
  auto listener = faio_test::take(faio::net::TcpListener::bind(engine.context(), "127.0.0.1:0"));
  faio::runtime::CurrentThreadRuntime runtime;
  const auto result =
      runtime.block_on(read_with_expired_deadline(engine.context(), listener.as_native_handle()));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().value(), ETIMEDOUT);
  EXPECT_TRUE(engine.driver().quiescent());
}

/** @brief 预先停止的设置操作不能改变实际套接字选项。 */
faio::Task<bool> stopped_socket_option(faio::io::IoContext context,
                                       faio::io::detail::NativeDescriptor descriptor) {
  int initial{};
  socklen_t length = sizeof(initial);
  if (::getsockopt(descriptor, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<char*>(&initial), &length)
      != 0)
    co_return false;
  int enabled = initial == 0;
  auto command =
      faio::io::setsockopt(descriptor, SOL_SOCKET, SO_KEEPALIVE, &enabled, sizeof(enabled));
  command.with_context(context);
  const auto result = co_await command;
  int observed{};
  length = sizeof(observed);
  const auto queried = ::getsockopt(
      descriptor, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<char*>(&observed), &length);
  co_return !result && result.error().value() == ECANCELED && queried == 0 && observed == initial;
}

TEST(IoOptions, PreStoppedSocketOptionDoesNotExecute) {
  faio::io::IoEngine engine;
  auto listener = faio_test::take(faio::net::TcpListener::bind(engine.context(), "127.0.0.1:0"));
  faio::runtime::CurrentThreadRuntime runtime;
  std::stop_source stop;
  stop.request_stop();
  EXPECT_TRUE(runtime.block_on(faio::with_stop_token(
      stop.get_token(), stopped_socket_option(engine.context(), listener.as_native_handle()))));
}

/** @brief 通知父任务后在同一线程完成接纳，再等待没有到来的数据。 */
faio::Task<faio::Expected<std::size_t>> pending_read(faio::net::TcpStream& stream,
                                                     std::span<char> bytes,
                                                     faio::sync::Latch& entered) {
  auto operation = stream.read(bytes);
  operation.set_timeout(std::chrono::seconds{2});
  entered.count_down();
  co_return co_await operation;
}

/** @brief 将关闭等待器接入已存在的 task 调度，不改变其清理责任。 */
faio::Task<faio::Expected<void>> close_stream(faio::net::TcpStream& stream) {
  co_return co_await stream.close();
}

/** @brief 具名超时后可以重新接纳；重复关闭等待同一资源上的读取排空。 */
faio::Task<bool> options_direction_and_close() {
  auto listener = faio_test::take(faio::net::TcpListener::bind("127.0.0.1:0"));
  auto client = faio_test::take(
      co_await faio::net::TcpStream::connect(faio_test::take(listener.local_addr())));
  auto accepted = faio_test::take(co_await listener.accept());
  auto stream = std::move(accepted.first);
  std::array<char, 1> first{}, second{};

  auto timeout = stream.read(first);
  if (std::addressof(timeout.set_timeout(std::chrono::milliseconds{2})) != std::addressof(timeout))
    co_return false;
  auto expired = co_await timeout;
  if (expired || expired.error().value() != ETIMEDOUT)
    co_return false;

  faio::sync::Latch entered{1};
  auto reading = faio::spawn(pending_read(stream, first, entered));
  co_await entered.wait();
  auto collision = co_await stream.read(second).set_timeout(std::chrono::seconds{1});
  const bool exclusive = !collision && collision.error().value() == EBUSY;
  auto first_close = faio::spawn(close_stream(stream));
  auto second_close = faio::spawn(close_stream(stream));
  const auto interrupted = co_await reading;
  const auto closed_once = co_await first_close;
  const auto closed_twice = co_await second_close;
  faio_test::take(co_await client.close());
  co_return exclusive && !interrupted && interrupted.error().value() == ECANCELED && closed_once
      && closed_twice;
}

TEST(IoOptions, NamedTimeoutDirectionConflictAndCloseDrain) {
  faio::runtime::CurrentThreadRuntime runtime;
  EXPECT_TRUE(runtime.block_on(options_direction_and_close()));
}

/** @brief 空监听队列上的低层 no_wait 不等待下一条连接。 */
faio::Task<bool> accept_without_waiting() {
  auto listener = faio_test::take(faio::net::TcpListener::bind("127.0.0.1:0"));
  const auto result = co_await faio::io::accept(listener.resource(), nullptr, nullptr).no_wait();
  if (result) {
    faio_test::take(co_await faio::io::close(*result).with_context(listener.context()));
    co_return false;
  }
  co_return result.error().progress() == 0
      && (faio::net::detail::socket_would_block(result.error())
          || (result.error().domain() == faio::ErrorDomain::POSIX
              && result.error().value() == EOPNOTSUPP));
}

TEST(IoOptions, EmptyAcceptNoWaitReturnsWouldBlockOrUnsupported) {
  faio::runtime::CurrentThreadRuntime runtime;
  EXPECT_TRUE(runtime.block_on(accept_without_waiting()));
}

/** @brief 批量接纳等待首条连接，随后返回已有连接而不等待填满。 */
faio::Task<bool> accept_batch_stops_after_available_connections() {
  auto listener = faio_test::take(faio::net::TcpListener::bind("127.0.0.1:0"));
  auto accepting = faio::spawn(listener.accept_many(8));
  co_await faio::this_coro::yield();
  auto client = faio_test::take(
      co_await faio::net::TcpStream::connect(faio_test::take(listener.local_addr())));
  auto accepted = faio_test::take(co_await accepting);
  const bool one_connection = accepted.size() == 1;
  for (auto& connection : accepted)
    faio_test::take(co_await connection.first.close());
  faio_test::take(co_await client.close());
  co_return one_connection;
}

TEST(IoOptions, AcceptManyWaitsForFirstAndDoesNotWaitToFillBatch) {
  faio::runtime::CurrentThreadRuntime runtime;
  EXPECT_TRUE(runtime.block_on(accept_batch_stops_after_available_connections()));
}
}  // namespace

namespace {
faio::Task<faio::Expected<std::size_t>> send_after_receiver_can_suspend(
    faio::net::TcpStream& peer) {
  co_await faio::this_coro::yield();
  const char byte = 'r';
  co_return co_await peer.write(std::span{&byte, std::size_t{1}});
}

faio::Task<bool> retry_immediately_rejected_receive() {
  auto listener = faio_test::take(faio::net::TcpListener::bind("127.0.0.1:0"));
  auto client = faio_test::take(
      co_await faio::net::TcpStream::connect(faio_test::take(listener.local_addr())));
  auto accepted = faio_test::take(co_await listener.accept());
  auto receiver = std::move(accepted.first);
  char byte{};
  auto reading = faio::io::recv(receiver.resource(), &byte, 1);
  reading.set_timeout_at(std::chrono::steady_clock::now() - std::chrono::seconds{1});
  const auto expired = co_await reading;
  if (expired || expired.error().value() != ETIMEDOUT
      || reading.start_disposition() != faio::io::detail::StartDisposition::REJECTED)
    co_return false;
  reading.set_timeout_at(std::chrono::steady_clock::now() + std::chrono::seconds{1});
  auto sender = faio::spawn(send_after_receiver_can_suspend(client));
  const auto received = co_await reading;
  const auto sent = co_await sender;
  co_return received && *received == 1 && byte == 'r' && sent && *sent == 1;
}

TEST(IoParameterStorage, RejectedScalarReceiveCanLaterSuspendAndComplete) {
  faio::runtime::CurrentThreadRuntime runtime;
  EXPECT_TRUE(runtime.block_on(retry_immediately_rejected_receive()));
}

faio::Task<bool> completed_raw_handles_return_cleanup_budget(faio::io::IoContext context,
                                                             std::string filename) {
  using SocketAwaiter = decltype(faio::io::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
  using OpenAwaiter = decltype(faio::io::open(filename.c_str(), O_RDONLY));
  std::vector<std::unique_ptr<SocketAwaiter>> sockets;
  std::vector<std::unique_ptr<OpenAwaiter>> files;
  const auto service = faio::io::detail::context_domain(context);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
  for (unsigned iteration = 0; iteration != 16; ++iteration) {
    sockets.push_back(std::make_unique<SocketAwaiter>(
        faio::io::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP).with_context(context)));
    const auto socket = co_await *sockets.back();
    if (!socket)
      co_return false;
    faio::net::detail::OwnedNativeSocket owned_socket{*socket};
    owned_socket.reset();
    while (!service->quiescent()) {
      if (std::chrono::steady_clock::now() >= deadline)
        co_return false;
      co_await faio::this_coro::yield();
    }

    files.push_back(std::make_unique<OpenAwaiter>(
        faio::io::open(filename.c_str(), O_RDONLY).with_context(context)));
    const auto file = co_await *files.back();
    if (!file)
      co_return false;
#if defined(_WIN32)
    if (!::CloseHandle(*file))
      co_return false;
#else
    if (::close(*file))
      co_return false;
#endif
    while (!service->quiescent()) {
      if (std::chrono::steady_clock::now() >= deadline)
        co_return false;
      co_await faio::this_coro::yield();
    }
  }
  co_return sockets.size() == 16 && files.size() == 16;
}

TEST(IoParameterStorage, DeliveredRawHandlesDoNotRetainCleanupCreditsInNamedAwaiters) {
  faio_test::TemporaryDirectory directory;
  const auto filename = directory.path("exports");
  std::unique_ptr<std::FILE, decltype(&std::fclose)> created{std::fopen(filename.c_str(), "wb"),
                                                             &std::fclose};
  ASSERT_TRUE(created);
  created.reset();
  faio::io::engine_config_t config;
  config.max_resources_ = 1;
  config.max_operations_ = 1;
  faio::io::IoEngine engine{config};
  std::jthread driver{[&](std::stop_token stop) {
    while (!stop.stop_requested())
      (void)engine.driver().wait_and_drive(1);
  }};
  faio::runtime::CurrentThreadRuntime runtime;
  EXPECT_TRUE(
      runtime.block_on(completed_raw_handles_return_cleanup_budget(engine.context(), filename)));
  driver.request_stop();
  driver.join();
  engine.shutdown();
  EXPECT_TRUE(engine.driver().quiescent());
}

faio::Task<faio::Expected<void>> close_shared_resource(faio::io::detail::ResourcePtr resource,
                                                       faio::sync::Latch& entered) {
  entered.count_down();
  co_return co_await faio::io::close(std::move(resource));
}

class CleanupWorkerRelease {
 public:
  explicit CleanupWorkerRelease(std::binary_semaphore& semaphore) : semaphore_(semaphore) {}

  ~CleanupWorkerRelease() { release(); }

  void release() {
    if (!std::exchange(released_, true))
      semaphore_.release();
  }

 private:
  std::binary_semaphore& semaphore_;
  bool released_{};
};

faio::Task<bool> shared_close_waiters(faio::io::detail::ResourcePtr resource,
                                      CleanupWorkerRelease& release_cleanup,
                                      faio::io::IoEngine& engine) {
  faio::sync::Latch entered{3};
  auto first = faio::spawn(close_shared_resource(resource, entered));
  auto second = faio::spawn(close_shared_resource(resource, entered));
  auto third = faio::spawn(close_shared_resource(resource, entered));
  co_await entered.wait();
  unsigned linked{};
  {
    std::lock_guard lock(resource->mutex_);
    for (auto* waiter = resource->close_waiter_; waiter; waiter = waiter->observer_next())
      ++linked;
    if (resource->active_ || resource->active_head_)
      linked = 0;
  }
  release_cleanup.release();
  std::jthread driver{[&](std::stop_token stop) {
    while (!stop.stop_requested())
      (void)engine.driver().wait_and_drive(1);
  }};
  const auto first_result = co_await first;
  const auto second_result = co_await second;
  const auto third_result = co_await third;
  driver.request_stop();
  driver.join();
  co_return linked == 3 && first_result && second_result && third_result && resource->fd() < 0;
}

TEST(IoParameterStorage, CloseWaitersShareOnlyTheInactiveResourceLink) {
  faio::io::engine_config_t config;
  // fallback 等待真实清理队列，原生 CLOSE 则在全部等待者登记后才由驱动收割。
  config.cleanup_service_ = std::make_shared<faio::blocking::Service>(1);
  std::binary_semaphore entered{0}, released{0};
  CleanupWorkerRelease release_cleanup{released};
  ASSERT_TRUE(config.cleanup_service_->try_submit([&] {
    entered.release();
    released.acquire();
  }));
  ASSERT_TRUE(entered.try_acquire_for(std::chrono::seconds{2}));
  faio::io::IoEngine engine{config};
  auto listener = faio_test::take(faio::net::TcpListener::bind(engine.context(), "127.0.0.1:0"));
  faio::runtime::CurrentThreadRuntime runtime;
  EXPECT_TRUE(runtime.block_on(shared_close_waiters(listener.resource(), release_cleanup, engine)));
  engine.shutdown();
  EXPECT_TRUE(engine.driver().quiescent());
}

#if !defined(_WIN32)
faio::Task<bool> raw_regular_file_roundtrip(std::string filename) {
  std::unique_ptr<std::FILE, decltype(&std::fclose)> file{std::fopen(filename.c_str(), "w+b"),
                                                          &std::fclose};
  if (!file || std::fwrite("abcdefgh", 1, 8, file.get()) != 8 || std::fflush(file.get()))
    co_return false;
  const int descriptor = ::fileno(file.get());
  const auto context = faio::io::IoContext::current();
  std::array<char, 3> part{};
  auto reading = faio::io::read(descriptor, part.data(), part.size(), 2).with_context(context);
  const auto read = co_await reading;
  if (!read || *read != part.size() || std::string_view{part.data(), part.size()} != "cde")
    co_return false;
  const auto resource =
      faio::io::detail::context_domain(context)->find_registered_resource(descriptor);
  if (!resource || !resource->regular_file_ || resource->descriptor_state())
    co_return false;
  const auto written = co_await faio::io::write(resource, "XY", 2, 4);
  if (!written || *written != 2)
    co_return false;
  std::array<char, 8> complete{};
  const auto reread = co_await faio::io::read(resource, complete.data(), complete.size(), 0);
  co_return reread && *reread == complete.size()
      && std::string_view{complete.data(), complete.size()} == "abcdXYgh";
}

TEST(IoParameterStorage, RawRegularFilesKeepPositionalReadWriteWithoutDescriptorState) {
  faio_test::TemporaryDirectory directory;
  faio::runtime::CurrentThreadRuntime runtime;
  EXPECT_TRUE(runtime.block_on(raw_regular_file_roundtrip(directory.path("raw-file"))));
}
#endif

}  // namespace

namespace {
using StartDisposition = faio::io::detail::StartDisposition;

faio::Task<bool> socket_service_handoff() {
  auto listener = faio_test::take(
      faio::net::TcpListener::bind(faio_test::take(faio::net::Endpoint::parse("127.0.0.1", 0))));
  const auto rejected = faio::io::detail::SocketService::try_accept({}, nullptr, nullptr);
  if (rejected.disposition_ != StartDisposition::REJECTED || rejected.result_
      || rejected.result_.error().value() != EBADF)
    co_return false;
  const auto empty =
      faio::io::detail::SocketService::try_accept(listener.resource(), nullptr, nullptr);
  if (empty.disposition_ != StartDisposition::COMPLETED || empty.result_
      || !faio::net::detail::socket_would_block(empty.result_.error()))
    co_return false;
  msghdr invalid_message{};
  invalid_message.msg_iovlen = 1;
  const auto invalid = faio::io::detail::SocketService::try_receive_message(
      listener.resource(), &invalid_message, 0);
  if (invalid.disposition_ != StartDisposition::REJECTED || invalid.result_
      || invalid.result_.error().value() != EFAULT)
    co_return false;
  auto client = faio_test::take(
      co_await faio::net::TcpStream::connect(faio_test::take(listener.local_addr())));
  auto accepting = faio::io::detail::SocketService::accept(listener.resource(), nullptr, nullptr);
  if (accepting.start_disposition() != StartDisposition::NOT_STARTED)
    co_return false;
  accepting.set_timeout_at(std::chrono::steady_clock::now() - std::chrono::seconds{1});
  const auto expired = co_await accepting;
  if (expired || expired.error().value() != ETIMEDOUT
      || accepting.start_disposition() != StartDisposition::REJECTED)
    co_return false;
  accepting.set_timeout_at(std::chrono::steady_clock::now() + std::chrono::seconds{2});
  auto accepted = co_await accepting;
  if (!accepted || accepting.start_disposition() != StartDisposition::COMPLETED)
    co_return false;
  faio::net::detail::OwnedNativeSocket owner{*accepted};
  auto second_client = faio_test::take(
      co_await faio::net::TcpStream::connect(faio_test::take(listener.local_addr())));
  const auto repeated = co_await accepting;
  if (repeated || repeated.error().value() != EALREADY)
    co_return false;
  const auto queued =
      faio::io::detail::SocketService::try_accept(listener.resource(), nullptr, nullptr);
  if (!queued.result_)
    co_return false;
  faio::net::detail::OwnedNativeSocket second_owner{*queued.result_};
  faio_test::take(co_await second_client.close());
  faio_test::take(co_await client.close());
  faio_test::take(co_await listener.close());
  co_return true;
}

faio::Task<bool> file_service_selects_once() {
  const auto context = faio::io::IoContext::current();
  std::atomic<int> native_parameters{0}, fallback_calls{0};
  auto fallback = [&fallback_calls]() -> faio::Expected<std::int64_t> {
    ++fallback_calls;
    return 7;
  };
  auto factory = [&native_parameters](auto&) {
    ++native_parameters;
    faio::io::detail::TypedRequest<faio::io::detail::OperationKind::FSYNC> request;
    request.fd_ = INT_MAX;
    return request;
  };
  using RequestType = decltype(factory(fallback));
  auto operation = faio::fs::detail::FileRequestAwaiter<decltype(fallback), RequestType>{
      context, factory, fallback};
  if (operation.start_disposition() != StartDisposition::NOT_STARTED || fallback_calls.load())
    co_return false;
  const bool native = faio::io::supports_native(context, RequestType::kind);
  const auto constructed = native_parameters.load();
  auto result = co_await operation;
  if (native)
    co_return constructed == 1 && native_parameters == 1 && fallback_calls == 0 && !result
        && result.error().value() == EBADF;
  co_return constructed == 0 && native_parameters == 0 && fallback_calls == 1 && result
      && *result == 7;
}

faio::Task<bool> blocking_start_and_timeout() {
  const auto context = faio::io::IoContext::current();
  std::atomic<int> rejected_calls{0};
  auto rejected = faio::blocking::call_on(
      context, [&rejected_calls] { return ++rejected_calls; }, faio::blocking::ServiceRef{});
  auto result = co_await rejected;
  if (result || rejected_calls.load() || rejected.start_disposition() != StartDisposition::REJECTED)
    co_return false;
  auto service = std::make_shared<faio::blocking::Service>(1);
  const auto external =
      co_await faio::blocking::call_on(
          faio::io::IoContext{}, [] { return 17; }, faio::blocking::ServiceRef{service})
          .set_timeout(std::chrono::seconds{1});
  service->close();
  co_return external && *external == 17;
}

faio::Task<faio::Expected<std::size_t>> send_after_delay(faio::net::UdpSocket& sender,
                                                         faio::net::Endpoint address,
                                                         bool nowait) {
  if (!nowait)
    co_await faio::time::sleep(std::chrono::milliseconds{5});
  co_return co_await sender.send_to(std::span<const char>{"a", 1}, std::move(address));
}

faio::Task<bool> wait_for_datagram(faio::net::UdpSocket& receiver, char expected) {
  char observed{};
  const auto result =
      co_await receiver.peek(std::span<char>{&observed, 1}).set_timeout(std::chrono::seconds{2});
  co_return result && *result == 1 && observed == expected;
}

faio::Task<bool> datagram_service_rejection_retry(bool nowait) {
  auto receiver = faio_test::take(faio::net::UdpSocket::bind("127.0.0.1:0"));
  auto sender = faio_test::take(faio::net::UdpSocket::bind("127.0.0.1:0"));
  const auto address = faio_test::take(receiver.local_addr());
  char buffer{};
  iovec vector{&buffer, 1};
  msghdr message{};
  message.msg_iov = &vector;
  message.msg_iovlen = 1;
  if (nowait) {
    auto empty = faio::io::detail::SocketService::receive_message(
        receiver.resource(), &message, 0, faio::io::detail::WaitMode::NOWAIT);
    const auto would_block = co_await empty;
    if (would_block || !faio::net::detail::socket_would_block(would_block.error())
        || empty.start_disposition() != StartDisposition::COMPLETED)
      co_return false;
    faio_test::take(sender.try_send_to(std::span<const char>{"t", 1}, address));
    if (!(co_await wait_for_datagram(receiver, 't')))
      co_return false;
    const auto repeated = co_await empty;
    char untouched{};
    const auto queued = receiver.try_recv(std::span<char>{&untouched, 1});
    if (repeated || repeated.error().value() != EALREADY || !queued || *queued != 1
        || untouched != 't')
      co_return false;
  }
  auto operation = faio::io::detail::SocketService::receive_message(
      receiver.resource(),
      &message,
      0,
      nowait ? faio::io::detail::WaitMode::NOWAIT : faio::io::detail::WaitMode::WAIT);
  operation.set_timeout_at(std::chrono::steady_clock::now() - std::chrono::seconds{1});
  const auto expired = co_await operation;
  if (expired || expired.error().value() != ETIMEDOUT
      || operation.start_disposition() != StartDisposition::REJECTED)
    co_return false;
  operation.set_timeout_at(std::chrono::steady_clock::now() + std::chrono::seconds{2});
  auto sending = faio::spawn(send_after_delay(sender, address, nowait));
  if (nowait) {
    faio_test::take(co_await sending);
    if (!(co_await wait_for_datagram(receiver, 'a')))
      co_return false;
  }
  const auto received = co_await operation;
  if (!nowait)
    faio_test::take(co_await sending);
  if (!received || *received != 1 || buffer != 'a')
    co_return false;
  faio_test::take(sender.try_send_to(std::span<const char>{"b", 1}, address));
  if (!(co_await wait_for_datagram(receiver, 'b')))
    co_return false;
  const auto repeated = co_await operation;
  char untouched{};
  const auto queued = receiver.try_recv(std::span<char>{&untouched, 1});
  faio_test::take(co_await sender.close());
  faio_test::take(co_await receiver.close());
  co_return !repeated && repeated.error().value() == EALREADY && queued && *queued == 1
      && untouched == 'b';
}

faio::Task<bool> zero_copy_service_rejection_retry() {
  auto listener = faio_test::take(faio::net::TcpListener::bind("127.0.0.1:0"));
  auto client = faio_test::take(
      co_await faio::net::TcpStream::connect(faio_test::take(listener.local_addr())));
  auto accepted = faio_test::take(co_await listener.accept());
  auto& peer = accepted.first;
  auto writing = client.write_zc(std::span<const char>{"z", 1});
  writing.set_timeout_at(std::chrono::steady_clock::now() - std::chrono::seconds{1});
  const auto expired = co_await writing;
  if (expired || expired.error().value() != ETIMEDOUT)
    co_return false;
  writing.set_timeout_at(std::chrono::steady_clock::now() + std::chrono::seconds{2});
  const auto sent = co_await writing;
  if (!sent || *sent != 1)
    co_return false;
  char buffer{};
  const auto received = co_await peer.read(std::span<char>{&buffer, 1});
  const auto repeated = co_await writing;
  char extra{};
  const auto untouched = peer.try_read(std::span<char>{&extra, 1});
  const bool passed = received && *received == 1 && buffer == 'z' && !repeated
                      && repeated.error().value() == EALREADY && !untouched
                      && faio::net::detail::socket_would_block(untouched.error());
  faio_test::take(co_await client.close());
  faio_test::take(co_await peer.close());
  faio_test::take(co_await listener.close());
  co_return passed;
}

struct file_cancel_state_t {
  std::filesystem::path filename_;
  std::unique_ptr<std::FILE, decltype(&std::fclose)> opened_{nullptr, &std::fclose};
  std::binary_semaphore side_effect_ready_{0};
  std::binary_semaphore allow_return_{0};
  std::binary_semaphore operation_completed_{0};
  std::array<char, 4> buffer_{};
  std::atomic<bool> function_returned_{};
  bool side_effect_observed_{};
  bool completed_before_return_{};
};

template <faio::io::detail::OperationKind Kind>
class PausedFileOperation {
 public:
  file_cancel_state_t* state_;

  faio::Expected<std::int64_t> operator()() {
    faio::Expected<std::int64_t> result;
    if constexpr (Kind == faio::io::detail::OperationKind::OPEN) {
      state_->opened_.reset(std::fopen(state_->filename_.string().c_str(), "w+b"));
      if (!state_->opened_)
        result = std::unexpected{faio::make_error(errno)};
      else {
#if defined(_WIN32)
        result = ::_fileno(state_->opened_.get());
#else
        result = ::fileno(state_->opened_.get());
#endif
      }
    } else {
      static_assert(Kind == faio::io::detail::OperationKind::UNLINKAT);
      if (std::remove(state_->filename_.string().c_str()))
        result = std::unexpected{faio::make_error(errno)};
      else
        result = 0;
    }
    state_->side_effect_ready_.release();
    state_->allow_return_.acquire();
    state_->buffer_.back() = 'x';
    state_->function_returned_.store(true, std::memory_order_release);
    return result;
  }
};

template <faio::io::detail::OperationKind Kind>
faio::Task<faio::Expected<std::int64_t>> cancelled_file_service(file_cancel_state_t& state) {
  using RequestType = faio::io::detail::TypedRequest<Kind>;
  auto result = co_await faio::blocking::call(
      faio::io::IoContext::current(),
      faio::fs::detail::file_syscall<PausedFileOperation<Kind>, RequestType>{
          PausedFileOperation<Kind>{&state}});
  state.operation_completed_.release();
  co_return result;
}

template <faio::io::detail::OperationKind Kind>
void expect_cancelled_file_progress(std::size_t expected_progress) {
  faio_test::TemporaryDirectory directory;
  file_cancel_state_t state;
  state.filename_ = directory.path() / "effect";
  if constexpr (Kind == faio::io::detail::OperationKind::UNLINKAT) {
    std::unique_ptr<std::FILE, decltype(&std::fclose)> file{
        std::fopen(state.filename_.string().c_str(), "w+b"), &std::fclose};
    ASSERT_TRUE(file);
  }
  faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
  std::stop_source stop;
  std::jthread cancelling{[&] {
    state.side_effect_observed_ = state.side_effect_ready_.try_acquire_for(std::chrono::seconds{5});
    stop.request_stop();
    if (state.side_effect_observed_)
      state.completed_before_return_ =
          state.operation_completed_.try_acquire_for(std::chrono::milliseconds{50});
    state.allow_return_.release();
  }};
  const auto result = runtime.block_on(
      faio::with_stop_token(stop.get_token(), cancelled_file_service<Kind>(state)));
  cancelling.join();
  ASSERT_TRUE(state.side_effect_observed_);
  EXPECT_FALSE(state.completed_before_return_);
  EXPECT_TRUE(state.function_returned_.load(std::memory_order_acquire));
  EXPECT_EQ(state.buffer_.back(), 'x');
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().value(), ECANCELED);
  EXPECT_EQ(result.error().progress(), expected_progress);
  if constexpr (Kind == faio::io::detail::OperationKind::OPEN) {
    EXPECT_TRUE(state.opened_);
    EXPECT_TRUE(std::filesystem::exists(state.filename_));
  } else
    EXPECT_FALSE(std::filesystem::exists(state.filename_));
}

struct shared_job_state_t {
  std::binary_semaphore executing_{0}, allow_return_{0}, destroying_{0}, allow_destruction_{0};
  std::atomic<bool> destroyed_{};
};

class PausedJobCapture {
 public:
  explicit PausedJobCapture(std::shared_ptr<shared_job_state_t> state) : state_(std::move(state)) {}

  PausedJobCapture(const PausedJobCapture&) = delete;
  PausedJobCapture(PausedJobCapture&&) = default;

  ~PausedJobCapture() {
    if (state_) {
      state_->destroying_.release();
      state_->allow_destruction_.acquire();
      state_->destroyed_.store(true, std::memory_order_release);
    }
  }

  int operator()() {
    state_->executing_.release();
    state_->allow_return_.acquire();
    return 1;
  }

 private:
  std::shared_ptr<shared_job_state_t> state_;
};

faio::Task<faio::Expected<int>> paused_shared_job(faio::io::IoContext context,
                                                  std::shared_ptr<shared_job_state_t> state) {
  co_return co_await faio::blocking::call(std::move(context), PausedJobCapture{std::move(state)});
}

faio::Task<bool> named_shared_job(faio::io::IoContext context, faio::io::IoDriverRef driver) {
  auto operation = faio::blocking::call(std::move(context), [] { return 7; });
  operation.set_timeout(std::chrono::seconds{1});
  const auto result = co_await operation;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (!driver.quiescent() && std::chrono::steady_clock::now() < deadline)
    co_await faio::time::sleep(std::chrono::milliseconds{1});
  co_return result && *result == 7 && driver.quiescent();
}
}  // namespace

TEST(IoServices, SocketStartDistinguishesRejectionFromCompletedSyscall) {
  faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
  EXPECT_TRUE(runtime.block_on(socket_service_handoff()));
}

TEST(IoServices, FileProviderNeverConstructsUnselectedNativeParametersOrRetriesFallback) {
  faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
  EXPECT_TRUE(runtime.block_on(file_service_selects_once()));
}

TEST(IoServices, BlockingRejectsMissingServiceAndAcceptsExplicitExternalService) {
  faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
  EXPECT_TRUE(runtime.block_on(blocking_start_and_timeout()));
}

TEST(IoServices, NamedDatagramRetriesRejectionThenPreservesSingleConsumption) {
  faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
  EXPECT_TRUE(runtime.block_on(datagram_service_rejection_retry(false)));
}

TEST(IoServices, NowaitDatagramRetriesOnlyRejectionAndPreservesCompletedResult) {
  faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
  EXPECT_TRUE(runtime.block_on(datagram_service_rejection_retry(true)));
}

TEST(IoServices, NamedZeroCopyWriteRetriesRejectionWithoutRepeatingCompletedSend) {
  faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
  EXPECT_TRUE(runtime.block_on(zero_copy_service_rejection_retry()));
}

TEST(IoServices, RunningFallbackOpenDrainsBeforeCancellationWithZeroHandleProgress) {
  expect_cancelled_file_progress<faio::io::detail::OperationKind::OPEN>(0);
}

TEST(IoServices, RunningFallbackUnlinkDrainsBeforeCancellationWithOneRemovedEntry) {
  expect_cancelled_file_progress<faio::io::detail::OperationKind::UNLINKAT>(1);
}

TEST(IoServices, SharedServiceShutdownWaitsForRunningJobAndCaptureDestruction) {
  auto service = std::make_shared<faio::blocking::Service>(1);
  faio::io::engine_config_t config;
  config.filesystem_service_ = service;
  faio::io::IoEngine engine{config};
  auto state = std::make_shared<shared_job_state_t>();
  std::optional<faio::Expected<int>> result;
  std::jthread runner{[&] {
    faio::runtime::CurrentThreadRuntime runtime;
    result.emplace(runtime.block_on(paused_shared_job(engine.context(), state)));
  }};
  const bool executing = state->executing_.try_acquire_for(std::chrono::seconds{5});
  engine.begin_shutdown();
  const bool quiet_during_execution = engine.driver().quiescent();
  std::binary_semaphore shutdown_returned{0};
  std::jthread shutdown{[&] {
    engine.shutdown();
    shutdown_returned.release();
  }};
  const bool ended_during_execution =
      shutdown_returned.try_acquire_for(std::chrono::milliseconds{50});
  state->allow_return_.release();
  const bool destroying = state->destroying_.try_acquire_for(std::chrono::seconds{5});
  const bool quiet_during_destruction = engine.driver().quiescent();
  const bool ended_during_destruction = shutdown_returned.try_acquire();
  state->allow_destruction_.release();
  runner.join();
  shutdown.join();
  EXPECT_TRUE(executing);
  EXPECT_TRUE(destroying);
  EXPECT_FALSE(quiet_during_execution);
  EXPECT_FALSE(quiet_during_destruction);
  EXPECT_FALSE(ended_during_execution);
  EXPECT_FALSE(ended_during_destruction);
  EXPECT_TRUE(state->destroyed_.load(std::memory_order_acquire));
  ASSERT_TRUE(result);
  ASSERT_FALSE(*result);
  EXPECT_EQ(result->error().value(), ECANCELED);
  EXPECT_EQ(result->error().progress(), 1u);
  std::binary_semaphore still_open{0};
  EXPECT_TRUE(service->try_submit([&] { still_open.release(); }));
  EXPECT_TRUE(still_open.try_acquire_for(std::chrono::seconds{5}));
  service->close();
}

TEST(IoServices, CompletedNamedAwaiterRetainsNoSharedServiceExecutionTicket) {
  auto service = std::make_shared<faio::blocking::Service>(1);
  faio::io::engine_config_t config;
  config.filesystem_service_ = service;
  faio::io::IoEngine engine{config};
  faio::runtime::CurrentThreadRuntime runtime;
  EXPECT_TRUE(runtime.block_on(named_shared_job(engine.context(), engine.driver())));
  engine.shutdown();
  service->close();
}

namespace {
class CustomStream {
 public:
  unsigned read_calls_{}, write_calls_{}, member_calls_{};
  std::string written_;

  faio::Task<faio::Expected<std::size_t>> read(std::span<char> bytes) {
    ++read_calls_;
    bytes.front() = 'x';
    co_return 1;
  }

  faio::Task<faio::Expected<std::size_t>> write(std::span<const char> bytes) {
    ++write_calls_;
    written_.push_back(bytes.front());
    co_return 1;
  }

  auto read_exact(std::span<char> bytes) {
    ++member_calls_;
    return faio::io::read_exact(*this, bytes);
  }

  auto write_all(std::span<const char> bytes) {
    ++member_calls_;
    return faio::io::write_all(*this, bytes);
  }
};

template <class Reader>
faio::Task<faio::Expected<void>> pending_exact(Reader& reader,
                                               std::span<char> bytes,
                                               faio::sync::Latch& entered) {
  entered.count_down();
  const auto result = co_await faio::io::read_exact(reader, bytes);
  if (!result)
    co_return std::unexpected{result.error()};
  co_return faio::Expected<void>{};
}

template <class Reader>
faio::Task<bool> wait_first_byte_consumed(Reader& reader) {
  const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  for (;;) {
#if defined(_WIN32)
    u_long queued{};
    if (::ioctlsocket(static_cast<SOCKET>(reader.as_native_handle()), FIONREAD, &queued))
      co_return false;
#else
    int queued{};
    if (::ioctl(reader.as_native_handle(), FIONREAD, &queued))
      co_return false;
#endif
    if (!queued)
      co_return true;
    if (std::chrono::steady_clock::now() >= limit)
      co_return false;
    co_await faio::time::sleep(std::chrono::milliseconds{1});
  }
}

template <class Reader, class Writer>
faio::Task<bool> exact_direction_contract(Reader& reader, Writer& writer) {
  std::array<char, 3> bytes{};
  char collision_byte{}, next_byte{};
  faio::sync::Latch entered{1};
  std::stop_source stop;
  auto reading =
      faio::spawn(faio::with_stop_token(stop.get_token(), pending_exact(reader, bytes, entered)));
  co_await entered.wait();
  const bool consumed = co_await wait_first_byte_consumed(reader);
  const auto collision = co_await reader.read(std::span<char>{&collision_byte, 1})
                             .set_timeout(std::chrono::seconds{1});
  stop.request_stop();
  const auto cancelled = co_await reading;
  faio_test::take(co_await faio::io::write_all(writer, std::string_view{"b"}));
  const auto reused = co_await faio::io::read_exact(reader, std::span<char>{&next_byte, 1});
  co_return consumed && !collision && collision.error().value() == EBUSY && !cancelled
      && cancelled.error().value() == ECANCELED && cancelled.error().progress() == 1
      && bytes.front() == 'a' && reused && *reused == 1 && next_byte == 'b';
}

faio::Task<bool> tcp_direction_contract() {
  auto listener = faio_test::take(faio::net::TcpListener::bind("127.0.0.1:0"));
  auto client = faio_test::take(
      co_await faio::net::TcpStream::connect(faio_test::take(listener.local_addr())));
  auto accepted = faio_test::take(co_await listener.accept());
  auto& receiver = accepted.first;
  faio_test::take(co_await client.write_all(std::span<const char>{"a", 1}));
  char observed{};
  faio_test::take(
      co_await receiver.peek(std::span<char>{&observed, 1}).set_timeout(std::chrono::seconds{2}));
  const bool passed = observed == 'a' && (co_await exact_direction_contract(receiver, client));
  faio_test::take(co_await client.close());
  faio_test::take(co_await receiver.close());
  faio_test::take(co_await listener.close());
  co_return passed;
}

#if !defined(_WIN32)
faio::Task<bool> pipe_direction_contract() {
  auto pair = faio_test::take(faio::net::unix::pipe::pair());
  faio_test::take(co_await pair.first.write_all(std::span<const char>{"a", 1}));
  const bool passed = co_await exact_direction_contract(pair.second, pair.first);
  faio_test::take(co_await pair.first.close());
  faio_test::take(co_await pair.second.close());
  co_return passed;
}
#endif

faio::Task<bool> custom_and_file_contract(std::filesystem::path filename) {
  CustomStream custom;
  std::array<char, 3> bytes{};
  const auto read = co_await faio::io::read_exact(custom, bytes);
  const auto written = co_await faio::io::write_all(custom, std::string_view{"abc"});
  if (!read || *read != 3 || !written || custom.member_calls_ || custom.read_calls_ != 3
      || custom.write_calls_ != 3 || custom.written_ != "abc")
    co_return false;
  faio_test::take(co_await faio::io::read_exact(custom, std::span<char>{}));
  faio_test::take(co_await faio::io::write_all(custom, std::span<const char>{}));
  if (custom.read_calls_ != 3 || custom.write_calls_ != 3)
    co_return false;
  auto file = faio_test::take(
      co_await faio::fs::File::open(filename, faio::fs::OpenOptions{}.read().write().create_new()));
  faio_test::take(co_await faio::io::write_all(file, std::string_view{"abc"}));
  faio_test::take(co_await file.seek(0));
  const auto exact = co_await faio::io::read_exact(file, bytes);
  faio_test::take(co_await file.close());
  const auto empty_read = co_await faio::io::read_exact(file, std::span<char>{});
  const auto empty_write = co_await faio::io::write_all(file, std::span<const char>{});
  co_return exact && *exact == 3 && std::string_view{bytes.data(), bytes.size()} == "abc"
      && empty_read && *empty_read == 0 && empty_write;
}
}  // namespace

TEST(ReservedTransfer, TcpFreeAlgorithmRetainsDirectionThroughShortReadAndCancellation) {
  faio::runtime::CurrentThreadRuntime runtime;
  EXPECT_TRUE(runtime.block_on(tcp_direction_contract()));
}

#if !defined(_WIN32)
TEST(ReservedTransfer, PipeFreeAlgorithmRetainsDirectionThroughShortReadAndCancellation) {
  faio::runtime::CurrentThreadRuntime runtime;
  EXPECT_TRUE(runtime.block_on(pipe_direction_contract()));
}
#endif

TEST(ReservedTransfer, CustomMembersDoNotRecurseAndEmptyClosedFilesRemainNoOps) {
  faio_test::TemporaryDirectory directory;
  faio::runtime::CurrentThreadRuntime runtime;
  EXPECT_TRUE(runtime.block_on(custom_and_file_contract(directory.path() / "file")));
}

namespace {
using faio::io::detail::ResourcePtr;

TEST(IoLifecycle, GenerationExhaustionNeverWrapsIntoAReusableIdentity) {
  using faio::io::detail::next_operation_generation;
  constexpr auto exhausted = std::numeric_limits<std::uint32_t>::max();
  static_assert(!next_operation_generation(exhausted));
  const auto initial = next_operation_generation(0);
  ASSERT_TRUE(initial);
  EXPECT_EQ(*initial, 1u);
  const auto last = next_operation_generation(exhausted - 1);
  ASSERT_TRUE(last);
  EXPECT_EQ(*last, exhausted);
  EXPECT_FALSE(next_operation_generation(*last));
}

class EngineDriver {
 public:
  explicit EngineDriver(faio::io::IoEngine& engine)
      : engine_(engine), worker_([&engine](std::stop_token stop) {
          while (!stop.stop_requested())
            (void)engine.driver().wait_and_drive(1);
        }) {}

  ~EngineDriver() {
    worker_.request_stop();
    engine_.driver().wake();
  }

 private:
  faio::io::IoEngine& engine_;
  std::jthread worker_;
};

class SemaphoreRelease {
 public:
  explicit SemaphoreRelease(std::binary_semaphore& semaphore) : semaphore_(semaphore) {}

  ~SemaphoreRelease() { release(); }

  void release() {
    if (!released_) {
      released_ = true;
      semaphore_.release();
    }
  }

 private:
  std::binary_semaphore& semaphore_;
  bool released_{};
};

TEST(IoLifecycle, RetiredIdentityRejectsPinsAndRetainsCapacityUntilDeliveryReturns) {
  using RequestType = faio::io::detail::TypedRequest<faio::io::detail::OperationKind::READY>;
  faio::io::detail::OperationRegistry registry{1};
  std::atomic<bool> stopped{};
  RequestType first_request, second_request;
  faio::io::detail::CompletionTicket<faio::io::Readiness> first_result, second_result;
  faio::io::detail::BusinessSubmission<RequestType::kind> first_submission, second_submission;
  faio::io::detail::TypedOperation<RequestType> first{
      first_request, first_result, first_submission};
  faio::io::detail::TypedOperation<RequestType> second{
      second_request, second_result, second_submission};
  int error{};
  const auto old_token = registry.insert(first, stopped, false, error);
  ASSERT_NE(old_token.value_, 0u);
  auto* borrower = registry.pin(old_token);
  ASSERT_EQ(borrower, &first);
  EXPECT_EQ(first.lifetime_.borrowers_.load(std::memory_order_acquire), 2u);
  registry.retire(first);
  EXPECT_EQ(registry.pin(old_token), nullptr);
  std::array<faio::io::operation_token_t, 1> snapshot{};
  EXPECT_EQ(registry.snapshot(0, snapshot), 0u);
  EXPECT_EQ(registry.active(), 1u);
  EXPECT_EQ(registry.insert(second, stopped, false, error).value_, 0u);
  EXPECT_EQ(error, EAGAIN);
  EXPECT_EQ(borrower->lifetime_.borrowers_.fetch_sub(1, std::memory_order_acq_rel), 2u);
  EXPECT_EQ(first.lifetime_.borrowers_.fetch_sub(1, std::memory_order_acq_rel), 1u);
  registry.release(old_token);
  EXPECT_TRUE(registry.empty());

  const auto current_token = registry.insert(second, stopped, false, error);
  ASSERT_NE(current_token.value_, 0u);
  EXPECT_NE(current_token, old_token);
  EXPECT_EQ(registry.pin(old_token), nullptr);
  registry.retire(second);
  EXPECT_EQ(second.lifetime_.borrowers_.fetch_sub(1, std::memory_order_acq_rel), 1u);
  registry.release(current_token);
  stopped.store(true, std::memory_order_release);
  EXPECT_EQ(registry.insert(first, stopped, false, error).value_, 0u);
  EXPECT_EQ(error, ECANCELED);
  EXPECT_TRUE(registry.empty());
}

struct delivery_observation_t {
  std::atomic<unsigned> completions_{};
  std::atomic<int> error_{};
  std::binary_semaphore completed_{0};
};

class OwnedReadyOperation;

class DestroyingConsumer {
 public:
  DestroyingConsumer(std::unique_ptr<OwnedReadyOperation>& owner,
                     delivery_observation_t& observation)
      : owner_(owner), observation_(observation) {}

  void complete(faio::Expected<faio::io::Readiness> result);

 private:
  std::unique_ptr<OwnedReadyOperation>& owner_;
  delivery_observation_t& observation_;
};

class OwnedReadyOperation {
 public:
  using RequestType = faio::io::detail::TypedRequest<faio::io::detail::OperationKind::READY>;

  OwnedReadyOperation(ResourcePtr resource,
                      std::unique_ptr<OwnedReadyOperation>& owner,
                      delivery_observation_t& observation)
      : consumer_(owner, observation),
        completion_(consumer_),
        operation_(request_, completion_, submission_) {
    operation_.resource_ = std::move(resource);
    request_.argument_ = static_cast<int>(faio::io::Interest::READABLE);
  }

  RequestType request_;
  DestroyingConsumer consumer_;
  faio::io::detail::CompletionReceiver<DestroyingConsumer, faio::io::Readiness> completion_;
  faio::io::detail::BusinessSubmission<RequestType::kind> submission_;
  faio::io::detail::TypedOperation<RequestType> operation_;
};

void DestroyingConsumer::complete(faio::Expected<faio::io::Readiness> result) {
  auto* owner = &owner_;
  auto* observation = &observation_;
  observation->error_.store(result ? 0 : result.error().value(), std::memory_order_relaxed);
  observation->completions_.fetch_add(1, std::memory_order_release);
  owner->reset();
  observation->completed_.release();
}

TEST(IoLifecycle, CompletionMayDestroyOperationReceiverAndCallbackImmediately) {
  faio::io::IoEngine engine;
  auto listener = faio_test::take(faio::net::TcpListener::bind(engine.context(), "127.0.0.1:0"));
  auto service = faio::io::detail::context_domain(engine.context());
  delivery_observation_t observation;
  std::unique_ptr<OwnedReadyOperation> owner;
  owner = std::make_unique<OwnedReadyOperation>(listener.resource(), owner, observation);
  owner->operation_.lifetime_.initiating_.store(true, std::memory_order_relaxed);
  int error{};
  const auto token = service->prepare_submit(
      owner->request_, owner->operation_, owner->completion_.target(), error);
  ASSERT_NE(token.value_, 0u);
  service->request_cancel(token);
  for (unsigned attempt = 0; attempt != 256 && !owner->operation_.terminal(); ++attempt)
    (void)engine.driver().wait_and_drive(1);
  const bool terminal_before_release = owner->operation_.terminal();
  EXPECT_EQ(observation.completions_.load(std::memory_order_acquire), 0u);
  service->release_initiating(owner->operation_);
  for (unsigned attempt = 0; attempt != 256 && owner; ++attempt)
    (void)engine.driver().wait_and_drive(1);
  if (owner)
    engine.shutdown();
  EXPECT_TRUE(terminal_before_release);
  EXPECT_FALSE(owner);
  EXPECT_EQ(observation.completions_.load(std::memory_order_acquire), 1u);
  EXPECT_EQ(observation.error_.load(std::memory_order_relaxed), ECANCELED);
  service->request_cancel(token);
  EXPECT_EQ(observation.completions_.load(std::memory_order_acquire), 1u);
}

TEST(IoLifecycle, DriverRacingInitiatingReleaseMayDestroyNodeImmediately) {
  faio::io::IoEngine engine;
  auto listener = faio_test::take(faio::net::TcpListener::bind(engine.context(), "127.0.0.1:0"));
  auto service = faio::io::detail::context_domain(engine.context());
  EngineDriver driver{engine};
  for (unsigned iteration = 0; iteration != 64; ++iteration) {
    delivery_observation_t observation;
    std::unique_ptr<OwnedReadyOperation> owner;
    owner = std::make_unique<OwnedReadyOperation>(listener.resource(), owner, observation);
    auto* operation = &owner->operation_;
    operation->lifetime_.initiating_.store(true, std::memory_order_relaxed);
    int error{};
    const auto token =
        service->prepare_submit(owner->request_, *operation, owner->completion_.target(), error);
    ASSERT_NE(token.value_, 0u);
    service->request_cancel(token);
    service->release_initiating(*operation);
    const bool completed = observation.completed_.try_acquire_for(std::chrono::seconds{2});
    if (!completed)
      engine.shutdown();
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    while (!engine.driver().quiescent() && std::chrono::steady_clock::now() < until)
      std::this_thread::yield();
    ASSERT_TRUE(completed);
    ASSERT_TRUE(engine.driver().quiescent());
    EXPECT_FALSE(owner);
    EXPECT_EQ(observation.completions_.load(std::memory_order_acquire), 1u);
    EXPECT_EQ(observation.error_.load(std::memory_order_relaxed), ECANCELED);
  }
}

faio::Task<faio::Expected<faio::io::Readiness>> wait_readable(ResourcePtr resource,
                                                              faio::sync::Latch& entered) {
  entered.count_down();
  co_return co_await faio::io::ready(std::move(resource), faio::io::Interest::READABLE);
}

faio::Task<bool> expired_when_full(ResourcePtr resource) {
  std::stop_source stop;
  faio::sync::Latch entered{1};
  auto waiting =
      faio::spawn(faio::with_stop_token(stop.get_token(), wait_readable(resource, entered)));
  co_await entered.wait();
  auto expired = faio::io::ready(resource, faio::io::Interest::READABLE);
  expired.set_timeout_at(std::chrono::steady_clock::now() - std::chrono::seconds{1});
  const auto result = co_await expired;
  stop.request_stop();
  const auto cancelled = co_await waiting;
  co_return !result && result.error().value() == ETIMEDOUT && !cancelled
      && cancelled.error().value() == ECANCELED;
}

TEST(IoLifecycle, ExpiredDeadlinePrecedesRegistryExhaustion) {
  faio::io::engine_config_t config;
  config.max_operations_ = 1;
  faio::io::IoEngine engine{config};
  auto listener = faio_test::take(faio::net::TcpListener::bind(engine.context(), "127.0.0.1:0"));
  EngineDriver driver{engine};
  faio::runtime::CurrentThreadRuntime runtime;
  EXPECT_TRUE(runtime.block_on(expired_when_full(listener.resource())));
}

faio::Task<std::pair<faio::net::TcpStream, faio::net::TcpStream>> connected_streams() {
  auto listener = faio_test::take(faio::net::TcpListener::bind("127.0.0.1:0"));
  auto client = faio_test::take(
      co_await faio::net::TcpStream::connect(faio_test::take(listener.local_addr())));
  auto accepted = faio_test::take(co_await listener.accept());
  co_return std::pair{std::move(client), std::move(accepted.first)};
}

faio::Task<faio::Expected<std::size_t>> counted_read(faio::net::TcpStream& stream,
                                                     std::span<char> bytes,
                                                     faio::sync::Latch& entered,
                                                     unsigned& completions) {
  entered.count_down();
  auto result = co_await stream.read(bytes);
  ++completions;
  co_return result;
}

faio::Task<bool> concurrent_stop_and_direction() {
  auto [client, server] = co_await connected_streams();
  std::array<char, 1> first{}, collision_buffer{}, reused{};
  unsigned completions{};
  std::stop_source stop;
  faio::sync::Latch entered{1};
  auto reading = faio::spawn(
      faio::with_stop_token(stop.get_token(), counted_read(server, first, entered, completions)));
  co_await entered.wait();
  const auto collision = co_await server.read(collision_buffer);

  constexpr unsigned stoppers = 4;
  std::barrier start{stoppers + 1};
  std::vector<std::jthread> threads;
  for (unsigned index = 0; index != stoppers; ++index)
    threads.emplace_back([&] {
      start.arrive_and_wait();
      for (unsigned attempt = 0; attempt != 32; ++attempt)
        stop.request_stop();
    });
  start.arrive_and_wait();
  threads.clear();
  const auto cancelled = co_await reading;
  faio_test::take(co_await client.write_all(std::string_view{"x"}));
  const auto next = co_await server.read(reused);
  faio_test::take(co_await client.close());
  faio_test::take(co_await server.close());
  co_return !collision && collision.error().value() == EBUSY && !cancelled
      && cancelled.error().value() == ECANCELED && completions == 1 && next && *next == 1
      && reused.front() == 'x';
}

TEST(IoLifecycle, ConcurrentStopCompletesOnceAndReleasesDirection) {
  faio::runtime::CurrentThreadRuntime runtime;
  EXPECT_TRUE(runtime.block_on(concurrent_stop_and_direction()));
}

faio::Task<bool> observers_and_partial_read() {
  auto [client, server] = co_await connected_streams();
  faio::sync::Latch entered{3};
  std::array<char, 1> first{}, second{};
  unsigned completions{};
  auto first_observer = faio::spawn(wait_readable(server.resource(), entered));
  auto second_observer = faio::spawn(wait_readable(server.resource(), entered));
  auto reading = faio::spawn(counted_read(server, first, entered, completions));
  co_await entered.wait();
  faio_test::take(co_await client.write_all(std::string_view{"ab"}));
  const auto read = co_await reading;
  const auto first_ready = co_await first_observer;
  const auto second_ready = co_await second_observer;
  const auto remainder = co_await server.read(second);
  faio_test::take(co_await client.close());
  faio_test::take(co_await server.close());
  co_return read && *read == 1 && remainder && *remainder == 1 && first.front() == 'a'
      && second.front() == 'b' && completions == 1 && first_ready && second_ready
      && first_ready->is_readable() && second_ready->is_readable();
}

TEST(IoLifecycle, ObserversDoNotConsumeDirectionOrStrandUnreadBytes) {
  faio::runtime::CurrentThreadRuntime runtime;
  EXPECT_TRUE(runtime.block_on(observers_and_partial_read()));
}

struct fallback_state_t {
  std::filesystem::path path_;
  std::binary_semaphore entered_{0}, released_{0};
  std::atomic<unsigned> writes_{};
};

faio::Task<faio::Expected<std::int64_t>> gated_file_write(
    faio::io::IoContext context,
    const std::shared_ptr<fallback_state_t>& state,
    faio::sync::Latch* queued = nullptr) {
  const std::string payload{"borrowed payload"};
  auto write = [state, bytes = std::span<const char>{payload}]() -> faio::Expected<std::int64_t> {
    state->entered_.release();
    state->released_.acquire();
    std::ofstream output{state->path_, std::ios::binary};
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!output)
      return std::unexpected{faio::make_error(EIO)};
    state->writes_.fetch_add(1, std::memory_order_relaxed);
    return static_cast<std::int64_t>(bytes.size());
  };
  if (queued)
    queued->count_down();
  co_return co_await faio::blocking::call(std::move(context), std::move(write));
}

TEST(IoLifecycle, RunningFallbackRetainsBufferUntilReturnDuringStopAndShutdown) {
  faio_test::TemporaryDirectory directory;
  faio::io::IoEngine engine;
  auto state = std::make_shared<fallback_state_t>();
  state->path_ = directory.path() / "running";
  std::stop_source stop;
  std::atomic<bool> completed{}, shutdown_returned{};
  std::optional<faio::Expected<std::int64_t>> result;
  std::jthread runner([&] {
    faio::runtime::CurrentThreadRuntime runtime;
    result.emplace(runtime.block_on(
        faio::with_stop_token(stop.get_token(), gated_file_write(engine.context(), state))));
    completed.store(true, std::memory_order_release);
  });
  SemaphoreRelease release{state->released_};
  ASSERT_TRUE(state->entered_.try_acquire_for(std::chrono::seconds{2}));
  stop.request_stop();
  engine.begin_shutdown();
  EXPECT_FALSE(completed.load(std::memory_order_acquire));
  std::jthread shutdown([&] {
    engine.shutdown();
    shutdown_returned.store(true, std::memory_order_release);
  });
  EXPECT_FALSE(shutdown_returned.load(std::memory_order_acquire));
  release.release();
  runner.join();
  shutdown.join();
  ASSERT_TRUE(result.has_value());
  ASSERT_FALSE(*result);
  EXPECT_EQ(result->error().value(), ECANCELED);
  EXPECT_EQ(result->error().progress(), std::string_view{"borrowed payload"}.size());
  EXPECT_EQ(state->writes_.load(std::memory_order_relaxed), 1u);
  EXPECT_EQ(faio_test::read_file(state->path_), "borrowed payload");
  EXPECT_TRUE(shutdown_returned.load(std::memory_order_acquire));
}

faio::Task<bool> cancel_queued_write(faio::io::IoContext context,
                                     const std::shared_ptr<fallback_state_t>& state,
                                     SemaphoreRelease& release_worker) {
  std::stop_source stop;
  faio::sync::Latch queued{1};
  auto writing = faio::spawn(faio::with_stop_token(
      stop.get_token(), gated_file_write(std::move(context), state, &queued)));
  co_await queued.wait();
  stop.request_stop();
  release_worker.release();
  const auto result = co_await writing;
  co_return !result && result.error().value() == ECANCELED
      && state->writes_.load(std::memory_order_relaxed) == 0;
}

TEST(IoLifecycle, QueuedFallbackCancellationProducesNoFileSideEffect) {
  faio_test::TemporaryDirectory directory;
  faio::io::engine_config_t config;
  config.filesystem_threads_ = 1;
  faio::io::IoEngine engine{config};
  auto state = std::make_shared<fallback_state_t>();
  state->path_ = directory.path() / "queued";
  state->released_.release();
  std::binary_semaphore entered{0}, released{0};
  const auto submitted = engine.context().blocking().try_submit([&] {
    entered.release();
    released.acquire();
  });
  SemaphoreRelease release_worker{released};
  ASSERT_TRUE(submitted);
  ASSERT_TRUE(entered.try_acquire_for(std::chrono::seconds{2}));
  faio::runtime::CurrentThreadRuntime runtime;
  EXPECT_TRUE(runtime.block_on(cancel_queued_write(engine.context(), state, release_worker)));
  EXPECT_FALSE(std::filesystem::exists(state->path_));
}

#if defined(__linux__) && defined(FAIO_HAS_IO_URING) && FAIO_HAS_IO_URING
class PosixDescriptor {
 public:
  explicit PosixDescriptor(int descriptor) : descriptor_(descriptor) {}

  ~PosixDescriptor() {
    if (descriptor_ >= 0)
      ::close(descriptor_);
  }

  int get() const noexcept { return descriptor_; }

 private:
  int descriptor_;
};

class UringDrain {
 public:
  UringDrain(faio::io::detail::UringBackend& backend,
             faio::io::detail::backend_operation_t operation)
      : backend_(backend), operation_(operation) {}

  ~UringDrain() {
    backend_.request_cancel(operation_);
    std::array<faio::io::detail::backend_event_t, 4> events{};
    while (!backend_.quiescent())
      if (backend_.poll(events, 10) < 0)
        std::terminate();
  }

 private:
  faio::io::detail::UringBackend& backend_;
  faio::io::detail::backend_operation_t operation_;
};

TEST(IoLifecycle, UringCancelAckAndOriginalResultJointlyRetainCredit) {
  using namespace faio::io::detail;
  std::unique_ptr<UringBackend> backend;
  try {
    backend = std::make_unique<UringBackend>(32);
  } catch (const std::system_error& error) {
    GTEST_SKIP() << error.what();
  }
  backend->configure_operation_limit(1);
  if (!backend->supports(static_cast<std::uint32_t>(OperationKind::READ)))
    GTEST_SKIP() << "kernel has no IORING_OP_READ";
  int descriptors[2];
  ASSERT_EQ(::pipe2(descriptors, O_CLOEXEC), 0);
  PosixDescriptor input{descriptors[0]}, output{descriptors[1]};
  PosixDescriptor zero{::open("/dev/zero", O_RDONLY | O_CLOEXEC)};
  ASSERT_GE(zero.get(), 0);
  std::array<char, 1> bytes{};
  TypedRequest<OperationKind::READ> reading, next;
  reading.fd_ = input.get();
  reading.buffer_ = bytes.data();
  reading.length_ = bytes.size();
  next.fd_ = zero.get();
  next.buffer_ = bytes.data();
  next.length_ = bytes.size();
  std::uint64_t original_key{}, next_key{};
  backend_operation_t original{101, &reading, &original_key};
  UringDrain drain{*backend, original};
  ASSERT_EQ(backend->try_submit(original).status_, BackendSubmitStatus::ACCEPTED);
  ASSERT_EQ(backend->flush().error_, 0);
  backend->request_cancel(original);
  ASSERT_EQ(backend->flush().error_, 0);
  unsigned results{}, acknowledgements{};
  std::string event_order;
  std::array<backend_event_t, 1> events{};
  for (unsigned attempt = 0; attempt != 256 && !(results && acknowledgements); ++attempt) {
    const int count = backend->poll(events, 10);
    ASSERT_GE(count, 0);
    if (!count)
      continue;
    const auto event = events.front();
    EXPECT_EQ(event.key_, 101u);
    if (event.kind_ == BackendEventKind::RESULT) {
      event_order += "RESULT;";
      ++results;
      EXPECT_EQ(event.result_, -ECANCELED);
    } else if (event.kind_ == BackendEventKind::CANCEL_ACK) {
      event_order += "ACK;";
      ++acknowledgements;
    } else
      ADD_FAILURE() << "unexpected event " << static_cast<unsigned>(event.kind_);
    if (!(results && acknowledgements))
      EXPECT_EQ(backend->try_submit({202, &next, &next_key}).status_,
                BackendSubmitStatus::WOULD_QUEUE);
  }
  EXPECT_EQ(results, 1u);
  EXPECT_EQ(acknowledgements, 1u);
  RecordProperty("event_order", event_order);
  EXPECT_TRUE(backend->quiescent());
  ASSERT_EQ(backend->try_submit({202, &next, &next_key}).status_, BackendSubmitStatus::ACCEPTED);
  int count{};
  for (unsigned attempt = 0; attempt != 256 && !count; ++attempt)
    count = backend->poll(events, 10);
  ASSERT_EQ(count, 1);
  EXPECT_EQ(events.front().key_, 202u);
  EXPECT_EQ(events.front().kind_, BackendEventKind::RESULT);
  EXPECT_EQ(events.front().result_, 1);
}

TEST(IoLifecycle, UringZeroCopyResultThenCancelWaitsForNotificationAndAck) {
  using namespace faio::io::detail;
  std::unique_ptr<UringBackend> backend;
  try {
    backend = std::make_unique<UringBackend>(32);
  } catch (const std::system_error& error) {
    GTEST_SKIP() << error.what();
  }
  backend->configure_operation_limit(1);
  if (!backend->supports(static_cast<std::uint32_t>(OperationKind::SEND_ZC)))
    GTEST_SKIP() << "kernel has no IORING_OP_SEND_ZC";
  PosixDescriptor listener{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP)};
  ASSERT_GE(listener.get(), 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(::bind(listener.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
  ASSERT_EQ(::listen(listener.get(), 1), 0);
  socklen_t length = sizeof(address);
  ASSERT_EQ(::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&address), &length), 0);
  PosixDescriptor client{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP)};
  ASSERT_GE(client.get(), 0);
  ASSERT_EQ(::connect(client.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
  PosixDescriptor peer{::accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC)};
  ASSERT_GE(peer.get(), 0);
  std::vector<char> bytes(64 * 1024, 'z');
  TypedRequest<OperationKind::SEND_ZC> sending;
  sending.fd_ = client.get();
  sending.const_buffer_ = bytes.data();
  sending.length_ = bytes.size();
  std::uint64_t key{};
  backend_operation_t original{303, &sending, &key};
  UringDrain drain{*backend, original};
  ASSERT_EQ(backend->try_submit(original).status_, BackendSubmitStatus::ACCEPTED);
  std::array<backend_event_t, 1> events{};
  int count{};
  for (unsigned attempt = 0; attempt != 256 && !count; ++attempt)
    count = backend->poll(events, 10);
  ASSERT_EQ(count, 1);
  ASSERT_EQ(events.front().kind_, BackendEventKind::RESULT);
  ASSERT_EQ(events.front().key_, 303u);
  if (events.front().result_ == -EOPNOTSUPP)
    GTEST_SKIP() << "kernel rejects SEND_ZC for loopback TCP";
  ASSERT_GT(events.front().result_, 0);
  ASSERT_NE(events.front().flags_ & 1u, 0u);
  const auto transferred = events.front().result_;
  backend->request_cancel(original);
  backend->request_cancel(original);
  unsigned notifications{}, acknowledgements{}, extra_results{};
  std::string event_order{"RESULT;"};
  for (unsigned attempt = 0; attempt != 256 && !(notifications && acknowledgements); ++attempt) {
    const int available = backend->poll(events, 10);
    ASSERT_GE(available, 0);
    if (!available)
      continue;
    EXPECT_EQ(events.front().key_, 303u);
    if (events.front().kind_ == BackendEventKind::BUFFER_RELEASE) {
      event_order += "NOTIF;";
      ++notifications;
    } else if (events.front().kind_ == BackendEventKind::CANCEL_ACK) {
      event_order += "ACK;";
      ++acknowledgements;
    } else if (events.front().kind_ == BackendEventKind::RESULT) {
      event_order += "RESULT;";
      ++extra_results;
    } else
      ADD_FAILURE() << "unexpected event " << static_cast<unsigned>(events.front().kind_);
    if (!(notifications && acknowledgements))
      EXPECT_FALSE(backend->quiescent());
  }
  EXPECT_EQ(notifications, 1u);
  EXPECT_EQ(acknowledgements, 1u);
  EXPECT_EQ(extra_results, 0u);
  RecordProperty("event_order", event_order);
  EXPECT_EQ(backend->statistics().buffer_notifications_, 1u);
  EXPECT_TRUE(backend->quiescent());
  std::array<char, 1> received{};
  EXPECT_EQ(::recv(peer.get(), received.data(), received.size(), MSG_DONTWAIT), 1);
  EXPECT_EQ(received.front(), 'z');
  EXPECT_GT(transferred, 0);
}
#endif

TEST(IoLifecycle, FirstBindingRacingShutdownKeepsTheRegistrationInTheDrain) {
  for (unsigned iteration = 0; iteration != 32; ++iteration) {
    faio::io::IoEngine engine;
    auto service = faio::io::detail::context_domain(engine.context());
    auto listener =
        faio_test::take(faio::net::TcpListener::bind(faio::io::IoContext{}, "127.0.0.1:0"));
    const auto resource = listener.resource();
    ASSERT_FALSE(resource->owner_);
    std::array<std::atomic<int>, 2> errors{};
    std::barrier start{3};
    auto bind = [&](std::size_t index) {
      start.arrive_and_wait();
      try {
        service->bind(resource);
      } catch (const std::system_error& error) {
        errors[index].store(error.code().value(), std::memory_order_relaxed);
      } catch (...) {
        errors[index].store(EIO, std::memory_order_relaxed);
      }
    };
    std::jthread first{bind, 0};
    std::jthread second{bind, 1};
    start.arrive_and_wait();
    engine.shutdown();
    first.join();
    second.join();
    EXPECT_TRUE(engine.driver().quiescent());
    for (const auto& error : errors)
      EXPECT_TRUE(error.load(std::memory_order_relaxed) == 0
                  || error.load(std::memory_order_relaxed) == ECANCELED);
    if (resource->owner_) {
      EXPECT_EQ(resource->owner_.get(), service.get());
      EXPECT_EQ(resource->fd(), -1);
    } else {
      EXPECT_GE(resource->fd(), 0);
    }
  }
}

TEST(IoLifecycle, DetachedResourceReturnsQuotaWithoutErasingAReusedDescriptorIndex) {
  faio::io::engine_config_t config;
  config.max_resources_ = 1;
  faio::io::IoEngine engine{config};
  auto service = faio::io::detail::context_domain(engine.context());
  std::optional<faio::net::TcpListener> first;
  first.emplace(faio_test::take(faio::net::TcpListener::bind(engine.context(), "127.0.0.1:0")));
  auto previous = first->resource();
  const auto previous_id = previous->id_;
  faio::net::detail::OwnedNativeSocket detached{faio_test::take(service->detach(*previous))};
  detached.reset();
  auto second = faio_test::take(faio::net::TcpListener::bind(engine.context(), "127.0.0.1:0"));
  EXPECT_NE(second.resource()->id_, previous_id);
  first.reset();
  previous.reset();
  const auto indexed = service->find_registered_resource(second.fd());
  ASSERT_TRUE(indexed);
  EXPECT_EQ(indexed, second.resource());
  engine.shutdown();
  EXPECT_TRUE(engine.driver().quiescent());
}

TEST(IoLifecycle, ExportedWrappersDoNotRetainUnusedCloseCredits) {
  faio::io::engine_config_t config;
  config.max_resources_ = 1;
  config.max_operations_ = 1;
  faio::io::IoEngine engine{config};
  auto service = faio::io::detail::context_domain(engine.context());
  std::vector<faio::net::TcpListener> exported;
  for (unsigned iteration = 0; iteration != 16; ++iteration) {
    auto listener = faio_test::take(faio::net::TcpListener::bind(engine.context(), "127.0.0.1:0"));
    faio::net::detail::OwnedNativeSocket native{
        faio_test::take(service->detach(*listener.resource()))};
    native.reset();
    exported.push_back(std::move(listener));
  }
  EXPECT_EQ(exported.size(), 16u);
  engine.shutdown();
  EXPECT_TRUE(engine.driver().quiescent());
}

TEST(IoLifecycle, LastWrapperRacingFirstBindingStillRequestsClose) {
  faio::io::IoEngine engine;
  auto service = faio::io::detail::context_domain(engine.context());
  for (unsigned iteration = 0; iteration != 64; ++iteration) {
    std::optional<faio::net::TcpListener> listener;
    listener.emplace(
        faio_test::take(faio::net::TcpListener::bind(faio::io::IoContext{}, "127.0.0.1:0")));
    auto resource = listener->resource();
    std::barrier start{2};
    std::atomic<int> error{};
    std::jthread binding{[&] {
      start.arrive_and_wait();
      try {
        service->bind(resource);
      } catch (const std::system_error& failure) {
        error.store(failure.code().value(), std::memory_order_relaxed);
      } catch (...) {
        error.store(EIO, std::memory_order_relaxed);
      }
    }};
    start.arrive_and_wait();
    listener.reset();
    binding.join();
    EXPECT_TRUE(error.load(std::memory_order_relaxed) == 0
                || error.load(std::memory_order_relaxed) == EBADF);
    for (unsigned attempt = 0; attempt != 256 && !engine.driver().quiescent(); ++attempt)
      (void)engine.driver().wait_and_drive(1);
    ASSERT_TRUE(engine.driver().quiescent());
    if (resource->owner_)
      EXPECT_EQ(resource->fd(), -1);
  }
}
}  // namespace

namespace {
using faio::io::detail::UringCompletionEvent;
using faio::io::detail::UringCompletionState;

TEST(NativeExecutionStorage, CancelAckBeforeOriginalResultDoesNotReleasePayload) {
  UringCompletionState state;
  ASSERT_TRUE(state.request_cancel());
  EXPECT_FALSE(state.request_cancel());
  ASSERT_TRUE(state.cancel_submitted());
  ASSERT_TRUE(state.acknowledge_cancel());
  EXPECT_FALSE(state.payload_released());
  EXPECT_FALSE(state.can_retire());
  EXPECT_EQ(state.receive_result(false), UringCompletionEvent::RESULT);
  EXPECT_TRUE(state.payload_released());
  EXPECT_TRUE(state.can_retire());
  EXPECT_FALSE(state.acknowledge_cancel());
  EXPECT_EQ(state.receive_result(false), UringCompletionEvent::NONE);
  EXPECT_EQ(state.receive_notification(), UringCompletionEvent::NONE);
}

TEST(NativeExecutionStorage, OriginalResultBeforeCancelAckRetainsControlCredit) {
  UringCompletionState state;
  ASSERT_TRUE(state.request_cancel());
  ASSERT_TRUE(state.cancel_submitted());
  EXPECT_EQ(state.receive_result(false), UringCompletionEvent::RESULT);
  EXPECT_TRUE(state.payload_released());
  EXPECT_FALSE(state.can_retire());
  EXPECT_FALSE(state.request_cancel());
  EXPECT_EQ(state.receive_result(false), UringCompletionEvent::NONE);
  EXPECT_EQ(state.receive_notification(), UringCompletionEvent::NONE);
  EXPECT_FALSE(state.can_retire());
  ASSERT_TRUE(state.acknowledge_cancel());
  EXPECT_TRUE(state.can_retire());
}

TEST(NativeExecutionStorage, QueuedCancelRetiresOnlyAfterPendingResponsibilityIsRemoved) {
  UringCompletionState state;
  ASSERT_TRUE(state.request_cancel());
  EXPECT_FALSE(state.cancel_not_submitted());
  EXPECT_EQ(state.receive_result(false), UringCompletionEvent::RESULT);
  EXPECT_TRUE(state.payload_released());
  EXPECT_FALSE(state.can_retire());
  EXPECT_FALSE(state.cancel_submitted());
  ASSERT_TRUE(state.cancel_not_submitted());
  EXPECT_TRUE(state.can_retire());
  EXPECT_FALSE(state.acknowledge_cancel());
  EXPECT_FALSE(state.cancel_not_submitted());
}

TEST(NativeExecutionStorage, ZeroCopyResultThenCancelAckStillWaitsForNotification) {
  UringCompletionState state;
  EXPECT_EQ(state.receive_result(true), UringCompletionEvent::RESULT);
  EXPECT_FALSE(state.payload_released());
  ASSERT_TRUE(state.request_cancel());
  ASSERT_TRUE(state.cancel_submitted());
  ASSERT_TRUE(state.acknowledge_cancel());
  EXPECT_FALSE(state.payload_released());
  EXPECT_FALSE(state.can_retire());
  EXPECT_EQ(state.receive_result(true), UringCompletionEvent::NONE);
  EXPECT_EQ(state.receive_notification(), UringCompletionEvent::BUFFER_RELEASE);
  EXPECT_TRUE(state.payload_released());
  EXPECT_TRUE(state.can_retire());
  EXPECT_EQ(state.receive_notification(), UringCompletionEvent::NONE);
  EXPECT_EQ(state.receive_result(false), UringCompletionEvent::NONE);
  EXPECT_FALSE(state.acknowledge_cancel());
}

TEST(NativeExecutionStorage, ZeroCopyNotificationBeforeCancelAckRetainsControlCredit) {
  UringCompletionState state;
  EXPECT_EQ(state.receive_result(true), UringCompletionEvent::RESULT);
  ASSERT_TRUE(state.request_cancel());
  ASSERT_TRUE(state.cancel_submitted());
  EXPECT_EQ(state.receive_notification(), UringCompletionEvent::BUFFER_RELEASE);
  EXPECT_TRUE(state.payload_released());
  EXPECT_FALSE(state.can_retire());
  EXPECT_EQ(state.receive_notification(), UringCompletionEvent::NONE);
  EXPECT_EQ(state.receive_result(true), UringCompletionEvent::NONE);
  EXPECT_FALSE(state.can_retire());
  ASSERT_TRUE(state.acknowledge_cancel());
  EXPECT_TRUE(state.can_retire());
  EXPECT_FALSE(state.acknowledge_cancel());
}

TEST(NativeExecutionStorage, ZeroCopyCancelAckBeforeResultStillWaitsForNotification) {
  UringCompletionState state;
  ASSERT_TRUE(state.request_cancel());
  ASSERT_TRUE(state.cancel_submitted());
  ASSERT_TRUE(state.acknowledge_cancel());
  EXPECT_EQ(state.receive_result(true), UringCompletionEvent::RESULT);
  EXPECT_FALSE(state.payload_released());
  EXPECT_FALSE(state.can_retire());
  EXPECT_EQ(state.receive_notification(), UringCompletionEvent::BUFFER_RELEASE);
  EXPECT_TRUE(state.can_retire());
}

TEST(NativeExecutionStorage, ZeroCopyWithoutCancelReleasesOnlyOnFirstFinalNotification) {
  UringCompletionState state;
  EXPECT_EQ(state.receive_notification(), UringCompletionEvent::NONE);
  EXPECT_FALSE(state.acknowledge_cancel());
  EXPECT_FALSE(state.payload_released());
  EXPECT_FALSE(state.can_retire());
  EXPECT_EQ(state.receive_result(true), UringCompletionEvent::RESULT);
  EXPECT_EQ(state.receive_result(false), UringCompletionEvent::NONE);
  EXPECT_FALSE(state.payload_released());
  EXPECT_EQ(state.receive_notification(), UringCompletionEvent::BUFFER_RELEASE);
  EXPECT_TRUE(state.payload_released());
  EXPECT_TRUE(state.can_retire());
  EXPECT_FALSE(state.request_cancel());
  EXPECT_EQ(state.receive_notification(), UringCompletionEvent::NONE);
  EXPECT_EQ(state.receive_result(true), UringCompletionEvent::NONE);
}
}  // namespace

#if defined(_WIN32)

namespace {
TEST(NativeExecutionStorage, WindowsReadyResultPreservesPortableFlags) {
  using faio::io::detail::OperationKind;
  using faio::io::detail::OperationResultTraits;
  using faio::io::detail::TypedRequest;

  struct readiness_case_t {
    short native_;
    std::array<bool, 5> expected_;
  };

  constexpr std::array cases{readiness_case_t{POLLRDNORM, {true, false, false, false, false}},
                             readiness_case_t{POLLWRNORM, {false, true, false, false, false}},
                             readiness_case_t{POLLHUP | POLLERR, {true, true, true, true, true}},
                             readiness_case_t{POLLNVAL, {false, false, true, false, false}}};
  TypedRequest<OperationKind::READY> request;
  for (const auto& item : cases) {
    SCOPED_TRACE(item.native_);
    const auto ready = OperationResultTraits<OperationKind::READY>::decode(
        request, faio::io::windows::poll_readiness_flags(item.native_));
    ASSERT_TRUE(ready);
    const std::array flags{ready->is_readable(),
                           ready->is_writable(),
                           ready->is_error(),
                           ready->is_read_closed(),
                           ready->is_write_closed()};
    EXPECT_EQ(flags, item.expected_);
  }
}

/** @brief 断言退出时也先消费原完成包，再释放请求与缓冲区。 */
class IocpDrainGuard {
 public:
  faio::io::windows::IocpBackend& backend_;
  faio::io::detail::backend_operation_t operation_;

  ~IocpDrainGuard() {
    backend_.request_cancel(operation_);
    std::array<faio::io::detail::backend_event_t, 4> events{};
    while (!backend_.quiescent()) {
      if (backend_.poll(events, 10) < 0)
        std::terminate();
    }
  }
};

TEST(NativeExecutionStorage, ScalarReceiveAndSendReuseOneStableIocpSlot) {
  using namespace faio::io::detail;
  faio::io::windows::IocpBackend backend{1};
  using SocketOwner = faio::io::windows::execution::AcceptedSocket;
  SocketOwner listener;
  listener.reset(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
  ASSERT_NE(listener.get(), INVALID_SOCKET);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(::bind(listener.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
  ASSERT_EQ(::listen(listener.get(), 1), 0);
  int length = sizeof(address);
  ASSERT_EQ(::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&address), &length), 0);
  SocketOwner client;
  client.reset(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
  ASSERT_NE(client.get(), INVALID_SOCKET);
  ASSERT_EQ(::connect(client.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
  SocketOwner peer;
  peer.reset(::accept(listener.get(), nullptr, nullptr));
  ASSERT_NE(peer.get(), INVALID_SOCKET);
  char received{};
  TypedRequest<OperationKind::RECV> receiving;
  TypedRequest<OperationKind::SEND> sending;
  TypedRequest<OperationKind::READY> observing;
  receiving.fd_ = static_cast<NativeDescriptor>(peer.get());
  receiving.buffer_ = &received;
  receiving.length_ = 1;
  std::uint64_t native_key{};
  backend_operation_t active{1, &receiving, &native_key};
  IocpDrainGuard drain{backend, active};
  ASSERT_EQ(backend.try_submit(active).status_, BackendSubmitStatus::ACCEPTED);
  const auto receive_node = native_key;
  ASSERT_EQ(::send(client.get(), "r", 1, 0), 1);
  std::array<backend_event_t, 1> events{};
  int count{};
  for (unsigned attempt = 0; attempt != 100 && !count; ++attempt)
    count = backend.poll(events, 10);
  ASSERT_EQ(count, 1);
  EXPECT_EQ(events.front().result_, 1);
  EXPECT_EQ(received, 'r');
  ASSERT_TRUE(backend.quiescent());

  sending.fd_ = static_cast<NativeDescriptor>(peer.get());
  sending.const_buffer_ = "s";
  sending.length_ = 1;
  active = {2, &sending, &native_key};
  drain.operation_ = active;
  ASSERT_EQ(backend.try_submit(active).status_, BackendSubmitStatus::ACCEPTED);
  EXPECT_EQ(native_key, receive_node);
  count = 0;
  for (unsigned attempt = 0; attempt != 100 && !count; ++attempt)
    count = backend.poll(events, 10);
  ASSERT_EQ(count, 1);
  EXPECT_EQ(events.front().key_, 2u);
  ASSERT_EQ(events.front().result_, 1);
  EXPECT_TRUE(backend.quiescent());
  char reply{};
  EXPECT_EQ(::recv(client.get(), &reply, 1, 0), 1);
  EXPECT_EQ(reply, 's');

  observing.fd_ = static_cast<NativeDescriptor>(peer.get());
  observing.argument_ = 2;
  active = {3, &observing, &native_key};
  drain.operation_ = active;
  ASSERT_EQ(backend.try_submit(active).status_, BackendSubmitStatus::ACCEPTED);
  auto stale_key = receive_node;
  backend.request_cancel({1, &receiving, &stale_key});
  count = 0;
  for (unsigned attempt = 0; attempt != 100 && !count; ++attempt)
    count = backend.poll(events, 10);
  ASSERT_EQ(count, 1);
  EXPECT_EQ(events.front().key_, 3u);
  EXPECT_GT(events.front().result_, 0);
  EXPECT_TRUE(backend.quiescent());
}
}  // namespace
#endif

#if defined(__linux__) && defined(FAIO_HAS_IO_URING) && FAIO_HAS_IO_URING

namespace {
using faio::io::detail::backend_event_t;
using faio::io::detail::BackendEventKind;
using faio::io::detail::BackendSubmitStatus;
using faio::io::detail::OperationKind;
using faio::io::detail::UringBackend;

/** @brief 剩余 open 结果仍由测试拥有，断言退出也要关闭并排空原生记录。 */
class UringStorageDrainGuard {
 public:
  UringBackend& backend_;
  bool closes_results_{};
  std::span<faio::io::detail::backend_operation_t> operations_{};
  bool permits_failure_{};

  ~UringStorageDrainGuard() {
    for (auto operation : operations_)
      if (operation.native_key_ && *operation.native_key_)
        backend_.request_cancel(operation);
    std::array<backend_event_t, 32> events{};
    while (!backend_.quiescent()) {
      const int count = backend_.poll(events, 1);
      if (count < 0 && !permits_failure_)
        std::terminate();
      if (closes_results_)
        for (int index = 0; index < count; ++index)
          if (events[index].kind_ == BackendEventKind::RESULT && events[index].result_ >= 0)
            ::close(static_cast<int>(events[index].result_));
    }
  }
};

TEST(NativeExecutionStorage, PermanentFailurePreservesRealCompletionAndCleanupResponsibility) {
  using faio::io::detail::backend_operation_t;
  using faio::io::detail::TypedRequest;
  using faio::io::unix::OwnedFd;
  std::unique_ptr<UringBackend> backend;
  try {
    backend = std::make_unique<UringBackend>(16);
  } catch (const std::system_error& error) {
    GTEST_SKIP() << error.what();
  }
  if (!backend->supports(static_cast<std::uint32_t>(OperationKind::READ))
      || !backend->supports(static_cast<std::uint32_t>(OperationKind::CLOSE)))
    GTEST_SKIP() << "kernel has no read/close opcodes";
  std::array<int, 2> descriptors{};
  ASSERT_EQ(::pipe2(descriptors.data(), O_CLOEXEC), 0);
  OwnedFd reader{descriptors[0]};
  OwnedFd writer{descriptors[1]};
  OwnedFd closing{::dup(writer.get())};
  ASSERT_GE(closing.get(), 0);
  char received{};
  TypedRequest<OperationKind::READ> reading;
  reading.fd_ = reader.get();
  reading.buffer_ = &received;
  reading.length_ = 1;
  TypedRequest<OperationKind::READ> rejected;
  rejected.fd_ = reader.get();
  rejected.buffer_ = &received;
  rejected.length_ = 1;
  TypedRequest<OperationKind::CLOSE> cleanup;
  cleanup.fd_ = closing.get();
  std::array<std::uint64_t, 3> keys{};
  std::array<backend_operation_t, 2> active{{{1, &reading, &keys[0]}, {2, &cleanup, &keys[1]}}};
  UringStorageDrainGuard drain{*backend, false, active, true};
  ASSERT_EQ(backend->try_submit(active[0]).status_, BackendSubmitStatus::ACCEPTED);
  ASSERT_EQ(backend->flush().error_, 0);
  std::array<backend_event_t, 1> events{};
  EXPECT_EQ(backend->poll(events, 0), 0);
  ASSERT_FALSE(backend->quiescent());
  ASSERT_TRUE(backend->begin_failure(EIO));
  ASSERT_TRUE(backend->begin_failure(EBADF));
  EXPECT_EQ(backend->failure_error(), EIO);
  EXPECT_EQ(backend->poll(events, 0), -EIO);
  EXPECT_FALSE(backend->quiescent());
  EXPECT_EQ(received, '\0');
  const auto refusal = backend->try_submit({3, &rejected, &keys[2]});
  EXPECT_EQ(refusal.status_, BackendSubmitStatus::REJECTED);
  EXPECT_EQ(refusal.error_, EIO);
  EXPECT_EQ(keys[2], 0u);
  ASSERT_EQ(backend->try_submit(active[1]).status_, BackendSubmitStatus::ACCEPTED);
  (void)closing.release();
  bool cleanup_seen{};
  const auto cleanup_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (!cleanup_seen && std::chrono::steady_clock::now() < cleanup_deadline) {
    const int count = backend->poll(events, 0);
    if (count > 0) {
      ASSERT_EQ(events[0].kind_, BackendEventKind::RESULT);
      ASSERT_EQ(events[0].key_, 2u);
      EXPECT_EQ(events[0].result_, 0);
      cleanup_seen = true;
    } else {
      EXPECT_EQ(count, -EIO);
      std::this_thread::yield();
    }
  }
  ASSERT_TRUE(cleanup_seen);
  EXPECT_FALSE(backend->quiescent());
  ASSERT_EQ(::write(writer.get(), "r", 1), 1);
  bool read_seen{};
  const auto read_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (!backend->quiescent() && std::chrono::steady_clock::now() < read_deadline) {
    const int count = backend->poll(events, 0);
    if (count > 0) {
      ASSERT_EQ(events[0].kind_, BackendEventKind::RESULT);
      ASSERT_EQ(events[0].key_, 1u);
      EXPECT_EQ(events[0].result_, 1);
      EXPECT_EQ(backend->failure_error(), EIO);
      read_seen = true;
    } else {
      EXPECT_EQ(count, -EIO);
      std::this_thread::yield();
    }
  }
  EXPECT_TRUE(read_seen);
  EXPECT_EQ(received, 'r');
  EXPECT_TRUE(backend->quiescent());
  EXPECT_EQ(backend->poll(events, 0), -EIO);
}

/** @brief 用户输出头和 payload 保持独立于后端 recvmsg 执行形状。 */
struct uring_receive_fixture_t {
  faio::io::detail::TypedRequest<OperationKind::RECVFROM> from_;
  faio::io::detail::TypedRequest<OperationKind::RECVMSG> message_;
  sockaddr_storage source_{};
  socklen_t source_length_{sizeof(source_)};
  std::array<char, 4> bytes_{};
  std::array<iovec, 2> vectors_{};
  msghdr header_{};
};

TEST(NativeExecutionStorage, DatagramHeadersSurviveMixedOutstandingRequestsAndReuse) {
  constexpr std::size_t operations = 32;
  using faio::io::detail::backend_operation_t;
  using faio::io::detail::TypedRequest;
  using faio::io::unix::OwnedFd;
  std::unique_ptr<UringBackend> backend;
  try {
    backend = std::make_unique<UringBackend>(64);
  } catch (const std::system_error& error) {
    GTEST_SKIP() << error.what();
  }
  if (!backend->supports(static_cast<std::uint32_t>(OperationKind::RECVMSG))
      || !backend->supports(static_cast<std::uint32_t>(OperationKind::SENDTO)))
    GTEST_SKIP() << "kernel has no recvmsg/sendmsg opcodes";
  std::array<OwnedFd, operations> receivers;
  std::array<OwnedFd, operations> senders;
  std::array<sockaddr_in, operations> destinations{};
  std::array<sockaddr_in, operations> sources{};
  std::array<uring_receive_fixture_t, operations> receiving;
  std::array<TypedRequest<OperationKind::SENDTO>, operations> sending;
  std::array<std::array<char, 5>, operations> payloads{};
  std::array<std::uint64_t, operations * 2> native_keys{};
  std::array<backend_operation_t, operations * 2> active{};
  UringStorageDrainGuard drain{*backend, false, active};
  for (std::size_t index = 0; index != operations; ++index) {
    receivers[index] = OwnedFd{::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
    senders[index] = OwnedFd{::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
    ASSERT_GE(receivers[index].get(), 0);
    ASSERT_GE(senders[index].get(), 0);
    for (auto [descriptor, address] : {std::pair{receivers[index].get(), &destinations[index]},
                                       std::pair{senders[index].get(), &sources[index]}}) {
      address->sin_family = AF_INET;
      address->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      ASSERT_EQ(::bind(descriptor, reinterpret_cast<sockaddr*>(address), sizeof(*address)), 0);
      socklen_t length = sizeof(*address);
      ASSERT_EQ(::getsockname(descriptor, reinterpret_cast<sockaddr*>(address), &length), 0);
    }
  }
  for (std::size_t round = 0; round != 2; ++round) {
    const auto first_token = round * active.size() + 1;
    native_keys.fill(0);
    for (std::size_t index = 0; index != operations; ++index) {
      auto& fixture = receiving[index];
      fixture.source_ = {};
      fixture.source_length_ = sizeof(fixture.source_);
      fixture.bytes_.fill('\0');
      fixture.from_.fd_ = receivers[index].get();
      fixture.from_.buffer_ = fixture.bytes_.data();
      fixture.from_.length_ = fixture.bytes_.size();
      fixture.from_.output_address_ = reinterpret_cast<sockaddr*>(&fixture.source_);
      fixture.from_.output_address_length_ = &fixture.source_length_;
      fixture.vectors_ = {{{fixture.bytes_.data(), 2}, {fixture.bytes_.data() + 2, 2}}};
      fixture.header_ = {};
      fixture.header_.msg_name = &fixture.source_;
      fixture.header_.msg_namelen = sizeof(fixture.source_);
      fixture.header_.msg_iov = fixture.vectors_.data();
      fixture.header_.msg_iovlen = fixture.vectors_.size();
      fixture.message_.fd_ = receivers[index].get();
      fixture.message_.output_message_ = &fixture.header_;
      auto* request = (index + round) % 2
                          ? static_cast<faio::io::detail::request_base_t*>(&fixture.message_)
                          : static_cast<faio::io::detail::request_base_t*>(&fixture.from_);
      active[index] = {first_token + index, request, &native_keys[index]};
      ASSERT_EQ(backend->try_submit(active[index]).status_, BackendSubmitStatus::ACCEPTED);
    }
    for (std::size_t index = 0; index != operations; ++index) {
      auto& request = sending[index];
      payloads[index] = {static_cast<char>(index + round + 1), 'b', 'c', 'd', 'e'};
      request.fd_ = senders[index].get();
      request.const_buffer_ = payloads[index].data();
      request.length_ = payloads[index].size();
      std::memcpy(&request.address_, &destinations[index], sizeof(destinations[index]));
      request.address_length_ = sizeof(destinations[index]);
      const auto slot = operations + index;
      active[slot] = {first_token + slot, &request, &native_keys[slot]};
      ASSERT_EQ(backend->try_submit(active[slot]).status_, BackendSubmitStatus::ACCEPTED);
    }
    std::array<bool, operations * 2> seen{};
    std::size_t completed{};
    std::array<backend_event_t, 1> events{};
    for (unsigned attempt = 0; attempt != 200 && completed != active.size(); ++attempt) {
      const int count = backend->poll(events, 10);
      ASSERT_GE(count, 0);
      if (!count)
        continue;
      const auto event = events.front();
      ASSERT_EQ(event.kind_, BackendEventKind::RESULT);
      ASSERT_GE(event.key_, first_token);
      ASSERT_LT(event.key_, first_token + active.size());
      const auto slot = event.key_ - first_token;
      EXPECT_FALSE(seen[slot]);
      seen[slot] = true;
      ++completed;
      EXPECT_EQ(event.result_, slot < operations ? 4 : 5);
    }
    ASSERT_EQ(completed, active.size());
    EXPECT_TRUE(backend->quiescent());
    for (std::size_t index = 0; index != operations; ++index) {
      auto& fixture = receiving[index];
      for (std::size_t byte = 0; byte != fixture.bytes_.size(); ++byte)
        EXPECT_EQ(fixture.bytes_[byte], payloads[index][byte]);
      sockaddr_in source{};
      std::memcpy(&source, &fixture.source_, sizeof(source));
      EXPECT_EQ(source.sin_family, AF_INET);
      EXPECT_EQ(source.sin_port, sources[index].sin_port);
      if ((index + round) % 2) {
        EXPECT_EQ(fixture.header_.msg_namelen, sizeof(sockaddr_in));
        EXPECT_NE(fixture.header_.msg_flags & MSG_TRUNC, 0);
        EXPECT_EQ(fixture.header_.msg_iov, fixture.vectors_.data());
        EXPECT_EQ(fixture.header_.msg_iovlen, fixture.vectors_.size());
      } else
        EXPECT_EQ(fixture.source_length_, sizeof(sockaddr_in));
    }
  }
}

TEST(NativeExecutionStorage, CancelledMessageStorageReleasesBeforeLateControlEvents) {
  constexpr std::size_t operations = 8;
  using faio::io::detail::backend_operation_t;
  using faio::io::unix::OwnedFd;
  std::unique_ptr<UringBackend> backend;
  try {
    backend = std::make_unique<UringBackend>(32);
  } catch (const std::system_error& error) {
    GTEST_SKIP() << error.what();
  }
  if (!backend->supports(static_cast<std::uint32_t>(OperationKind::RECVMSG)))
    GTEST_SKIP() << "kernel has no recvmsg opcode";
  std::array<OwnedFd, operations> sockets;
  std::array<std::unique_ptr<uring_receive_fixture_t>, operations> receiving;
  std::array<std::uint64_t, operations> native_keys{};
  std::array<backend_operation_t, operations> active{};
  UringStorageDrainGuard drain{*backend, false, active};
  for (std::size_t index = 0; index != operations; ++index) {
    sockets[index] = OwnedFd{::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
    ASSERT_GE(sockets[index].get(), 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(::bind(sockets[index].get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)),
              0);
    auto& fixture = *(receiving[index] = std::make_unique<uring_receive_fixture_t>());
    fixture.vectors_ = {{{fixture.bytes_.data(), fixture.bytes_.size()}, {nullptr, 0}}};
    fixture.header_.msg_iov = fixture.vectors_.data();
    fixture.header_.msg_iovlen = fixture.vectors_.size();
    fixture.header_.msg_flags = MSG_CTRUNC;
    fixture.message_.fd_ = sockets[index].get();
    fixture.message_.output_message_ = &fixture.header_;
    active[index] = {index + 1, &fixture.message_, &native_keys[index]};
    ASSERT_EQ(backend->try_submit(active[index]).status_, BackendSubmitStatus::ACCEPTED);
  }
  ASSERT_EQ(backend->flush().error_, 0);
  for (auto operation : active)
    backend->request_cancel(operation);
  std::array<bool, operations> result_seen{}, ack_seen{};
  std::size_t results{}, acknowledgements{};
  std::array<backend_event_t, 1> events{};
  for (unsigned attempt = 0; attempt != 200 && !backend->quiescent(); ++attempt) {
    const int count = backend->poll(events, 10);
    ASSERT_GE(count, 0);
    if (!count)
      continue;
    const auto event = events.front();
    ASSERT_GE(event.key_, 1u);
    ASSERT_LE(event.key_, operations);
    const auto slot = event.key_ - 1;
    if (event.kind_ == BackendEventKind::RESULT) {
      EXPECT_FALSE(result_seen[slot]);
      result_seen[slot] = true;
      ++results;
      EXPECT_EQ(event.result_, -ECANCELED);
      ASSERT_NE(receiving[slot], nullptr);
      EXPECT_EQ(receiving[slot]->header_.msg_flags, MSG_CTRUNC);
      receiving[slot].reset();
      active[slot].request_ = nullptr;
    } else {
      ASSERT_EQ(event.kind_, BackendEventKind::CANCEL_ACK);
      EXPECT_FALSE(ack_seen[slot]);
      ack_seen[slot] = true;
      ++acknowledgements;
    }
  }
  EXPECT_EQ(results, operations);
  EXPECT_EQ(acknowledgements, operations);
  EXPECT_TRUE(backend->quiescent());
}

TEST(NativeExecutionStorage, Openat2ParametersSurviveMixedOutstandingRequests) {
  constexpr std::size_t operations = 24;
  using Request = faio::io::detail::TypedRequest<OperationKind::OPEN2>;
  std::array<std::unique_ptr<Request>, operations> requests;
  std::array<std::uint64_t, operations> native_keys{};
  std::unique_ptr<UringBackend> backend;
  try {
    backend = std::make_unique<UringBackend>(32);
  } catch (const std::system_error& error) {
    GTEST_SKIP() << error.what();
  }
  if (!backend->supports(static_cast<std::uint32_t>(OperationKind::OPEN2)))
    GTEST_SKIP() << "kernel has no IORING_OP_OPENAT2";
  UringStorageDrainGuard drain{*backend, true};
  for (std::size_t index = 0; index < operations; ++index) {
    auto& request = *(requests[index] = std::make_unique<Request>());
    request.fd_ = AT_FDCWD;
    request.path_ = "/dev/null";
    request.extension_flags_ = index % 2 ? O_RDONLY | O_DIRECTORY : O_RDONLY;
    ASSERT_EQ(backend->try_submit({index + 1, &request, &native_keys[index]}).status_,
              BackendSubmitStatus::ACCEPTED);
  }
  std::array<bool, operations> seen{};
  std::size_t completed{};
  std::array<backend_event_t, 8> events{};
  for (unsigned attempt = 0; attempt != 100 && completed != operations; ++attempt) {
    const int count = backend->poll(events, 10);
    ASSERT_GE(count, 0);
    for (int index = 0; index < count; ++index) {
      const auto event = events[index];
      if (event.result_ >= 0)
        ::close(static_cast<int>(event.result_));
      ASSERT_EQ(event.kind_, BackendEventKind::RESULT);
      ASSERT_GE(event.key_, 1u);
      ASSERT_LE(event.key_, operations);
      const auto slot = event.key_ - 1;
      EXPECT_FALSE(seen[slot]);
      seen[slot] = true;
      ++completed;
      if (slot % 2)
        EXPECT_EQ(event.result_, -ENOTDIR);
      else
        EXPECT_GE(event.result_, 0);
    }
  }
  EXPECT_EQ(completed, operations);
  EXPECT_TRUE(backend->quiescent());
}

TEST(NativeExecutionStorage, LegacyTimeoutStorageReusesAfterRealControlCompletion) {
  std::unique_ptr<UringBackend> backend;
  try {
    backend = std::make_unique<UringBackend>(8, false);
  } catch (const std::system_error& error) {
    GTEST_SKIP() << error.what();
  }
  UringStorageDrainGuard drain{*backend};
  std::array<backend_event_t, 4> events{};
  for (unsigned iteration = 0; iteration != 12; ++iteration) {
    EXPECT_EQ(backend->poll(events, 1), 0);
    for (unsigned attempt = 0; attempt != 100 && !backend->quiescent(); ++attempt) {
      EXPECT_EQ(backend->poll(events, 0), 0);
      std::this_thread::yield();
    }
    ASSERT_TRUE(backend->quiescent());
  }
}
}  // namespace
#endif

#if defined(__linux__) && defined(FAIO_HAS_IO_URING) && FAIO_HAS_IO_URING
namespace {
using faio::io::detail::backend_event_t;
using faio::io::detail::BackendEventKind;
using faio::io::detail::BackendSubmitStatus;
using faio::io::detail::OperationKind;
using faio::io::detail::UringBackend;

/** @brief 测试退出前释放只读设备句柄。 */
class DescriptorGuard {
 public:
  int descriptor_;

  ~DescriptorGuard() { ::close(descriptor_); }
};

/** @brief 失败断言退出时也先消费真实 CQE，再销毁请求和借用缓冲区。 */
class NativeDrainGuard {
 public:
  UringBackend& backend_;

  ~NativeDrainGuard() {
    std::array<backend_event_t, 4> events{};
    while (!backend_.quiescent()) {
      const int count = backend_.poll(events, 0);
      if (count < 0)
        std::terminate();
      if (!count)
        std::this_thread::yield();
    }
  }
};

TEST(UringLifetime, UncancellableCloseRetainsCreditUntilRealCompletion) {
  std::array<char, 1> buffer{'x'};
  faio::io::detail::TypedRequest<OperationKind::CLOSE> closing;
  faio::io::detail::TypedRequest<OperationKind::READ> reading;
  std::uint64_t close_key{}, read_key{};
  DescriptorGuard close_guard{-1}, read_guard{-1};
  std::unique_ptr<UringBackend> backend;
  try {
    backend = std::make_unique<UringBackend>(32);
  } catch (const std::system_error& error) {
    GTEST_SKIP() << error.what();
  }
  backend->configure_operation_limit(1);
  if (!backend->supports(static_cast<std::uint32_t>(OperationKind::CLOSE))
      || !backend->supports(static_cast<std::uint32_t>(OperationKind::READ)))
    GTEST_SKIP() << "kernel has no IORING_OP_CLOSE or IORING_OP_READ";
  close_guard.descriptor_ = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
  ASSERT_GE(close_guard.descriptor_, 0);
  read_guard.descriptor_ = ::open("/dev/zero", O_RDONLY | O_CLOEXEC);
  ASSERT_GE(read_guard.descriptor_, 0);
  const int closed_descriptor = close_guard.descriptor_;
  closing.fd_ = closed_descriptor;
  reading.fd_ = read_guard.descriptor_;
  reading.buffer_ = buffer.data();
  reading.length_ = buffer.size();
  reading.offset_ = 0;
  NativeDrainGuard drain{*backend};

  ASSERT_EQ(backend->try_submit({1, &closing, &close_key}).status_, BackendSubmitStatus::ACCEPTED);
  close_guard.descriptor_ = -1;
  ASSERT_EQ(backend->try_submit({2, &reading, &read_key}).status_,
            BackendSubmitStatus::WOULD_QUEUE);
  EXPECT_EQ(read_key, 0u);
  ASSERT_EQ(backend->flush().error_, 0);

  std::array<backend_event_t, 1> events{};
  bool closed = false;
  for (unsigned attempt = 0; attempt != 64 && !closed; ++attempt) {
    const int count = backend->poll(events, 10);
    ASSERT_GE(count, 0);
    if (count) {
      ASSERT_EQ(events.front().kind_, BackendEventKind::RESULT);
      ASSERT_EQ(events.front().key_, 1u);
      ASSERT_EQ(events.front().result_, 0);
      closed = true;
    }
  }
  ASSERT_TRUE(closed);
  EXPECT_EQ(::fcntl(closed_descriptor, F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);
  ASSERT_EQ(backend->try_submit({2, &reading, &read_key}).status_, BackendSubmitStatus::ACCEPTED);

  bool read = false;
  for (unsigned attempt = 0; attempt != 64 && !read; ++attempt) {
    const int count = backend->poll(events, 10);
    ASSERT_GE(count, 0);
    if (count) {
      ASSERT_EQ(events.front().kind_, BackendEventKind::RESULT);
      ASSERT_EQ(events.front().key_, 2u);
      EXPECT_EQ(events.front().result_, 1);
      read = true;
    }
  }
  EXPECT_TRUE(read);
  EXPECT_EQ(buffer.front(), '\0');
  EXPECT_TRUE(backend->quiescent());
}
}  // namespace
#endif
