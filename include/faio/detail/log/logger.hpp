/**
 * @file faio/detail/log/logger.hpp
 * @brief 同步、线程安全的终端与文件日志。
 */
#ifndef FAIO_DETAIL_LOG_LOGGER_HPP
#define FAIO_DETAIL_LOG_LOGGER_HPP

#include "faio/detail/common/util/singleton.hpp"
#include <cstddef>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <spdlog/common.h>
#include <spdlog/logger.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace faio::log {
/** @brief 日志严重程度，off 禁用输出。 */
enum class Level { TRACE, DEBUG, INFO, WARN, ERR, CRITICAL, OFF };

/** @brief 终端输出流。 */
enum class ConsoleStream { STANDARD_OUTPUT, STANDARD_ERROR };

/** @brief 终端颜色策略。 */
enum class ColorMode { AUTOMATIC, ALWAYS, NEVER };

/** @brief 终端输出配置，默认启用 stderr 并自动检测颜色。 */
struct console_options_t {
 public:
  bool enabled_ = true;
  ConsoleStream stream_ = ConsoleStream::STANDARD_ERROR;
  ColorMode color_ = ColorMode::AUTOMATIC;
  Level min_level_ = Level::TRACE;
};

/** @brief 文件输出配置，max_size 为零时不轮转，否则按字节数轮转。 */
struct file_options_t {
 public:
  std::filesystem::path path_;
  bool truncate_ = false;  ///< 普通文件是否清空；轮转文件不支持此选项。
  std::size_t max_size_ = 0;
  std::size_t max_files_ = 3;  ///< 轮转时保留的历史文件数量。
  Level min_level_ = Level::TRACE;
};

/** @brief 日志器配置，终端和多个文件可以同时启用。 */
struct logger_options_t {
 public:
  std::string name_ = "faio";
  Level min_level_ = Level::INFO;
  std::string pattern_ = "[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] [%n] [thread %t] %v";
  Level flush_level_ = Level::WARN;
  console_options_t console_;
  std::vector<file_options_t> files_;
};

/** @brief 日志配置或输出失败。格式化异常使用标准库异常类型。 */
class LoggingError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

/** @brief 独立的同步日志器，配置修改、记录与刷新可以并发调用。 */
class LoggerType {
 public:
  LoggerType() : LoggerType(logger_options_t{}) {}

  explicit LoggerType(const logger_options_t& options) : backend_(make_backend(options)) {}

  LoggerType(const LoggerType&) = delete;
  LoggerType& operator=(const LoggerType&) = delete;
  LoggerType(LoggerType&&) = delete;
  LoggerType& operator=(LoggerType&&) = delete;
  ~LoggerType() = default;

  /** @brief 完整替换配置；创建输出失败时保留原日志器。 */
  void configure(const logger_options_t& options) {
    const auto lock = std::lock_guard{mutex_};
    // Drain the old file handles before opening or rotating the same paths.
    flush_backend();
    auto replacement = make_backend(options);
    backend_.swap(replacement);
  }

  void set_level(log::Level value) {
    const auto native = to_native(value);
    const auto lock = std::lock_guard{mutex_};
    backend_->set_level(native);
  }

  [[nodiscard]] auto get_level() const -> log::Level {
    const auto lock = std::lock_guard{mutex_};
    return from_native(backend_->level());
  }

  /** @brief 查询日志器级别过滤；各输出还会应用自己的 min_level。 */
  [[nodiscard]] auto should_log(log::Level value) const -> bool {
    const auto native = to_native(value);
    const auto lock = std::lock_guard{mutex_};
    return value != Level::OFF && backend_->should_log(native);
  }

  /** @brief 设置所有输出的行格式，例如 [%l] %v。 */
  void set_pattern(std::string_view pattern) {
    const auto lock = std::lock_guard{mutex_};
    try {
      backend_->set_pattern(std::string{pattern});
    } catch (const spdlog::spdlog_ex& error) {
      throw LoggingError{error.what()};
    }
  }

  /** @brief 达到此级别时刷新所有输出；off 关闭自动刷新。 */
  void flush_on(log::Level value) {
    const auto native = to_native(value);
    const auto lock = std::lock_guard{mutex_};
    backend_->flush_on(native);
  }

  [[nodiscard]] auto get_flush_level() const -> log::Level {
    const auto lock = std::lock_guard{mutex_};
    return from_native(backend_->flush_level());
  }

  void flush() {
    const auto lock = std::lock_guard{mutex_};
    flush_backend();
  }

  [[nodiscard]] auto name() const -> std::string {
    const auto lock = std::lock_guard{mutex_};
    return backend_->name();
  }

  /** @brief 原样记录文本，不解析文本中的花括号。 */
  void log(log::Level severity, std::string_view message) {
    const auto native = to_native(severity);
    const auto lock = std::lock_guard{mutex_};
    if (severity == Level::OFF || !backend_->should_log(native))
      return;
    try {
      backend_->log(native, spdlog::string_view_t{message.data(), message.size()});
    } catch (const spdlog::spdlog_ex& error) {
      throw LoggingError{error.what()};
    }
  }

  /** @brief 使用标准格式语法；被级别过滤的消息不执行格式化。 */
  template <class... Args>
    requires(sizeof...(Args) > 0)
  void log(log::Level severity, std::format_string<Args...> format, Args&&... args) {
    if (should_log(severity))
      log(severity, std::format(format, std::forward<Args>(args)...));
  }

  void trace(std::string_view message) { log(Level::TRACE, message); }

  void debug(std::string_view message) { log(Level::DEBUG, message); }

  void info(std::string_view message) { log(Level::INFO, message); }

  void warn(std::string_view message) { log(Level::WARN, message); }

  void error(std::string_view message) { log(Level::ERR, message); }

  void critical(std::string_view message) { log(Level::CRITICAL, message); }

  template <class... Args>
    requires(sizeof...(Args) > 0)
  void trace(std::format_string<Args...> format, Args&&... args) {
    log(Level::TRACE, format, std::forward<Args>(args)...);
  }

  template <class... Args>
    requires(sizeof...(Args) > 0)
  void debug(std::format_string<Args...> format, Args&&... args) {
    log(Level::DEBUG, format, std::forward<Args>(args)...);
  }

  template <class... Args>
    requires(sizeof...(Args) > 0)
  void info(std::format_string<Args...> format, Args&&... args) {
    log(Level::INFO, format, std::forward<Args>(args)...);
  }

  template <class... Args>
    requires(sizeof...(Args) > 0)
  void warn(std::format_string<Args...> format, Args&&... args) {
    log(Level::WARN, format, std::forward<Args>(args)...);
  }

  template <class... Args>
    requires(sizeof...(Args) > 0)
  void error(std::format_string<Args...> format, Args&&... args) {
    log(Level::ERR, format, std::forward<Args>(args)...);
  }

  template <class... Args>
    requires(sizeof...(Args) > 0)
  void critical(std::format_string<Args...> format, Args&&... args) {
    log(Level::CRITICAL, format, std::forward<Args>(args)...);
  }

 private:
  void flush_backend() {
    try {
      backend_->flush();
    } catch (const spdlog::spdlog_ex& error) {
      throw LoggingError{error.what()};
    }
  }

  static auto to_native(log::Level value) -> spdlog::level::level_enum {
    switch (value) {
      case Level::TRACE:
        return spdlog::level::trace;
      case Level::DEBUG:
        return spdlog::level::debug;
      case Level::INFO:
        return spdlog::level::info;
      case Level::WARN:
        return spdlog::level::warn;
      case Level::ERR:
        return spdlog::level::err;
      case Level::CRITICAL:
        return spdlog::level::critical;
      case Level::OFF:
        return spdlog::level::off;
    }
    throw LoggingError{"invalid log level"};
  }

  static auto from_native(spdlog::level::level_enum value) -> log::Level {
    switch (value) {
      case spdlog::level::trace:
        return Level::TRACE;
      case spdlog::level::debug:
        return Level::DEBUG;
      case spdlog::level::info:
        return Level::INFO;
      case spdlog::level::warn:
        return Level::WARN;
      case spdlog::level::err:
        return Level::ERR;
      case spdlog::level::critical:
        return Level::CRITICAL;
      case spdlog::level::off:
        return Level::OFF;
      default:
        throw LoggingError{"invalid log level"};
    }
  }

  static auto to_native(ColorMode value) -> spdlog::color_mode {
    switch (value) {
      case ColorMode::AUTOMATIC:
        return spdlog::color_mode::automatic;
      case ColorMode::ALWAYS:
        return spdlog::color_mode::always;
      case ColorMode::NEVER:
        return spdlog::color_mode::never;
    }
    throw LoggingError{"invalid console color mode"};
  }

  static auto make_backend(const logger_options_t& options) -> std::unique_ptr<spdlog::logger> {
    // Validate common settings before opening any files.
    const auto min_level = to_native(options.min_level_);
    const auto flush_level = to_native(options.flush_level_);
    const auto console_level = to_native(options.console_.min_level_);
    const auto color = to_native(options.console_.color_);
    if (options.console_.stream_ != ConsoleStream::STANDARD_OUTPUT
        && options.console_.stream_ != ConsoleStream::STANDARD_ERROR)
      throw LoggingError{"invalid console stream"};
    for (const auto& file : options.files_) {
      (void)to_native(file.min_level_);
      if (file.path_.empty())
        throw LoggingError{"log file path must not be empty"};
      if (file.path_.native().find(std::filesystem::path::value_type{})
          != std::filesystem::path::string_type::npos)
        throw LoggingError{"log file path must not contain a null character"};
      if (file.max_size_ != 0 && file.truncate_)
        throw LoggingError{"truncate is not supported for rotating log files"};
    }

    try {
      std::vector<spdlog::sink_ptr> sinks;
      if (options.console_.enabled_) {
        spdlog::sink_ptr sink;
        if (options.console_.stream_ == ConsoleStream::STANDARD_OUTPUT)
          sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>(color);
        else
          sink = std::make_shared<spdlog::sinks::stderr_color_sink_mt>(color);
        sink->set_level(console_level);
        sinks.push_back(std::move(sink));
      }
      for (const auto& file : options.files_) {
#if defined(SPDLOG_WCHAR_FILENAMES)
        const auto path = file.path.wstring();
#else
        const auto path = file.path_.string();
#endif
        spdlog::sink_ptr sink;
        if (file.max_size_ == 0)
          sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path, file.truncate_);
        else
          sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
              path, file.max_size_, file.max_files_);
        sink->set_level(to_native(file.min_level_));
        sinks.push_back(std::move(sink));
      }
      auto result = std::make_unique<spdlog::logger>(options.name_, sinks.begin(), sinks.end());
      result->set_pattern(options.pattern_);
      result->set_level(min_level);
      result->flush_on(flush_level);
      result->set_error_handler([](const std::string& message) { throw LoggingError{message}; });
      return result;
    } catch (const spdlog::spdlog_ex& error) {
      throw LoggingError{error.what()};
    }
  }

  mutable std::mutex mutex_;
  std::unique_ptr<spdlog::logger> backend_;
};

/** @brief 返回 common 单例工具持有的局部静态日志器。 */
[[nodiscard]] inline auto logger() -> LoggerType& {
  return faio::util::Singleton<LoggerType>::instance();
}

inline void configure(const logger_options_t& options) {
  logger().configure(options);
}

inline void set_level(Level value) {
  logger().set_level(value);
}

[[nodiscard]] inline auto get_level() -> Level {
  return logger().get_level();
}

[[nodiscard]] inline auto should_log(Level value) -> bool {
  return logger().should_log(value);
}

inline void set_pattern(std::string_view pattern) {
  logger().set_pattern(pattern);
}

inline void flush_on(Level value) {
  logger().flush_on(value);
}

[[nodiscard]] inline auto get_flush_level() -> Level {
  return logger().get_flush_level();
}

inline void flush() {
  logger().flush();
}

inline void log(Level severity, std::string_view message) {
  logger().log(severity, message);
}

inline void trace(std::string_view message) {
  logger().trace(message);
}

inline void debug(std::string_view message) {
  logger().debug(message);
}

inline void info(std::string_view message) {
  logger().info(message);
}

inline void warn(std::string_view message) {
  logger().warn(message);
}

inline void error(std::string_view message) {
  logger().error(message);
}

inline void critical(std::string_view message) {
  logger().critical(message);
}

template <class... Args>
  requires(sizeof...(Args) > 0)
void log(Level severity, std::format_string<Args...> format, Args&&... args) {
  logger().log(severity, format, std::forward<Args>(args)...);
}

template <class... Args>
  requires(sizeof...(Args) > 0)
void trace(std::format_string<Args...> format, Args&&... args) {
  logger().trace(format, std::forward<Args>(args)...);
}

template <class... Args>
  requires(sizeof...(Args) > 0)
void debug(std::format_string<Args...> format, Args&&... args) {
  logger().debug(format, std::forward<Args>(args)...);
}

template <class... Args>
  requires(sizeof...(Args) > 0)
void info(std::format_string<Args...> format, Args&&... args) {
  logger().info(format, std::forward<Args>(args)...);
}

template <class... Args>
  requires(sizeof...(Args) > 0)
void warn(std::format_string<Args...> format, Args&&... args) {
  logger().warn(format, std::forward<Args>(args)...);
}

template <class... Args>
  requires(sizeof...(Args) > 0)
void error(std::format_string<Args...> format, Args&&... args) {
  logger().error(format, std::forward<Args>(args)...);
}

template <class... Args>
  requires(sizeof...(Args) > 0)
void critical(std::format_string<Args...> format, Args&&... args) {
  logger().critical(format, std::forward<Args>(args)...);
}
}  // namespace faio::log
#endif
