/**
 * @file test_stdio.cpp
 * @brief 标准流与格式化的所有权、缓冲、并发及取消行为。
 */
#include "test_helpers.hpp"
#include <faio/stdio/stream.hpp>
#include <gtest/gtest.h>
#include <array>
#include <algorithm>
#include <cerrno>
#include <iterator>
#include <memory>
#include <optional>
#include <tuple>
#include <variant>
#include <chrono>
#include <cstdio>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#if defined(_WIN32)
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {
/** @brief 测试内临时替换标准描述符，退出时始终恢复原描述符。 */
class StreamRedirect {
 public:
  explicit StreamRedirect(std::FILE* stream, std::string_view input = {})
      : stream_(stream), file_(std::fopen((directory_.path() / "stream").string().c_str(), "w+b")) {
    if (!file_)
      throw std::runtime_error("创建标准流测试文件失败");
    if (!input.empty() && std::fwrite(input.data(), 1, input.size(), file_) != input.size()) {
      std::fclose(file_);
      throw std::runtime_error("写入标准流测试输入失败");
    }
    std::rewind(file_);
    std::fflush(stream_);
#if defined(_WIN32)
    destination_ = ::_fileno(stream_);
    previous_ = ::_dup(destination_);
    const auto replaced = previous_ < 0 ? -1 : ::_dup2(::_fileno(file_), destination_);
#else
    destination_ = ::fileno(stream_);
    previous_ = ::dup(destination_);
    const auto replaced = previous_ < 0 ? -1 : ::dup2(::fileno(file_), destination_);
#endif
    if (previous_ < 0 || replaced < 0) {
      if (previous_ >= 0)
        close_descriptor(previous_);
      std::fclose(file_);
      throw std::runtime_error("重定向标准流失败");
    }
    std::clearerr(stream_);
  }

  StreamRedirect(const StreamRedirect&) = delete;
  StreamRedirect& operator=(const StreamRedirect&) = delete;

  ~StreamRedirect() {
    std::fflush(stream_);
#if defined(_WIN32)
    (void)::_dup2(previous_, destination_);
#else
    (void)::dup2(previous_, destination_);
#endif
    close_descriptor(previous_);
    std::clearerr(stream_);
    std::fclose(file_);
  }

  auto contents() -> std::string {
    std::fflush(stream_);
    std::rewind(file_);
    std::string result;
    std::array<char, 4096> bytes{};
    while (const auto count = std::fread(bytes.data(), 1, bytes.size(), file_))
      result.append(bytes.data(), count);
    return result;
  }

 private:
  static void close_descriptor(int descriptor) noexcept {
#if defined(_WIN32)
    (void)::_close(descriptor);
#else
    (void)::close(descriptor);
#endif
  }

  faio_test::TemporaryDirectory directory_;
  std::FILE* stream_;
  std::FILE* file_;
  int destination_{};
  int previous_{-1};
};

/** @brief 已创建的输出任务拥有临时文本，标准流门面不必继续存活。 */
faio::Task<bool> write_temporary() {
  auto pending = faio::stdio::out().write_all(std::string{"owned temporary"});
  faio_test::take(co_await std::move(pending));
  faio_test::take(co_await faio::stdio::out().write_all("\n"));
  auto buffer = faio::io::IoBuffer::copy(std::string_view{"buffer"});
  const auto transfer = faio_test::take(co_await faio::stdio::out().write(std::move(buffer)));
  faio_test::take(co_await faio::stdio::out().flush());
  co_return transfer.bytes_ == 6 && transfer.buffer_.size() == 6;
}

/** @brief read_line 与 read 共享预读字节，并区分空行、末行和 EOF。 */
faio::Task<bool> mixed_reads() {
  auto first_task = faio::stdio::in().read_line();
  const auto first = faio_test::take(co_await std::move(first_task));
  const auto empty = faio_test::take(co_await faio::stdio::in().read_line());
  std::array<char, 2> prefix{};
  const auto count = faio_test::take(co_await faio::stdio::in().read(prefix));
  const auto suffix = faio_test::take(co_await faio::stdio::in().read(faio::io::IoBuffer{8}));
  const auto eof = faio_test::take(co_await faio::stdio::in().read_line());
  co_return first == "first\n" && empty == "\n" && count == 2
      && std::string_view{prefix.data(), prefix.size()} == "la" && suffix.bytes_ == 2
      && std::string_view{suffix.buffer_.data(), suffix.bytes_} == "st" && !eof;
}

/** @brief 已取消或已超时的操作不提交输出。 */
faio::Task<bool> cancelled_output() {
  std::stop_source stop;
  stop.request_stop();
  faio::io::operation_options_t cancelled;
  cancelled.stop_ = stop.get_token();
  const auto first = co_await faio::stdio::out().write_all("cancelled", cancelled);
  faio::io::operation_options_t expired;
  expired.deadline_ = std::chrono::steady_clock::now() - std::chrono::seconds{1};
  const auto second = co_await faio::stdio::out().write_all("expired", expired);
  co_return !first && first.error().value() == ECANCELED && !second
      && second.error().value() == ETIMEDOUT;
}

/** @brief 长度上限立即报错，剩余输入仍保存在共享预读缓冲中。 */
faio::Task<bool> limited_lines() {
  const auto zero = co_await faio::stdio::in().read_line(0);
  const auto limited = co_await faio::stdio::in().read_line(3);
  const auto rest = faio_test::take(co_await faio::stdio::in().read_line());
  const auto eof = faio_test::take(co_await faio::stdio::in().read_line());
  co_return !zero && zero.error().value() == EINVAL && !limited
      && limited.error().value() == EMSGSIZE && limited.error().progress() == 3 && rest == "def\n"
      && !eof;
}

/** @brief 同一输出通道中的并发记录不会逐段交叉。 */
faio::Task<void> concurrent_records() {
  std::vector<faio::Task<faio::Expected<void>>> records;
  for (unsigned index = 0; index != 16; ++index) {
    std::string message(8192, static_cast<char>('a' + index));
    message += '\n';
    records.push_back(faio::stdio::out().write_all(std::move(message)));
  }
  const auto results = co_await faio::join_all(std::move(records));
  for (const auto& result : results)
    if (!result)
      throw std::runtime_error("并发标准输出写入失败");
}
}  // namespace

TEST(Stdio, TemporaryStreamAndOwnedBuffers) {
  bool correct{};
  std::string contents;
  {
    StreamRedirect output{stdout};
    faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
    correct = runtime.block_on(write_temporary());
    contents = output.contents();
  }
  EXPECT_TRUE(correct);
  EXPECT_EQ(contents, "owned temporary\nbuffer");
}

TEST(Stdio, BufferedInputAndEof) {
  bool correct{};
  {
    StreamRedirect input{stdin, "first\n\nlast"};
    faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
    correct = runtime.block_on(mixed_reads());
  }
  EXPECT_TRUE(correct);
}

TEST(Stdio, CancelledAndExpiredOutputDoesNotWrite) {
  bool correct{};
  std::string contents;
  {
    StreamRedirect output{stdout};
    faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
    correct = runtime.block_on(cancelled_output());
    contents = output.contents();
  }
  EXPECT_TRUE(correct);
  EXPECT_TRUE(contents.empty());
}

TEST(Stdio, LineLengthLimitRetainsRemainingInput) {
  bool correct{};
  {
    StreamRedirect input{stdin, "abcdef\n"};
    faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
    correct = runtime.block_on(limited_lines());
  }
  EXPECT_TRUE(correct);
}

TEST(Stdio, ConcurrentRecordsAreWhole) {
  std::string contents;
  {
    StreamRedirect output{stdout};
    faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
    runtime.block_on(concurrent_records());
    contents = output.contents();
  }
  ASSERT_EQ(contents.size(), 16u * 8193);
  std::array<bool, 16> seen{};
  for (std::size_t offset = 0; offset != contents.size(); offset += 8193) {
    const auto letter = contents[offset];
    ASSERT_GE(letter, 'a');
    ASSERT_LE(letter, 'p');
    const auto index = static_cast<unsigned>(letter - 'a');
    EXPECT_FALSE(seen[index]);
    seen[index] = true;
    EXPECT_EQ(contents.substr(offset, 8192), std::string(8192, letter));
    EXPECT_EQ(contents[offset + 8192], '\n');
  }
}

TEST(Stdio, StandardErrorUsesItsOwnChannel) {
  std::string contents;
  {
    StreamRedirect output{stderr};
    faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
    faio_test::take(runtime.block_on(faio::stdio::err().write_all("standard error")));
    contents = output.contents();
  }
  EXPECT_EQ(contents, "standard error");
}

#if !defined(_WIN32)
namespace {
/** @brief 保存并恢复一个进程标准描述符。 */
class DescriptorRestore {
 public:
  explicit DescriptorRestore(int descriptor) : descriptor_(descriptor), saved_(::dup(descriptor)) {
    if (saved_ < 0)
      throw std::runtime_error("保存标准描述符失败");
  }

  ~DescriptorRestore() {
    (void)::dup2(saved_, descriptor_);
    (void)::close(saved_);
  }

  DescriptorRestore(const DescriptorRestore&) = delete;
  DescriptorRestore& operator=(const DescriptorRestore&) = delete;

 private:
  int descriptor_;
  int saved_;
};

/** @brief 读取挂起期间，当前线程运行时仍能推进定时器和其他任务。 */
faio::Task<bool> delayed_input(int write_descriptor, bool& timer_ran) {
  co_await faio::time::sleep(std::chrono::milliseconds{5});
  timer_ran = true;
  co_return ::write(write_descriptor, "x", 1) == 1;
}

faio::Task<bool> read_without_blocking_scheduler(int write_descriptor) {
  bool timer_ran{};
  std::array<char, 16> bytes{};
  auto [read, fed] = co_await faio::join(faio::stdio::in().read(bytes),
                                         delayed_input(write_descriptor, timer_ran));
  co_return read && *read == 1 && bytes[0] == 'x' && fed&& timer_ran;
}
}  // namespace

TEST(Stdio, BlockingReadDoesNotBlockSchedulerOrChangeFlags) {
  int descriptors[2];
  ASSERT_EQ(::pipe(descriptors), 0);
  bool correct{};
  int before{};
  int after{};
  {
    DescriptorRestore restore{STDIN_FILENO};
    ASSERT_GE(::dup2(descriptors[0], STDIN_FILENO), 0);
    before = ::fcntl(STDIN_FILENO, F_GETFL, 0);
    faio::runtime::detail::RuntimeContext runtime{
        faio_test::config(faio::runtime::Mode::CURRENT_THREAD)};
    correct = runtime.block_on(read_without_blocking_scheduler(descriptors[1]));
    after = ::fcntl(STDIN_FILENO, F_GETFL, 0);
  }
  ::close(descriptors[0]);
  ::close(descriptors[1]);
  EXPECT_TRUE(correct);
  EXPECT_EQ(before, after);
}

TEST(Stdio, BrokenPipeReturnsErrorWithoutSignalTermination) {
  int descriptors[2];
  ASSERT_EQ(::pipe(descriptors), 0);
  faio::Expected<void> result;
  {
    std::fflush(stdout);
    DescriptorRestore restore{STDOUT_FILENO};
    ASSERT_GE(::dup2(descriptors[1], STDOUT_FILENO), 0);
    ::close(descriptors[0]);
    ::close(descriptors[1]);
    faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
    result = runtime.block_on(faio::stdio::out().write_all("broken pipe"));
  }
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().value(), EPIPE);
}

TEST(Stdio, RunningWriteDrainsAndReportsCancelledProgress) {
  int descriptors[2];
  ASSERT_EQ(::pipe(descriptors), 0);
  constexpr std::size_t message_size = 1024 * 1024;
  std::size_t received{};
  faio::Expected<void> result;
  {
    std::fflush(stdout);
    DescriptorRestore restore{STDOUT_FILENO};
    ASSERT_GE(::dup2(descriptors[1], STDOUT_FILENO), 0);
    ::close(descriptors[1]);
    std::stop_source stop;
    std::jthread reader{[&] {
      std::array<char, 4096> bytes{};
      while (received != message_size) {
        const auto count = ::read(descriptors[0], bytes.data(), bytes.size());
        if (count < 0 && errno == EINTR)
          continue;
        if (count <= 0)
          return;
        received += static_cast<std::size_t>(count);
        // 收到首批字节证明系统 write 已经开始；取消后继续排空以避免借用内存悬空。
        stop.request_stop();
      }
    }};
    faio::io::operation_options_t options;
    options.stop_ = stop.get_token();
    faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
    result =
        runtime.block_on(faio::stdio::out().write_all(std::string(message_size, 'x'), options));
  }
  ::close(descriptors[0]);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().value(), ECANCELED);
  EXPECT_EQ(result.error().progress(), message_size);
  EXPECT_EQ(received, message_size);
}

#if defined(F_SETNOSIGPIPE) && defined(F_GETNOSIGPIPE)
TEST(Stdio, NativeSignalFlagIsRestoredAfterSuccessfulOutput) {
  std::array<int, 2> after{};
  {
    StreamRedirect output{stdout};
    faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
    for (int enabled = 0; enabled != 2; ++enabled) {
      ASSERT_EQ(::fcntl(STDOUT_FILENO, F_SETNOSIGPIPE, enabled), 0);
      faio_test::take(runtime.block_on(faio::stdio::out().write_all("success")));
      after[static_cast<std::size_t>(enabled)] = ::fcntl(STDOUT_FILENO, F_GETNOSIGPIPE);
    }
  }
  EXPECT_EQ(after[0], 0);
  EXPECT_EQ(after[1], 1);
}

TEST(Stdio, SharedBrokenPipeRestoresBothChannelsAndSignalHandler) {
  int descriptors[2];
  ASSERT_EQ(::pipe(descriptors), 0);
  std::vector<faio::Expected<void>> results;
  int before{};
  int after{};
  int error_after{};
  struct sigaction original{};
  struct sigaction current{};
  ASSERT_EQ(::sigaction(SIGPIPE, nullptr, &original), 0);
  {
    std::fflush(stdout);
    std::fflush(stderr);
    DescriptorRestore restore_output{STDOUT_FILENO};
    DescriptorRestore restore_error{STDERR_FILENO};
    ASSERT_GE(::dup2(descriptors[1], STDOUT_FILENO), 0);
    ASSERT_GE(::dup2(descriptors[1], STDERR_FILENO), 0);
    ::close(descriptors[0]);
    ::close(descriptors[1]);
    before = ::fcntl(STDOUT_FILENO, F_GETNOSIGPIPE);
    ASSERT_GE(before, 0);
    std::vector<faio::Task<faio::Expected<void>>> pending;
    for (int index = 0; index != 32; ++index) {
      pending.push_back(faio::stdio::out().write_all("out"));
      pending.push_back(faio::stdio::err().write_all("err"));
    }
    faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
    results = runtime.block_on(faio::join_all(std::move(pending)));
    after = ::fcntl(STDOUT_FILENO, F_GETNOSIGPIPE);
    error_after = ::fcntl(STDERR_FILENO, F_GETNOSIGPIPE);
  }
  ASSERT_EQ(::sigaction(SIGPIPE, nullptr, &current), 0);
  EXPECT_EQ(original.sa_handler, current.sa_handler);
  EXPECT_EQ(before, after);
  EXPECT_EQ(error_after, after);
  ASSERT_EQ(results.size(), 64);
  for (const auto& result : results) {
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().value(), EPIPE);
  }
}
#endif
#endif

namespace stdio_format_test {
struct native_value_t {
  int value_;
};

struct throwing_value_t {};

struct mutable_value_t {
  int number_;
};

void append_diagnostic(std::string&, const mutable_value_t&) = delete;

struct adl_tuple_t {
  int first_;
  std::optional<int> second_;
};

template <std::size_t I>
decltype(auto) get(const adl_tuple_t& value) {
  if constexpr (I == 0)
    return (value.first_);
  else
    return (value.second_);
}

class MemberTuple {
 public:
  int value_;

  template <std::size_t I>
    requires(I == 0)
  int get() const {
    return value_;
  }
};

/** @brief 单遍范围的 const 迭代仍会消费数据，诊断摘要不能遍历它。 */
class ReadingRange {
 public:
  mutable int position_{};

  class Iterator {
   public:
    using difference_type = std::ptrdiff_t;
    using value_type = std::optional<int>;
    using iterator_concept = std::input_iterator_tag;
    int* position_;

    value_type operator*() const { return *position_; }

    Iterator& operator++() {
      ++*position_;
      return *this;
    }

    void operator++(int) { ++*position_; }

    bool operator==(std::default_sentinel_t) const { return *position_ >= 3; }
  };

  Iterator begin() const { return {&position_}; }

  std::default_sentinel_t end() const { return {}; }
};

/** @brief 诊断摘要不能领取结果或阻塞在同步 get()。 */
class ResultLike {
 public:
  mutable int calls_{};

  int get() const {
    ++calls_;
    throw std::logic_error("get must not be called by formatting");
  }
};

/** @brief 向格式化输出迭代器写入时传播调用方异常。 */
class FailingOutput {
 public:
  using difference_type = std::ptrdiff_t;
  using iterator_category = std::output_iterator_tag;

  FailingOutput& operator*() { return *this; }

  FailingOutput& operator++() { return *this; }

  FailingOutput operator++(int) { return *this; }

  const FailingOutput& operator=(char) const { throw std::runtime_error("output failed"); }
};
}  // namespace stdio_format_test

namespace std {
template <>
struct tuple_size<stdio_format_test::adl_tuple_t> : integral_constant<size_t, 2> {};

template <size_t I>
struct tuple_element<I, stdio_format_test::adl_tuple_t> {
  using type = conditional_t<I == 0, int, optional<int>>;
};

template <>
struct tuple_size<stdio_format_test::MemberTuple> : integral_constant<size_t, 1> {};

template <>
struct tuple_element<0, stdio_format_test::MemberTuple> {
  using type = int;
};

template <>
struct formatter<stdio_format_test::mutable_value_t> final : formatter<int> {
  template <class Context>
  auto format(stdio_format_test::mutable_value_t& value, Context& context) const {
    return formatter<int>::format(value.number_, context);
  }
};

template <>
struct formatter<stdio_format_test::native_value_t> : formatter<int> {
  template <class Context>
  auto format(const stdio_format_test::native_value_t& value, Context& context) const {
    return formatter<int>::format(value.value_, context);
  }
};

template <>
struct formatter<stdio_format_test::throwing_value_t> : formatter<string_view> {
  template <class Context>
  auto format(const stdio_format_test::throwing_value_t&, Context&) const ->
      typename Context::iterator {
    throw runtime_error("format failed");
  }
};
}  // namespace std

namespace {
/** @brief 被格式化的惰性任务只有显式等待时才运行。 */
faio::Task<int> lazy_value(int& starts) {
  ++starts;
  co_return 42;
}

/** @brief 每次只接受两个字节，验证 print_to 正确处理短写。 */
class ShortWriter {
 public:
  std::string output_;

  faio::Task<faio::Expected<std::size_t>> write(std::span<const char> bytes) {
    const auto count = std::min<std::size_t>(bytes.size(), 2);
    output_.append(bytes.data(), count);
    co_return count;
  }
};

/** @brief 首批成功，第二批写入一个字节后报告错误。 */
class FailingWriter {
 public:
  std::string output_;

  faio::Task<faio::Expected<std::size_t>> write(std::span<const char> bytes) {
    if (output_.empty()) {
      const auto count = std::min<std::size_t>(3, bytes.size());
      output_.append(bytes.data(), count);
      co_return count;
    }
    output_.push_back(bytes.front());
    co_return std::unexpected{faio::Error{EIO, 1}};
  }
};
}  // namespace

namespace stdio_format_test {
/** @brief 编译所有资源类型的诊断路径，不需要构造或启动资源。 */
template <class T>
void instantiate_diagnostic(const T& value) {
  (void)faio::stdio::format("{}", value);
  (void)faio::stdio::println("{}", value);
}

template void instantiate_diagnostic(const faio::error_context_t&);
template void instantiate_diagnostic(const faio::io::IoContext&);
template void instantiate_diagnostic(const faio::io::Readiness&);
template void instantiate_diagnostic(const faio::io::operation_options_t&);
template void instantiate_diagnostic(const faio::io::IoBuffer&);
template void instantiate_diagnostic(const faio::io::io_transfer_t&);
template void instantiate_diagnostic(const faio::io::MemoryStream&);
template void instantiate_diagnostic(const faio::net::HostPort&);
template void instantiate_diagnostic(const faio::net::TcpSocket&);
template void instantiate_diagnostic(const faio::net::TcpListener&);
template void instantiate_diagnostic(const faio::net::TcpStream&);
template void instantiate_diagnostic(const faio::net::UdpSocket&);
template void instantiate_diagnostic(const faio::net::datagram_message_t&);
template void instantiate_diagnostic(const faio::fs::File&);
template void instantiate_diagnostic(const faio::fs::FileMetadata&);
template void instantiate_diagnostic(const faio::fs::Permissions&);
template void instantiate_diagnostic(const faio::fs::DirectoryReader&);
template void instantiate_diagnostic(const faio::sync::Mutex&);
template void instantiate_diagnostic(const faio::sync::Semaphore&);
template void instantiate_diagnostic(const faio::sync::Latch&);
template void instantiate_diagnostic(const faio::sync::ConditionVariable&);
template void instantiate_diagnostic(const faio::Task<int>&);
template void instantiate_diagnostic(const faio::TaskOutcome<std::unique_ptr<int>>&);
template void instantiate_diagnostic(const faio::JoinHandle<int>&);
template void instantiate_diagnostic(const faio::SharedTask<int>&);
template void instantiate_diagnostic(const faio::SharedResult<int>&);
template void instantiate_diagnostic(const faio::ConfigBuilder&);
#if !defined(_WIN32)
template void instantiate_diagnostic(const faio::net::unix::UnixStream&);
template void instantiate_diagnostic(const faio::io::unix::AsyncFd<>&);
#endif
#if defined(FAIO_ENABLE_TLS) && FAIO_ENABLE_TLS
template void instantiate_diagnostic(const faio::tls::connection_info_t&);
template void instantiate_diagnostic(const faio::tls::ClientConfig&);
template void instantiate_diagnostic(const faio::tls::TlsStream<faio::net::TcpStream>&);
#endif
#if defined(FAIO_ENABLE_PROCESS) && FAIO_ENABLE_PROCESS
template void instantiate_diagnostic(const faio::process::output_t&);
template void instantiate_diagnostic(const faio::process::Command&);
template void instantiate_diagnostic(const faio::process::Child&);
#endif
}  // namespace stdio_format_test

TEST(StdioFormat, NativeFormattingPreservesSpecifiers) {
  EXPECT_EQ(faio::stdio::format("{:04x} {:.2f} {}", 15, 1.25, "hello"), "000f 1.25 hello");
  EXPECT_EQ(faio::stdio::format("{:04x}", stdio_format_test::native_value_t{42}), "002a");
  EXPECT_EQ(faio::stdio::format("{:>{}}", std::optional<int>{3}, 10), "   some(3)");
}

TEST(StdioFormat, OptionalExpectedAndVariantAreObservedWithoutConsumption) {
  const std::optional<int> empty;
  const std::expected<std::optional<int>, std::string> value{std::in_place, 42};
  const std::expected<int, std::string> failed{std::unexpect, "bad"};
  const std::expected<void, int> completed;
  EXPECT_EQ(faio::stdio::format("{} {} {} {}", empty, value, failed, completed),
            "none ok(some(42)) err(bad) ok()");
  const std::variant<int, std::optional<std::string>> variant{
      std::in_place_index<1>, std::in_place, "text"};
  EXPECT_EQ(faio::stdio::format("{}", variant), "variant(1, some(text))");
  const std::optional<std::unique_ptr<int>> move_only{std::in_place, std::make_unique<int>(7)};
  EXPECT_FALSE(faio::stdio::format("{}", move_only).empty());
  ASSERT_TRUE(move_only && *move_only);
  EXPECT_EQ(**move_only, 7);
}

TEST(StdioFormat, NestedRangesAndTuples) {
  const std::vector<std::optional<int>> range{{1}, {}, {3}};
  EXPECT_EQ(faio::stdio::format("{}", range), "[some(1), none, some(3)]");
  EXPECT_EQ(faio::stdio::format("{}", std::tuple{std::optional<int>{5}, 6}), "(some(5), 6)");
}

TEST(StdioFormat, NativeFormatterPreservesConstRequirements) {
  stdio_format_test::mutable_value_t value{7};
  EXPECT_EQ(faio::stdio::format("{}", value), "7");
  EXPECT_EQ(faio::stdio::format("{:04d}", value), "0007");
  const auto& immutable = value;
  EXPECT_NE(faio::stdio::format("{}", immutable).find("mutable_value"), std::string::npos);
  const std::optional<stdio_format_test::mutable_value_t> nested{value};
  EXPECT_NE(faio::stdio::format("{}", nested).find("some("), std::string::npos);
}

TEST(StdioFormat, CustomTupleAccess) {
  EXPECT_EQ(faio::stdio::format("{}", stdio_format_test::adl_tuple_t{1, 2}), "(1, some(2))");
  EXPECT_EQ(faio::stdio::format("{}", stdio_format_test::MemberTuple{3}), "(3)");
}

TEST(StdioFormat, SinglePassRangesAreNotConsumed) {
  static_assert(std::ranges::input_range<const stdio_format_test::ReadingRange>);
  static_assert(!std::ranges::forward_range<const stdio_format_test::ReadingRange>);
  const stdio_format_test::ReadingRange value;
  EXPECT_NE(faio::stdio::format("{}", value).find("ReadingRange"), std::string::npos);
  EXPECT_EQ(value.position_, 0);
}

TEST(StdioFormat, FaioValuesAndResourcesAreSafeToInspect) {
  const auto address = faio::net::Endpoint::parse("127.0.0.1:8080").value();
  EXPECT_EQ(faio::stdio::format("{}", address), "127.0.0.1:8080");
  EXPECT_NE(faio::stdio::format("{}", faio::Error{EINVAL}).find("error"), std::string::npos);
  faio::io::IoBuffer buffer{16};
  EXPECT_NE(faio::stdio::format("{}", buffer).find("size=0"), std::string::npos);
  int starts{};
  auto task = lazy_value(starts);
  EXPECT_NE(faio::stdio::format("{}", task).find("Task"), std::string::npos);
  EXPECT_EQ(starts, 0);
  stdio_format_test::ResultLike result;
  EXPECT_FALSE(faio::stdio::format("{}", result).empty());
  EXPECT_EQ(result.calls_, 0);
}

TEST(StdioFormat, PrintToOwnsFormattedArgumentsAndHandlesShortWrites) {
  faio::runtime::CurrentThreadRuntime runtime;
  ShortWriter output;
  std::string text = "original";
  auto pending = faio::stdio::println_to(output, "{} {}", text, std::optional<int>{42});
  text = "changed";
  EXPECT_TRUE(runtime.block_on(std::move(pending)));
  EXPECT_EQ(output.output_, "original some(42)\n");
  EXPECT_TRUE(runtime.block_on(faio::stdio::println_to(output)));
  EXPECT_EQ(output.output_, "original some(42)\n\n");
}

TEST(StdioFormat, PrintToPreservesPartialErrorProgress) {
  faio::runtime::CurrentThreadRuntime runtime;
  FailingWriter output;
  const auto result = runtime.block_on(faio::stdio::print_to(output, "{}", "abcdef"));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().value(), EIO);
  EXPECT_EQ(result.error().progress(), 4u);
  EXPECT_EQ(output.output_, "abcd");
}

TEST(StdioFormat, FormattingErrorsAreSynchronous) {
  EXPECT_THROW((void)faio::stdio::print("{}", stdio_format_test::throwing_value_t{}),
               std::runtime_error);
}

TEST(StdioFormat, ExistingFaioFormattersPropagateOutputFailure) {
  auto context = std::make_shared<faio::error_context_t>();
  context->message_.assign(4096, 'x');
  const auto error = faio::Error{EINVAL}.with_context(context);
  EXPECT_THROW(std::format_to(stdio_format_test::FailingOutput{}, "{}", error), std::runtime_error);
  const auto config = faio::ConfigBuilder{}.build();
  EXPECT_THROW(std::format_to(stdio_format_test::FailingOutput{}, "{}", config),
               std::runtime_error);
}
