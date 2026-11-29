/**
 * @file test_log.cpp
 * @brief 日志输出、格式、过滤、文件生命周期与并发配置。
 */
#include "test_support.hpp"
#include <faio/log/logger.hpp>
#include <gtest/gtest.h>
#include <array>
#include <atomic>
#include <charconv>
#include <filesystem>
#include <format>
#include <fstream>
#include <latch>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <vector>

namespace log_test {
struct observed_value {
  int value;
  int* calls;
  bool fail{};
};
}  // namespace log_test

template <>
struct std::formatter<log_test::observed_value> : std::formatter<int> {
  auto format(const log_test::observed_value& value, std::format_context& context) const {
    ++*value.calls;
    if (value.fail)
      throw std::format_error("formatter failed");
    return std::formatter<int>::format(value.value, context);
  }
};

namespace {
using namespace faio::log;

#if defined(_WIN32)
constexpr std::string_view line_ending{"\r\n"};
#else
constexpr std::string_view line_ending{"\n"};
#endif

using faio_test::temporary_directory;
using faio_test::read_file;

class captured_stream {
 public:
  explicit captured_stream(bool standard_output) : standard_output_(standard_output) {
    if (standard_output_)
      testing::internal::CaptureStdout();
    else
      testing::internal::CaptureStderr();
  }

  captured_stream(const captured_stream&) = delete;
  captured_stream& operator=(const captured_stream&) = delete;

  ~captured_stream() {
    if (active_)
      (void)finish();
  }

  auto finish() -> std::string {
    active_ = false;
    return standard_output_ ? testing::internal::GetCapturedStdout()
                            : testing::internal::GetCapturedStderr();
  }

 private:
  bool standard_output_;
  bool active_{true};
};

auto file_configuration(const std::filesystem::path& path) -> logger_options {
  logger_options options;
  options.console.enabled = false;
  options.min_level = level::trace;
  options.pattern = "%v";
  options.files.push_back(file_options{.path = path});
  return options;
}

static_assert(std::is_same_v<decltype(logger()), logger_type&>);
static_assert(!std::is_copy_constructible_v<logger_type>);
static_assert(!std::is_move_constructible_v<logger_type>);
}  // namespace

TEST(Log, DefaultConfiguration) {
  const logger_type log;
  EXPECT_EQ(log.name(), "faio");
  EXPECT_EQ(log.get_level(), level::info);
  EXPECT_EQ(log.get_flush_level(), level::warn);
  EXPECT_FALSE(log.should_log(level::debug));
  EXPECT_TRUE(log.should_log(level::info));
  EXPECT_TRUE(log.should_log(level::critical));
  EXPECT_FALSE(log.should_log(level::off));
}

TEST(Log, ConsoleRoutingAndDisable) {
  logger_options options;
  options.pattern = "%v";
  options.console.color = color_mode::never;
  captured_stream standard_output{true};
  captured_stream standard_error{false};
  logger_type log{options};
  log.info("stderr {}", 1);
  log.flush();
  options.console.stream = console_stream::standard_output;
  log.configure(options);
  log.warn("stdout {}", 2);
  options.console.enabled = false;
  log.configure(options);
  log.error("disabled");
  log.flush();
  const auto error_text = standard_error.finish();
  const auto output_text = standard_output.finish();
  EXPECT_EQ(error_text, "stderr 1" + std::string{line_ending});
  EXPECT_EQ(output_text, "stdout 2" + std::string{line_ending});
}

TEST(Log, DestinationsHaveIndependentLevelFilters) {
  temporary_directory directory;
  auto options = file_configuration(directory.path() / "all.log");
  options.console.enabled = true;
  options.console.color = color_mode::never;
  options.console.min_level = level::error;
  options.files.front().min_level = level::debug;
  options.files.push_back(
      file_options{.path = directory.path() / "warnings.log", .min_level = level::warn});
  captured_stream standard_error{false};
  logger_type log{options};
  log.trace("trace");
  log.debug("debug");
  log.info("info");
  log.warn("warn");
  log.error("error");
  log.critical("critical");
  log.log(level::off, "off");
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
  temporary_directory directory;
  const auto path = directory.path() / "format.log";
  auto options = file_configuration(path);
  options.name = "worker";
  options.pattern = "%n|%l|%v";
  logger_type log{options};
  log.info("value={:04x}", 42);
  log.warn(std::string_view{"literal {}"});
  log.log(level::error, std::string_view{"a\0b", 3});
  log.set_pattern("[%l] %v");
  log.log(level::debug, "{} + {}", 2, 3);
  log.flush();
  const auto eol = std::string{line_ending};
  const auto expected = "worker|info|value=002a" + eol + "worker|warning|literal {}" + eol
                        + "worker|error|" + std::string{"a\0b", 3} + eol + "[debug] 2 + 3" + eol;
  EXPECT_EQ(read_file(path), expected);
}

TEST(Log, DisabledMessagesDoNotInvokeCustomFormatter) {
  temporary_directory directory;
  const auto path = directory.path() / "formatter.log";
  auto options = file_configuration(path);
  options.min_level = level::info;
  logger_type log{options};
  int calls{};
  EXPECT_NO_THROW(log.debug("{}", log_test::observed_value{7, &calls, true}));
  EXPECT_EQ(calls, 0);
  log.info("{:04}", log_test::observed_value{7, &calls});
  EXPECT_EQ(calls, 1);
  EXPECT_THROW(log.error("{}", log_test::observed_value{9, &calls, true}), std::format_error);
  EXPECT_EQ(calls, 2);
  log.set_level(level::off);
  EXPECT_FALSE(log.should_log(level::critical));
  EXPECT_NO_THROW(log.critical("{}", log_test::observed_value{1, &calls, true}));
  EXPECT_EQ(calls, 2);
  log.flush();
  EXPECT_EQ(read_file(path), "0007" + std::string{line_ending});
}

TEST(Log, FileAppendAndTruncate) {
  temporary_directory directory;
  const auto path = directory.path() / "file.log";
  const auto eol = std::string{line_ending};
  {
    std::ofstream initial{path, std::ios::binary};
    initial << "existing" << eol;
  }
  auto options = file_configuration(path);
  {
    logger_type log{options};
    log.info("appended");
    log.flush();
    EXPECT_EQ(read_file(path), "existing" + eol + "appended" + eol);
  }
  options.files.front().truncate = true;
  {
    logger_type log{options};
    log.info("replacement");
    log.flush();
    EXPECT_EQ(read_file(path), "replacement" + eol);
  }
}

TEST(Log, ReconfigurationFlushesEarlierRecordsBeforeOpeningTheSameFile) {
  temporary_directory directory;
  const auto path = directory.path() / "reconfigured.log";
  auto options = file_configuration(path);
  options.flush_level = level::off;
  options.pattern = "old:%v";
  logger_type log{options};
  log.info("first");
  options.pattern = "new:%v";
  log.configure(options);
  log.info("second");
  log.flush();
  const auto eol = std::string{line_ending};
  EXPECT_EQ(read_file(path), "old:first" + eol + "new:second" + eol);
}

TEST(Log, FileRotationLimitsRetainedFiles) {
  temporary_directory directory;
  const auto path = directory.path() / "rotating.log";
  auto options = file_configuration(path);
  options.files.front().max_size = 80;
  options.files.front().max_files = 2;
  {
    logger_type log{options};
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
  temporary_directory directory;
  const auto path = directory.path() / "flush.log";
  logger_type log{file_configuration(path)};
  log.info("buffered");
  log.warn("warning");
  const auto eol = std::string{line_ending};
  EXPECT_EQ(read_file(path), "buffered" + eol + "warning" + eol);
  log.flush_on(level::critical);
  EXPECT_EQ(log.get_flush_level(), level::critical);
  log.error("error");
  log.critical("critical");
  EXPECT_EQ(read_file(path), "buffered" + eol + "warning" + eol + "error" + eol + "critical" + eol);
}

TEST(Log, FailedConfigurationPreservesPreviousLogger) {
  temporary_directory directory;
  const auto path = directory.path() / "previous.log";
  auto options = file_configuration(path);
  options.name = "previous";
  options.min_level = level::warn;
  options.pattern = "%n:%v";
  logger_type log{options};
  auto invalid = options;
  invalid.name = "replacement";
  invalid.min_level = level::trace;
  invalid.flush_level = level::critical;
  invalid.pattern = "new:%v";
  invalid.files.front().path = directory.path();
  EXPECT_THROW(log.configure(invalid), logging_error);
  EXPECT_THROW((logger_type{invalid}), logging_error);
  auto invalid_rotation = options;
  invalid_rotation.files.front().max_size = 80;
  invalid_rotation.files.front().truncate = true;
  EXPECT_THROW(log.configure(invalid_rotation), logging_error);
  auto invalid_path = options;
  invalid_path.files.front().path = directory.path() / std::string{"bad\0path", 8};
  EXPECT_THROW(log.configure(invalid_path), logging_error);
  EXPECT_FALSE(std::filesystem::exists(directory.path() / "bad"));
  EXPECT_EQ(log.name(), "previous");
  EXPECT_EQ(log.get_level(), level::warn);
  EXPECT_EQ(log.get_flush_level(), level::warn);
  log.info("filtered");
  log.error("still usable");
  log.flush();
  EXPECT_EQ(read_file(path), "previous:still usable" + std::string{line_ending});
}

TEST(Log, ConcurrentWritesAndConfigurationKeepWholeRecords) {
  temporary_directory directory;
  const auto path = directory.path() / "concurrent.log";
  auto options = file_configuration(path);
  options.pattern = "a:%v";
  options.flush_level = level::off;
  logger_type log{options};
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
      options.pattern = iteration % 2 == 0 ? "a:%v" : "b:%v";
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
  std::array<logger_type*, 8> instances{};
  {
    std::vector<std::jthread> threads;
    for (std::size_t index = 0; index != instances.size(); ++index)
      threads.emplace_back([&, index] { instances[index] = &logger(); });
  }
  for (const auto* instance : instances)
    EXPECT_EQ(instance, &logger());
  temporary_directory directory;
  const auto path = directory.path() / "default.log";

  struct reset_default {
    ~reset_default() { configure(logger_options{}); }
  } reset;

  configure(file_configuration(path));
  set_level(level::debug);
  EXPECT_EQ(get_level(), level::debug);
  EXPECT_EQ(logger().get_level(), level::debug);
  EXPECT_TRUE(should_log(level::debug));
  EXPECT_FALSE(should_log(level::trace));
  set_pattern("%l:%v");
  flush_on(level::error);
  EXPECT_EQ(get_flush_level(), level::error);
  trace("filtered");
  debug("{}", 1);
  info("{}", 2);
  warn("{}", 3);
  error("{}", 4);
  critical("{}", 5);
  log(level::info, std::string_view{"raw {}"});
  log(level::info, "checked {}", 6);
  flush();
  const auto eol = std::string{line_ending};
  EXPECT_EQ(read_file(path),
            "debug:1" + eol + "info:2" + eol + "warning:3" + eol + "error:4" + eol + "critical:5"
                + eol + "info:raw {}" + eol + "info:checked 6" + eol);
}
