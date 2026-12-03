/**
 * @file test_log.cpp
 * @brief 日志输出、格式、过滤、文件生命周期与并发配置。
 */
#include "test_support.hpp"
#include <faio/log/logger.hpp>
#include <gtest/gtest.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <latch>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <vector>
#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace log_test {
struct observed_value_t {
  int value_;
  int* calls_;
  bool fail_{};
};
}  // namespace log_test

template <>
struct std::formatter<log_test::observed_value_t> : std::formatter<int> {
  auto format(const log_test::observed_value_t& value, std::format_context& context) const {
    ++*value.calls_;
    if (value.fail_)
      throw std::format_error("formatter failed");
    return std::formatter<int>::format(value.value_, context);
  }
};

namespace {
using namespace faio::log;

#if defined(_WIN32)
constexpr std::string_view line_ending{"\r\n"};
#else
constexpr std::string_view line_ending{"\n"};
#endif

using faio_test::TemporaryDirectory;
using faio_test::read_file;

class CapturedStream {
  static int file_descriptor(std::FILE* file) noexcept {
#if defined(_WIN32)
    return ::_fileno(file);
#else
    return ::fileno(file);
#endif
  }

  static int duplicate(int descriptor) noexcept {
#if defined(_WIN32)
    return ::_dup(descriptor);
#else
    return ::dup(descriptor);
#endif
  }

  static int duplicate_to(int source, int destination) noexcept {
    int result;
    do {
#if defined(_WIN32)
      result = ::_dup2(source, destination);
#else
      result = ::dup2(source, destination);
#endif
    } while (result < 0 && errno == EINTR);
    return result;
  }

  class SavedDescriptor {
   public:
    explicit SavedDescriptor(int descriptor) : descriptor_(duplicate(descriptor)) {
      if (descriptor_ < 0)
        throw std::system_error(errno, std::generic_category(), "duplicate captured stream");
    }

    SavedDescriptor(const SavedDescriptor&) = delete;
    SavedDescriptor& operator=(const SavedDescriptor&) = delete;

    ~SavedDescriptor() {
#if defined(_WIN32)
      (void)::_close(descriptor_);
#else
      (void)::close(descriptor_);
#endif
    }

    int get() const noexcept { return descriptor_; }

   private:
    int descriptor_;
  };

  class FileCloser {
   public:
    void operator()(std::FILE* file) const noexcept { (void)std::fclose(file); }
  };

  using FileOwner = std::unique_ptr<std::FILE, FileCloser>;

  static FileOwner open_capture_file(const std::filesystem::path& path) {
#if defined(_WIN32)
    FileOwner file{::_wfopen(path.c_str(), L"w+b")};
#else
    FileOwner file{std::fopen(path.c_str(), "w+b")};
#endif
    if (!file)
      throw std::system_error(errno, std::generic_category(), "open stream capture");
    return file;
  }

 public:
  explicit CapturedStream(bool standard_output)
      : file_(open_capture_file(directory_.path() / "capture.log")),
        stream_(standard_output ? stdout : stderr),
        descriptor_(file_descriptor(stream_)),
        saved_descriptor_(descriptor_) {
    if (std::fflush(stream_) != 0)
      throw std::system_error(errno, std::generic_category(), "flush captured stream");
    if (duplicate_to(file_descriptor(file_.get()), descriptor_) < 0)
      throw std::system_error(errno, std::generic_category(), "redirect captured stream");
    active_ = true;
  }

  CapturedStream(const CapturedStream&) = delete;
  CapturedStream& operator=(const CapturedStream&) = delete;

  ~CapturedStream() { restore(); }

  auto finish() -> std::string {
    restore();
    file_.reset();
    return read_file(directory_.path() / "capture.log");
  }

 private:
  void restore() noexcept {
    if (!active_)
      return;
    (void)std::fflush(stream_);
    if (duplicate_to(saved_descriptor_.get(), descriptor_) < 0)
      std::terminate();
    active_ = false;
  }

  TemporaryDirectory directory_;
  FileOwner file_;
  std::FILE* stream_;
  int descriptor_;
  SavedDescriptor saved_descriptor_;
  bool active_{};
};

auto file_configuration(const std::filesystem::path& path) -> logger_options_t {
  logger_options_t options;
  options.console_.enabled_ = false;
  options.min_level_ = Level::TRACE;
  options.pattern_ = "%v";
  options.files_.push_back(file_options_t{.path_ = path});
  return options;
}

static_assert(std::is_same_v<decltype(logger()), LoggerType&>);
static_assert(!std::is_copy_constructible_v<LoggerType>);
static_assert(!std::is_move_constructible_v<LoggerType>);
}  // namespace

TEST(Log, DefaultConfiguration) {
  const LoggerType log;
  EXPECT_EQ(log.name(), "faio");
  EXPECT_EQ(log.get_level(), Level::INFO);
  EXPECT_EQ(log.get_flush_level(), Level::WARN);
  EXPECT_FALSE(log.should_log(Level::DEBUG));
  EXPECT_TRUE(log.should_log(Level::INFO));
  EXPECT_TRUE(log.should_log(Level::CRITICAL));
  EXPECT_FALSE(log.should_log(Level::OFF));
}

TEST(Log, ConsoleRoutingAndDisable) {
  logger_options_t options;
  options.pattern_ = "%v";
  options.console_.color_ = ColorMode::NEVER;
  CapturedStream standard_output{true};
  CapturedStream standard_error{false};
  LoggerType log{options};
  log.info("stderr {}", 1);
  log.flush();
  options.console_.stream_ = ConsoleStream::STANDARD_OUTPUT;
  log.configure(options);
  log.warn("stdout {}", 2);
  options.console_.enabled_ = false;
  log.configure(options);
  log.error("disabled");
  log.flush();
  const auto error_text = standard_error.finish();
  const auto output_text = standard_output.finish();
  EXPECT_EQ(error_text, "stderr 1" + std::string{line_ending});
  EXPECT_EQ(output_text, "stdout 2" + std::string{line_ending});
}

TEST(Log, DestinationsHaveIndependentLevelFilters) {
  TemporaryDirectory directory;
  auto options = file_configuration(directory.path() / "all.log");
  options.console_.enabled_ = true;
  options.console_.color_ = ColorMode::NEVER;
  options.console_.min_level_ = Level::ERR;
  options.files_.front().min_level_ = Level::DEBUG;
  options.files_.push_back(
      file_options_t{.path_ = directory.path() / "warnings.log", .min_level_ = Level::WARN});
  CapturedStream standard_error{false};
  LoggerType log{options};
  log.trace("trace");
  log.debug("debug");
  log.info("info");
  log.warn("warn");
  log.error("error");
  log.critical("critical");
  log.log(Level::OFF, "off");
  log.flush();
  const auto console = standard_error.finish();
  const auto eol = std::string{line_ending};
  EXPECT_EQ(console, "error" + eol + "critical" + eol);
  EXPECT_EQ(read_file(directory.path() / "all.log"),
            "debug" + eol + "info" + eol + "warn" + eol + "error" + eol + "critical" + eol);
  EXPECT_EQ(read_file(directory.path() / "warnings.log"),
            "warn" + eol + "error" + eol + "critical" + eol);
}

TEST(Log, PatternFormattingAndRawMessages) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "format.log";
  auto options = file_configuration(path);
  options.name_ = "worker";
  options.pattern_ = "%n|%l|%v";
  LoggerType log{options};
  log.info("value={:04x}", 42);
  log.warn(std::string_view{"literal {}"});
  log.log(Level::ERR, std::string_view{"a\0b", 3});
  log.set_pattern("[%l] %v");
  log.log(Level::DEBUG, "{} + {}", 2, 3);
  log.flush();
  const auto eol = std::string{line_ending};
  const auto expected = "worker|info|value=002a" + eol + "worker|warning|literal {}" + eol
                        + "worker|error|" + std::string{"a\0b", 3} + eol + "[debug] 2 + 3" + eol;
  EXPECT_EQ(read_file(path), expected);
}

TEST(Log, DisabledMessagesDoNotInvokeCustomFormatter) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "formatter.log";
  auto options = file_configuration(path);
  options.min_level_ = Level::INFO;
  LoggerType log{options};
  int calls{};
  EXPECT_NO_THROW(log.debug("{}", log_test::observed_value_t{7, &calls, true}));
  EXPECT_EQ(calls, 0);
  log.info("{:04}", log_test::observed_value_t{7, &calls});
  EXPECT_EQ(calls, 1);
  EXPECT_THROW(log.error("{}", log_test::observed_value_t{9, &calls, true}), std::format_error);
  EXPECT_EQ(calls, 2);
  log.set_level(Level::OFF);
  EXPECT_FALSE(log.should_log(Level::CRITICAL));
  EXPECT_NO_THROW(log.critical("{}", log_test::observed_value_t{1, &calls, true}));
  EXPECT_EQ(calls, 2);
  log.flush();
  EXPECT_EQ(read_file(path), "0007" + std::string{line_ending});
}

TEST(Log, FileAppendAndTruncate) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "file.log";
  const auto eol = std::string{line_ending};
  {
    std::ofstream initial{path, std::ios::binary};
    initial << "existing" << eol;
  }
  auto options = file_configuration(path);
  {
    LoggerType log{options};
    log.info("appended");
    log.flush();
    EXPECT_EQ(read_file(path), "existing" + eol + "appended" + eol);
  }
  options.files_.front().truncate_ = true;
  {
    LoggerType log{options};
    log.info("replacement");
    log.flush();
    EXPECT_EQ(read_file(path), "replacement" + eol);
  }
}

TEST(Log, ReconfigurationFlushesEarlierRecordsBeforeOpeningTheSameFile) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "reconfigured.log";
  auto options = file_configuration(path);
  options.flush_level_ = Level::OFF;
  options.pattern_ = "old:%v";
  LoggerType log{options};
  log.info("first");
  options.pattern_ = "new:%v";
  log.configure(options);
  log.info("second");
  log.flush();
  const auto eol = std::string{line_ending};
  EXPECT_EQ(read_file(path), "old:first" + eol + "new:second" + eol);
}

TEST(Log, FileRotationLimitsRetainedFiles) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "rotating.log";
  auto options = file_configuration(path);
  options.files_.front().max_size_ = 80;
  options.files_.front().max_files_ = 2;
  {
    LoggerType log{options};
    for (int index = 0; index != 20; ++index)
      log.info("record {:02}: abcdefghijklmnop", index);
    log.flush();
  }
  std::size_t files{};
  for (const auto& entry : std::filesystem::directory_iterator{directory.path()}) {
    if (!entry.is_regular_file())
      continue;
    ++files;
    EXPECT_LE(entry.file_size(), 80u);
  }
  EXPECT_GE(files, 2u);
  EXPECT_LE(files, 3u);
  EXPECT_NE(read_file(path).find("record 19:"), std::string::npos);
}

TEST(Log, FlushThresholdMakesEarlierRecordsVisible) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "flush.log";
  LoggerType log{file_configuration(path)};
  log.info("buffered");
  log.warn("warning");
  const auto eol = std::string{line_ending};
  EXPECT_EQ(read_file(path), "buffered" + eol + "warning" + eol);
  log.flush_on(Level::CRITICAL);
  EXPECT_EQ(log.get_flush_level(), Level::CRITICAL);
  log.error("error");
  log.critical("critical");
  EXPECT_EQ(read_file(path), "buffered" + eol + "warning" + eol + "error" + eol + "critical" + eol);
}

TEST(Log, FailedConfigurationPreservesPreviousLogger) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "previous.log";
  auto options = file_configuration(path);
  options.name_ = "previous";
  options.min_level_ = Level::WARN;
  options.pattern_ = "%n:%v";
  LoggerType log{options};
  auto invalid = options;
  invalid.name_ = "replacement";
  invalid.min_level_ = Level::TRACE;
  invalid.flush_level_ = Level::CRITICAL;
  invalid.pattern_ = "new:%v";
  invalid.files_.front().path_ = directory.path();
  EXPECT_THROW(log.configure(invalid), LoggingError);
  EXPECT_THROW((LoggerType{invalid}), LoggingError);
  auto invalid_rotation = options;
  invalid_rotation.files_.front().max_size_ = 80;
  invalid_rotation.files_.front().truncate_ = true;
  EXPECT_THROW(log.configure(invalid_rotation), LoggingError);
  auto invalid_path = options;
  invalid_path.files_.front().path_ = directory.path() / std::string{"bad\0path", 8};
  EXPECT_THROW(log.configure(invalid_path), LoggingError);
  EXPECT_FALSE(std::filesystem::exists(directory.path() / "bad"));
  EXPECT_EQ(log.name(), "previous");
  EXPECT_EQ(log.get_level(), Level::WARN);
  EXPECT_EQ(log.get_flush_level(), Level::WARN);
  log.info("filtered");
  log.error("still usable");
  log.flush();
  EXPECT_EQ(read_file(path), "previous:still usable" + std::string{line_ending});
}

TEST(Log, ConcurrentWritesAndConfigurationKeepWholeRecords) {
  TemporaryDirectory directory;
  const auto path = directory.path() / "concurrent.log";
  auto options = file_configuration(path);
  options.pattern_ = "a:%v";
  options.flush_level_ = Level::OFF;
  LoggerType log{options};
  std::latch start{1};
  std::atomic<unsigned> failures{};
  {
    std::vector<std::jthread> writers;
    for (int worker = 0; worker != 4; ++worker) {
      writers.emplace_back([&, worker] {
        start.wait();
        try {
          for (int record = 0; record != 100; ++record)
            log.info("w{}:{}", worker, record);
        } catch (...) {
          failures.fetch_add(1);
        }
      });
    }
    start.count_down();
    for (int iteration = 0; iteration != 25; ++iteration) {
      options.pattern_ = iteration % 2 == 0 ? "a:%v" : "b:%v";
      EXPECT_NO_THROW(log.configure(options));
    }
  }
  EXPECT_EQ(failures.load(), 0u);
  log.flush();
  std::ifstream input{path};
  std::unordered_set<std::string> records;
  std::array<int, 4> next_record{};
  std::string line;
  std::size_t lines{};
  while (std::getline(input, line)) {
    ++lines;
    ASSERT_TRUE(line.starts_with("a:w") || line.starts_with("b:w")) << line;
    ASSERT_GE(line.size(), 6u);
    const auto worker = line[3] - '0';
    ASSERT_GE(worker, 0);
    ASSERT_LT(worker, 4);
    ASSERT_EQ(line[4], ':');
    int record{};
    const auto parsed = std::from_chars(line.data() + 5, line.data() + line.size(), record);
    ASSERT_EQ(parsed.ec, std::errc{});
    ASSERT_EQ(parsed.ptr, line.data() + line.size());
    EXPECT_EQ(record, next_record[static_cast<std::size_t>(worker)]++);
    records.insert(line.substr(2));
  }
  EXPECT_EQ(lines, 400u);
  EXPECT_EQ(records.size(), 400u);
  for (int worker = 0; worker != 4; ++worker)
    for (int record = 0; record != 100; ++record)
      EXPECT_TRUE(records.contains(std::format("w{}:{}", worker, record)));
}

TEST(Log, DefaultLoggerIsOneLocalStaticObjectAndFreeFunctionsForward) {
  std::array<LoggerType*, 8> instances{};
  {
    std::vector<std::jthread> threads;
    for (std::size_t index = 0; index != instances.size(); ++index)
      threads.emplace_back([&, index] { instances[index] = &logger(); });
  }
  for (const auto* instance : instances)
    EXPECT_EQ(instance, &logger());
  TemporaryDirectory directory;
  const auto path = directory.path() / "default.log";

  class ResetDefault {
   public:
    ~ResetDefault() { configure(logger_options_t{}); }
  } reset;

  configure(file_configuration(path));
  set_level(Level::DEBUG);
  EXPECT_EQ(get_level(), Level::DEBUG);
  EXPECT_EQ(logger().get_level(), Level::DEBUG);
  EXPECT_TRUE(should_log(Level::DEBUG));
  EXPECT_FALSE(should_log(Level::TRACE));
  set_pattern("%l:%v");
  flush_on(Level::ERR);
  EXPECT_EQ(get_flush_level(), Level::ERR);
  trace("filtered");
  debug("{}", 1);
  info("{}", 2);
  warn("{}", 3);
  error("{}", 4);
  critical("{}", 5);
  log(Level::INFO, std::string_view{"raw {}"});
  log(Level::INFO, "checked {}", 6);
  flush();
  const auto eol = std::string{line_ending};
  EXPECT_EQ(read_file(path),
            "debug:1" + eol + "info:2" + eol + "warning:3" + eol + "error:4" + eol + "critical:5"
                + eol + "info:raw {}" + eol + "info:checked 6" + eol);
}
