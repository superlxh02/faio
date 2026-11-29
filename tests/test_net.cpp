/**
 * @file test_net.cpp
 * @brief IP 与 Unix 端点、连接生命周期及流和数据报传输。
 */
#include "test_helpers.hpp"
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#if !defined(_WIN32)
#include <sys/socket.h>
#endif

namespace {
struct throwing_endpoint_text {
  operator std::string_view() const { throw std::runtime_error("endpoint conversion failed"); }
};

/** @brief 接受一个连接并回传四字节消息。 */
faio::task<void> echo(faio::net::tcp_listener& listener) {
  auto accepted = faio_test::take(co_await listener.accept());
  auto stream = std::move(accepted.first);
  std::array<char, 4> bytes{};
  faio_test::take(co_await stream.read_exact(bytes));
  faio_test::take(co_await stream.write_all(bytes));
  faio_test::take(co_await stream.shutdown(faio::io::shutdown_behavior::WRITE));
}

/** @brief 通过本地 TCP 连接验证完整读写与 EOF。 */
faio::task<bool> tcp_roundtrip() {
  auto listener = faio_test::take(
      faio::net::tcp_listener::bind(faio_test::take(faio::net::endpoint::parse("127.0.0.1", 0))));
  auto server = faio::spawn(echo(listener));
  auto client = faio_test::take(
      co_await faio::net::tcp_stream::connect(faio_test::take(listener.local_addr())));
  faio_test::take(client.set_nodelay(true));
  const std::array<char, 4> payload{'f', 'a', 'i', 'o'};
  faio_test::take(co_await client.write_all(payload));
  std::array<char, 4> bytes{};
  faio_test::take(co_await client.read_exact(bytes));
  char tail{};
  const auto eof = faio_test::take(co_await client.read(std::span<char>{&tail, 1}));
  co_await server;
  co_return bytes == payload&& eof == 0 && faio_test::take(client.nodelay());
}

/** @brief 连续回传单字节消息，用较大的缓冲区接收，确保发生短读。 */
faio::task<void> short_read_echo(faio::net::tcp_listener& listener) {
  auto accepted = faio_test::take(co_await listener.accept());
  auto stream = std::move(accepted.first);
  std::array<char, 32> bytes{};
  for (unsigned round = 0; round != 16; ++round) {
    const auto count =
        faio_test::take(co_await stream.read(bytes).set_timeout(std::chrono::seconds{2}));
    if (count != 1)
      throw std::runtime_error("短读回显长度错误");
    faio_test::take(co_await stream.write_all(std::span<const char>{bytes}.first(count)));
  }
  faio_test::take(co_await stream.shutdown(faio::io::shutdown_behavior::WRITE));
}

/** @brief 短读后的下一批数据、窥视及对端半关闭均能正常完成。 */
faio::task<bool> stream_short_reads() {
  auto listener = faio_test::take(
      faio::net::tcp_listener::bind(faio_test::take(faio::net::endpoint::parse("127.0.0.1", 0))));
  auto server = faio::spawn(short_read_echo(listener));
  auto client = faio_test::take(
      co_await faio::net::tcp_stream::connect(faio_test::take(listener.local_addr())));
  std::array<char, 32> bytes{};
  for (unsigned round = 0; round != 16; ++round) {
    const char value = static_cast<char>('a' + round);
    faio_test::take(co_await client.write_all(std::span<const char>{&value, 1}));
    if (round % 2 == 0) {
      const auto peeked =
          faio_test::take(co_await client.peek(bytes).set_timeout(std::chrono::seconds{2}));
      if (peeked != 1 || bytes[0] != value)
        co_return false;
    }
    const auto count =
        faio_test::take(co_await client.read(bytes).set_timeout(std::chrono::seconds{2}));
    if (count != 1 || bytes[0] != value)
      co_return false;
  }
  const auto eof =
      faio_test::take(co_await client.read(bytes).set_timeout(std::chrono::seconds{2}));
  co_await server;
  co_return eof == 0;
}

/** @brief 通知父任务后等待下一字节，等待期间可由外部线程取消。 */
faio::task<faio::expected<std::size_t>> read_until_cancelled(faio::net::tcp_stream& stream,
                                                             faio::sync::latch& started) {
  std::array<char, 1> bytes{};
  started.count_down();
  co_return co_await stream.read(bytes).set_timeout(std::chrono::seconds{2});
}

/** @brief 挂起的读取在取消或超时后释放读取权，后续读取仍能接收完整数据。 */
faio::task<bool> read_after_cancel_and_timeout() {
  auto listener = faio_test::take(
      faio::net::tcp_listener::bind(faio_test::take(faio::net::endpoint::parse("127.0.0.1", 0))));
  auto client = faio_test::take(
      co_await faio::net::tcp_stream::connect(faio_test::take(listener.local_addr())));
  auto accepted = faio_test::take(co_await listener.accept());
  auto& stream = accepted.first;

  faio::sync::latch started{1};
  auto pending = faio::spawn(read_until_cancelled(stream, started));
  co_await started.wait();
  std::jthread canceller([&] { pending.request_stop(); });
  canceller.join();
  const auto cancelled = co_await pending;
  if (cancelled || cancelled.error().value() != ECANCELED)
    co_return false;

  std::array<char, 1> bytes{};
  const auto timeout = co_await stream.read(bytes).set_timeout(std::chrono::milliseconds{5});
  if (timeout || timeout.error().value() != ETIMEDOUT)
    co_return false;

  const std::array<char, 1> payload{'x'};
  faio_test::take(co_await client.write_all(payload));
  const auto count =
      faio_test::take(co_await stream.read(bytes).set_timeout(std::chrono::seconds{2}));
  co_return count == payload.size() && bytes == payload;
}

/** @brief UDP 保留数据报边界，包括空数据报。 */
faio::task<bool> udp_roundtrip() {
  const auto loopback = faio_test::take(faio::net::endpoint::parse("127.0.0.1", 0));
  auto sender = faio_test::take(faio::net::udp_datagram::bind(loopback));
  auto receiver = faio_test::take(faio::net::udp_datagram::bind(loopback));
  const auto destination = faio_test::take(receiver.local_addr());
  const std::array<char, 4> payload{'U', 'D', 'P', '!'};
  faio_test::take(co_await sender.send_to(payload, destination));
  std::array<char, 16> bytes{};
  const auto received = faio_test::take(co_await receiver.recv_from(bytes));
  if (received.first != payload.size()
      || !std::equal(payload.begin(), payload.end(), bytes.begin()))
    co_return false;
  faio_test::take(co_await sender.send_to(std::span<const char>{}, destination));
  const auto empty = faio_test::take(co_await receiver.recv_from(bytes));
  co_return empty.first == 0;
}

/** @brief 字符串绑定保持同步接口，并沿用默认或显式 I/O 上下文。 */
faio::task<faio::expected<bool>> string_bindings(bool ipv6) {
  const auto context = faio::io::io_context::current();
  const std::string_view text = ipv6 ? "[::1]:0" : "127.0.0.1:0";
  auto listener = faio::net::tcp_listener::bind(text, context, 8);
  if (!listener)
    co_return std::unexpected{listener.error()};
  auto explicit_listener = faio_test::take(faio::net::tcp_listener::bind(context, text, 8));
  auto datagram = faio_test::take(faio::net::udp_socket::bind(text, context));
  auto explicit_datagram = faio_test::take(faio::net::udp_socket::bind(context, text));
  auto socket = faio_test::take(ipv6 ? faio::net::tcp_socket::new_v6(context)
                                     : faio::net::tcp_socket::new_v4(context));
  faio_test::take(socket.bind(text));
  co_return faio_test::take(listener->local_addr()).port() != 0
      && faio_test::take(explicit_listener.local_addr()).port() != 0
      && faio_test::take(datagram.local_addr()).port() != 0
      && faio_test::take(explicit_datagram.local_addr()).port() != 0
      && faio_test::take(socket.local_addr()).port() != 0;
}

/** @brief 连接任务在首次恢复之前持有文本，支持数字地址与域名。 */
faio::task<bool> tcp_string_connections() {
  const auto context = faio::io::io_context::current();
  auto listener = faio_test::take(faio::net::tcp_listener::bind("127.0.0.1:0"));
  const auto address = faio_test::take(listener.local_addr());
  for (const bool hostname : {false, true}) {
    auto pending = [&] {
      std::string text =
          hostname ? "localhost:" + std::to_string(address.port()) : address.to_string();
      text.reserve(128);
      if (hostname)
        return faio::net::tcp_stream::connect(context, std::string_view{text});
      return faio::net::tcp_stream::connect(std::string_view{text}, context);
    }();
    auto client = faio_test::take(co_await std::move(pending));
    auto server = faio_test::take(co_await listener.accept());
    const std::array<char, 4> payload{'t', 'e', 'x', 't'};
    faio_test::take(co_await client.write_all(payload));
    std::array<char, 4> received{};
    faio_test::take(co_await server.first.read_exact(received));
    if (received != payload || faio_test::take(client.peer_addr()) != address)
      co_return false;
  }

  auto pending = [&] {
    auto socket = faio_test::take(faio::net::tcp_socket::new_v4());
    faio_test::take(socket.bind("127.0.0.1:0"));
    std::string text = address.to_string();
    text.reserve(128);
    return std::move(socket).connect(std::string_view{text});
  }();
  auto configured = faio_test::take(co_await std::move(pending));
  auto accepted = faio_test::take(co_await listener.accept());
  co_return faio_test::take(configured.peer_addr())
      == address&& faio_test::take(accepted.first.peer_addr())
      == faio_test::take(configured.local_addr());
}

/** @brief UDP 文本解析失败不改变绑定状态，连接任务保留字符串与资源。 */
faio::task<bool> udp_string_connections() {
  auto receiver = faio_test::take(faio::net::udp_socket::bind("127.0.0.1:0"));
  auto sender = faio_test::take(faio::net::udp_socket::bind("127.0.0.1:0"));
  const auto original = faio_test::take(sender.local_addr());
  const auto invalid = co_await sender.connect("127.0.0.1:65536");
  if (invalid || invalid.error().value() != EINVAL
      || faio_test::take(sender.local_addr()) != original)
    co_return false;
  const auto destination = faio_test::take(receiver.local_addr());
  auto pending = [&] {
    std::string text = destination.to_string();
    text.reserve(128);
    return sender.connect(std::string_view{text});
  }();
  faio_test::take(co_await std::move(pending));
  const std::array<char, 4> payload{'U', 'D', 'P', '!'};
  faio_test::take(co_await sender.send(payload));
  std::array<char, 4> received{};
  faio_test::take(co_await receiver.recv_from(received).set_timeout(std::chrono::seconds{2}));
  if (received != payload)
    co_return false;

  for (const int input : {0, 1, 2}) {
    auto owned = [&] {
      auto socket = faio_test::take(faio::net::udp_socket::bind("127.0.0.1:0"));
      if (input == 0)
        return socket.connect(destination);
      if (input == 1)
        return socket.connect(faio::net::host_port{"localhost", destination.port()});
      std::string text = "localhost:" + std::to_string(destination.port());
      text.reserve(128);
      return socket.connect(std::string_view{text});
    }();
    const auto connected = co_await std::move(owned);
    if (!connected)
      throw std::runtime_error("UDP connect after socket destruction: "
                               + std::string{connected.error().message()});
  }
  co_return true;
}

/** @brief 转换端点文本抛异常时，不消费尚未交给连接任务的配置 socket。 */
faio::task<bool> tcp_text_conversion_failure() {
  auto listener = faio_test::take(faio::net::tcp_listener::bind("127.0.0.1:0"));
  auto socket = faio_test::take(faio::net::tcp_socket::new_v4());
  faio_test::take(socket.bind("127.0.0.1:0"));
  const auto fd = socket.fd();
  const auto local = faio_test::take(socket.local_addr());
  bool failed{};
  try {
    auto pending = std::move(socket).connect(throwing_endpoint_text{});
  } catch (const std::runtime_error&) {
    failed = true;
  }
  if (!failed || socket.fd() != fd || faio_test::take(socket.local_addr()) != local)
    co_return false;
  auto connected = faio_test::take(
      co_await std::move(socket).connect(faio_test::take(listener.local_addr()).to_string()));
  auto accepted = faio_test::take(co_await listener.accept());
  co_return faio_test::take(connected.local_addr())
      == local&& faio_test::take(accepted.first.peer_addr()) == local;
}

/** @brief 三种连接入口把非法文本转换成相同的结果错误。 */
faio::task<bool> rejected_string_connections() {
  using namespace std::string_view_literals;
  auto datagram = faio_test::take(faio::net::udp_socket::bind("127.0.0.1:0"));
  for (const auto text : {""sv,
                          "127.0.0.1"sv,
                          ":80"sv,
                          "[::1]80"sv,
                          "127.0.0.1:65536"sv,
                          "127.0.0.1:80\0ignored"sv}) {
    auto stream = co_await faio::net::tcp_stream::connect(text);
    auto udp = co_await datagram.connect(text);
    auto configured =
        co_await std::move(faio_test::take(faio::net::tcp_socket::new_v4())).connect(text);
    if (stream || udp || configured || stream.error().value() != EINVAL
        || udp.error().value() != EINVAL || configured.error().value() != EINVAL)
      co_return false;
  }
  co_return true;
}

static_assert(std::is_same_v<decltype(faio::net::tcp_listener::bind("127.0.0.1:0")),
                             faio::expected<faio::net::tcp_listener>>);
static_assert(std::is_same_v<decltype(faio::net::udp_socket::bind("127.0.0.1:0")),
                             faio::expected<faio::net::udp_socket>>);
static_assert(std::is_same_v<decltype(faio::net::tcp_stream::connect("localhost:80")),
                             faio::task<faio::expected<faio::net::tcp_stream>>>);
static_assert(requires(std::span<const faio::net::endpoint> addresses,
                       faio::net::host_port host,
                       faio::io::io_context context) {
  faio::net::tcp_listener::bind(addresses, context);
  faio::net::udp_socket::bind(addresses, context);
  faio::net::tcp_stream::connect(addresses, context);
  faio::net::tcp_listener::bind(context, host);
  faio::net::udp_socket::bind(context, host);
  faio::net::tcp_stream::connect(host, context);
});
}  // namespace

/** @brief 数字地址支持 IPv4、IPv6，并拒绝主机名。 */
TEST(Net, Addresses) {
  const auto ipv4 = faio::net::endpoint::parse("127.0.0.1", 8080);
  ASSERT_TRUE(ipv4);
  EXPECT_TRUE(ipv4->is_ipv4());
  EXPECT_EQ(ipv4->port(), 8080);
  const auto ipv6 = faio::net::endpoint::parse("::1", 9000);
  ASSERT_TRUE(ipv6);
  EXPECT_TRUE(ipv6->is_ipv6());
  EXPECT_EQ(ipv6->port(), 9000);
  EXPECT_FALSE(faio::net::endpoint::parse("localhost", 80));
}

/** @brief 字面量在编译期校验格式，并构造完整的 IPv4 或 IPv6 端点。 */
TEST(Net, FromStringLiterals) {
  const auto ipv4 = faio::net::endpoint::from_string("127.0.0.1:8080");
  ASSERT_TRUE(ipv4);
  EXPECT_EQ(*ipv4, (faio::net::endpoint{faio::net::ipv4_addr{127, 0, 0, 1}, 8080}));

  const auto ipv6 = faio::net::endpoint::from_string("[::1]:9000");
  ASSERT_TRUE(ipv6);
  EXPECT_TRUE(ipv6->is_ipv6());
  EXPECT_EQ(ipv6->port(), 9000);
  EXPECT_TRUE(std::get<faio::net::ipv6_addr>(ipv6->ip()).is_loopback());

  const auto scoped = faio::net::endpoint::from_string("[fe80::1%3]:5353");
  ASSERT_TRUE(scoped);
  EXPECT_EQ(scoped->scope_id(), 3u);
  EXPECT_EQ(scoped->to_string(), "[fe80::1%3]:5353");

  const auto mapped = faio::net::endpoint::from_string("[::ffff:192.0.2.1]:443");
  ASSERT_TRUE(mapped);
  EXPECT_TRUE(mapped->is_ipv6());
  EXPECT_EQ(mapped->port(), 443);
}

/** @brief 端口允许零和 65535，IPv6 支持完整八组地址。 */
TEST(Net, FromStringBoundaries) {
  const auto zero = faio::net::endpoint::from_string("0.0.0.0:0");
  ASSERT_TRUE(zero);
  EXPECT_EQ(zero->port(), 0);

  const auto maximum = faio::net::endpoint::from_string("255.255.255.255:65535");
  ASSERT_TRUE(maximum);
  EXPECT_EQ(maximum->port(), 65535);

  const auto full = faio::net::endpoint::from_string("[1:2:3:4:5:6:7:8]:65535");
  ASSERT_TRUE(full);
  EXPECT_EQ(full->to_string(), "[1:2:3:4:5:6:7:8]:65535");
}

/** @brief 动态字符串、指针和非 NUL 结尾的视图使用运行时解析。 */
TEST(Net, FromStringRuntime) {
  const std::string endpoint{"127.0.0.1:8080"};
  const auto owned = faio::net::endpoint::from_string(endpoint);
  ASSERT_TRUE(owned);
  EXPECT_EQ(owned->to_string(), endpoint);

  const char* pointer = endpoint.c_str();
  const auto borrowed = faio::net::endpoint::from_string(pointer);
  ASSERT_TRUE(borrowed);
  EXPECT_EQ(*borrowed, *owned);

  const std::string suffixed{endpoint + "/trailing"};
  const auto view =
      faio::net::endpoint::from_string(std::string_view{suffixed}.substr(0, endpoint.size()));
  ASSERT_TRUE(view);
  EXPECT_EQ(*view, *owned);

  char buffer[]{"[::1]:9000"};
  const auto buffered = faio::net::endpoint::from_string(std::string_view{buffer});
  ASSERT_TRUE(buffered);
  EXPECT_EQ(buffered->to_string(), "[::1]:9000");
}

/** @brief 动态输入中的非法 IP、端口、括号和嵌入 NUL 均返回 EINVAL。 */
TEST(Net, FromStringRejectsInvalidRuntimeInput) {
  using namespace std::string_view_literals;
  for (const auto endpoint : {""sv,
                              "127.0.0.1"sv,
                              ":80"sv,
                              "localhost:80"sv,
                              "256.0.0.1:80"sv,
                              "127.00.0.1:80"sv,
                              "127.0.0.1:"sv,
                              "127.0.0.1:-1"sv,
                              "127.0.0.1:+80"sv,
                              "127.0.0.1:65536"sv,
                              "127.0.0.1:999999999999999999999"sv,
                              "127.0.0.1:80x"sv,
                              "127.0.0.1:80 "sv,
                              "::1:80"sv,
                              "[::1:80"sv,
                              "[::1]80"sv,
                              "[::1]:"sv,
                              "[::1]:80:90"sv,
                              "[1::2::3]:80"sv,
                              "[1:2:3:4:5:6:7]:80"sv,
                              "[::ffff:256.0.0.1]:80"sv,
                              "[fe80::1%]:80"sv,
                              "127.0.0.1\0:80"sv,
                              "127.0.0.1:80\0"sv}) {
    SCOPED_TRACE(std::string{endpoint});
    const auto result = faio::net::endpoint::from_string(endpoint);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().value(), EINVAL);
  }
}

/** @brief TCP 连接完成回显与写方向关闭。 */
TEST(Net, Tcp) {
  for (const auto workers : {1u, 2u}) {
    const auto config = faio::config_builder{}.set_num_workers(workers).build();
    faio::runtime::detail::runtime_context context{config};
    EXPECT_TRUE(context.block_on(tcp_roundtrip()));
  }
}

/** @brief UDP 连接传输普通数据报与空数据报。 */
TEST(Net, Udp) {
  faio::runtime::detail::runtime_context context{faio_test::config()};
  EXPECT_TRUE(context.block_on(udp_roundtrip()));
}

/** @brief 单个或多个 worker 下的连续短读均保留窥视、数据与 EOF 语义。 */
TEST(Net, StreamShortReads) {
  for (const auto mode : {faio::runtime::mode::CURRENT_THREAD, faio::runtime::mode::MULTI_THREAD}) {
    faio::runtime::detail::runtime_context context{faio_test::config(mode)};
    EXPECT_TRUE(context.block_on(stream_short_reads()));
  }
}

/** @brief 单线程 TCP 读取消及超时后仍可继续接收。 */
TEST(Net, CurrentThreadReadAfterCancelAndTimeout) {
  faio::runtime::detail::runtime_context context{
      faio_test::config(faio::runtime::mode::CURRENT_THREAD)};
  EXPECT_TRUE(context.block_on(read_after_cancel_and_timeout()));
}

TEST(Net, StringBindings) {
  faio::runtime::detail::runtime_context context{faio_test::config()};
  EXPECT_TRUE(faio_test::take(context.block_on(string_bindings(false))));
}

TEST(Net, StringBindingsIPv6) {
  faio::runtime::detail::runtime_context context{faio_test::config()};
  const auto result = context.block_on(string_bindings(true));
  if (!result
      && (result.error().value() == EAFNOSUPPORT || result.error().value() == EADDRNOTAVAIL))
    GTEST_SKIP() << "IPv6 loopback is unavailable";
  EXPECT_TRUE(faio_test::take(result));
}

TEST(Net, StringBindingsRejectInvalidNumericEndpoints) {
  using namespace std::string_view_literals;
  for (const auto text : {""sv,
                          "127.0.0.1"sv,
                          "localhost:80"sv,
                          "::1:80"sv,
                          "[::1]80"sv,
                          "127.0.0.1:65536"sv,
                          "127.0.0.1:80\0ignored"sv}) {
    SCOPED_TRACE(std::string{text});
    const auto listener = faio::net::tcp_listener::bind(text);
    const auto datagram = faio::net::udp_socket::bind(text);
    ASSERT_FALSE(listener);
    ASSERT_FALSE(datagram);
    EXPECT_EQ(listener.error().value(), EINVAL);
    EXPECT_EQ(datagram.error().value(), EINVAL);
  }
  const auto literal = faio::net::tcp_listener::bind("127.0.0.1:80\0ignored");
  ASSERT_FALSE(literal);
  EXPECT_EQ(literal.error().value(), EINVAL);
}

TEST(Net, TcpStringConnectionsOwnInputBeforeFirstResume) {
  faio::runtime::detail::runtime_context context{faio_test::config()};
  EXPECT_TRUE(context.block_on(tcp_string_connections()));
}

TEST(Net, UdpStringConnectionsOwnInputAndResources) {
  faio::runtime::detail::runtime_context context{faio_test::config()};
  EXPECT_TRUE(context.block_on(udp_string_connections()));
}

TEST(Net, TcpTextConversionFailurePreservesConfiguredSocket) {
  faio::runtime::detail::runtime_context context{faio_test::config()};
  EXPECT_TRUE(context.block_on(tcp_text_conversion_failure()));
}

TEST(Net, StringConnectionsRejectMalformedEndpoints) {
  faio::runtime::detail::runtime_context context{faio_test::config()};
  EXPECT_TRUE(context.block_on(rejected_string_connections()));
}

#if !defined(_WIN32)
namespace {
faio::task<bool> stream_strings(const faio_test::temporary_directory& directory) {
  const auto context = faio::io::io_context::current();
  const auto path = directory.path("stream.sock");
  auto listener = faio_test::take(faio::net::unix::unix_listener::bind(context, path, 8));
  const auto endpoint = faio_test::take(listener.local_addr());
  if (endpoint.path() != path)
    co_return false;

  for (const bool configured : {false, true}) {
    auto pending = [&] {
      std::string temporary = path;
      temporary.reserve(128);
      if (!configured)
        return faio::net::unix::unix_stream::connect(std::string_view{temporary}, context);
      auto socket = faio_test::take(faio::net::unix::unix_socket::stream(context));
      faio_test::take(socket.bind(directory.path("client.sock")));
      return std::move(socket).connect(std::string_view{temporary});
    }();
    auto client = faio_test::take(co_await std::move(pending));
    auto accepted = faio_test::take(co_await listener.accept());
    const std::array<char, 4> sent{'u', 'n', 'i', 'x'};
    faio_test::take(co_await client.write_all(sent));
    std::array<char, 4> received{};
    faio_test::take(co_await accepted.first.read_exact(received));
    faio_test::take(co_await accepted.first.write_all(received));
    received.fill(0);
    faio_test::take(co_await client.read_exact(received));
    if (received != sent || faio_test::take(client.peer_addr()) != endpoint)
      co_return false;
  }
  co_return true;
}

faio::task<bool> datagram_strings(const faio_test::temporary_directory& directory) {
  const auto context = faio::io::io_context::current();
  const auto receiver_path = directory.path("receiver.sock");
  auto receiver = faio_test::take(faio::net::unix::unix_datagram::bind(receiver_path, context));
  auto sender =
      faio_test::take(faio::net::unix::unix_datagram::bind(context, directory.path("sender.sock")));
  auto pending = [&] {
    std::string temporary = receiver_path;
    temporary.reserve(128);
    return sender.connect(std::string_view{temporary});
  }();
  faio_test::take(co_await std::move(pending));
  const std::array<char, 4> payload{'u', 'd', 's', '!'};
  faio_test::take(co_await sender.send(payload));
  std::array<char, 4> bytes{};
  const auto received =
      faio_test::take(co_await receiver.recv_from(bytes).set_timeout(std::chrono::seconds{2}));
  if (received.first != payload.size() || bytes != payload)
    co_return false;
  auto owned = [&] {
    auto socket =
        faio_test::take(faio::net::unix::unix_datagram::bind(directory.path("owned.sock")));
    return socket.connect(receiver_path);
  }();
  faio_test::take(co_await std::move(owned));
  co_return true;
}

/** @brief 已排队的原生对端先断开，accept 仍交付 EOF 流且监听器可继续工作。 */
faio::task<bool> disconnected_native_peer(const faio_test::temporary_directory& directory) {
  const auto path = directory.path("disconnected.sock");
  auto listener = faio_test::take(faio::net::unix::unix_listener::bind(path));
  const auto address = faio_test::take(listener.local_addr());
  {
    faio::net::owned_native_socket peer{::socket(AF_UNIX, SOCK_STREAM, 0)};
    if (peer.get() < 0 || ::connect(peer.get(), address.sockaddr(), address.length()) != 0)
      throw std::runtime_error("native Unix peer connection failed");
  }
  // The native peer's RAII owner has closed the connection before accept starts.
  auto disconnected = faio_test::take(co_await listener.accept());
  if (!disconnected.second.is_unnamed() || disconnected.second.to_string() != "(unnamed)")
    co_return false;
  std::array<char, 4> bytes{};
  const auto eof =
      faio_test::take(co_await disconnected.first.read(bytes).set_timeout(std::chrono::seconds{2}));
  if (eof != 0)
    co_return false;

  auto client = faio_test::take(co_await faio::net::unix::unix_stream::connect(path));
  auto accepted = faio_test::take(co_await listener.accept());
  const std::array<char, 4> payload{'n', 'e', 'x', 't'};
  faio_test::take(co_await client.write_all(payload));
  faio_test::take(co_await accepted.first.read_exact(bytes));
  faio_test::take(co_await accepted.first.write_all(bytes));
  bytes.fill(0);
  faio_test::take(co_await client.read_exact(bytes));
  co_return bytes == payload;
}

faio::task<bool> rejected_strings() {
  using namespace std::string_view_literals;
  auto socket = faio_test::take(faio::net::unix::unix_socket::stream());
  auto datagram = faio_test::take(faio::net::unix::unix_datagram::unbound());
  const std::string oversized(512, 'x');
  for (const auto text : {""sv, "/tmp/faio\0ignored"sv, std::string_view{oversized}}) {
    const auto listener = faio::net::unix::unix_listener::bind(text);
    const auto bound = faio::net::unix::unix_datagram::bind(text);
    const auto configured = socket.bind(text);
    const auto stream = co_await faio::net::unix::unix_stream::connect(text);
    const auto connected = co_await datagram.connect(text);
    if (listener || bound || configured || stream || connected || listener.error().value() != EINVAL
        || bound.error().value() != EINVAL || configured.error().value() != EINVAL
        || stream.error().value() != EINVAL || connected.error().value() != EINVAL)
      co_return false;
  }
  co_return true;
}

static_assert(std::is_same_v<decltype(faio::net::unix::unix_listener::bind("/tmp/faio.sock")),
                             faio::expected<faio::net::unix::unix_listener>>);
static_assert(std::is_same_v<decltype(faio::net::unix::unix_stream::connect("/tmp/faio.sock")),
                             faio::task<faio::expected<faio::net::unix::unix_stream>>>);
}  // namespace

TEST(UnixNet, EndpointValues) {
  const faio::net::unix::endpoint unnamed;
  EXPECT_TRUE(unnamed.is_unnamed());
  const auto path = faio::net::unix::endpoint::parse("/tmp/faio-endpoint.sock");
  ASSERT_TRUE(path);
  EXPECT_EQ(path->path(), "/tmp/faio-endpoint.sock");
  EXPECT_EQ(*path, faio::net::unix::endpoint::pathname(path->path()).value());
  const auto abstract = faio::net::unix::endpoint::abstract(std::string_view{"a\0b", 3});
#if defined(__linux__)
  ASSERT_TRUE(abstract);
  EXPECT_TRUE(abstract->is_abstract());
  EXPECT_EQ(abstract->abstract_name(), (std::string_view{"a\0b", 3}));
#else
  ASSERT_FALSE(abstract);
  EXPECT_EQ(abstract.error().value(), ENOTSUP);
#endif
}

TEST(UnixNet, StreamStringsOwnInputAndConfiguredSocket) {
  faio_test::temporary_directory directory{"/tmp"};
  faio::runtime::detail::runtime_context context{faio_test::config()};
  EXPECT_TRUE(context.block_on(stream_strings(directory)));
}

TEST(UnixNet, DatagramStringsOwnInputAndSocketLease) {
  faio_test::temporary_directory directory{"/tmp"};
  faio::runtime::detail::runtime_context context{faio_test::config()};
  EXPECT_TRUE(context.block_on(datagram_strings(directory)));
}

TEST(UnixNet, DisconnectedNativePeerDoesNotBreakListener) {
  faio_test::temporary_directory directory{"/tmp"};
  faio::runtime::detail::runtime_context context{faio_test::config()};
  EXPECT_TRUE(context.block_on(disconnected_native_peer(directory)));
}

TEST(UnixNet, StringInterfacesRejectInvalidPaths) {
  faio::runtime::detail::runtime_context context{faio_test::config()};
  EXPECT_TRUE(context.block_on(rejected_strings()));
  EXPECT_FALSE(faio::net::unix::unix_listener::bind("/tmp/faio\0ignored"));
  EXPECT_FALSE(faio::net::unix::unix_datagram::bind("/tmp/faio\0ignored"));
}
#endif
