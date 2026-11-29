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
enum class level { trace, debug, info, warn, error, critical, off };

/** @brief 终端输出流。 */
enum class console_stream { standard_output, standard_error };

/** @brief 终端颜色策略。 */
enum class color_mode { automatic, always, never };

/** @brief 终端输出配置，默认启用 stderr 并自动检测颜色。 */
struct console_options {
  bool enabled = true;
  console_stream stream = console_stream::standard_error;
  color_mode color = color_mode::automatic;
  level min_level = level::trace;
};

/** @brief 文件输出配置，max_size 为零时不轮转，否则按字节数轮转。 */
struct file_options {
  std::filesystem::path path;
  bool truncate = false;  ///< 普通文件是否清空；轮转文件不支持此选项。
  std::size_t max_size = 0;
  std::size_t max_files = 3;  ///< 轮转时保留的历史文件数量。
  level min_level = level::trace;
};

/** @brief 日志器配置，终端和多个文件可以同时启用。 */
struct logger_options {
  std::string name = "faio";
  level min_level = level::info;
  std::string pattern = "[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] [%n] [thread %t] %v";
  level flush_level = level::warn;
  console_options console;
  std::vector<file_options> files;
};

/** @brief 日志配置或输出失败。格式化异常使用标准库异常类型。 */
class logging_error : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

/** @brief 独立的同步日志器，配置修改、记录与刷新可以并发调用。 */
class logger_type {
 public:
  logger_type() : logger_type(logger_options{}) {}

  explicit logger_type(const logger_options& options) : backend_(make_backend(options)) {}

  logger_type(const logger_type&) = delete;
  logger_type& operator=(const logger_type&) = delete;
  logger_type(logger_type&&) = delete;
  logger_type& operator=(logger_type&&) = delete;
  ~logger_type() = default;

  /** @brief 完整替换配置；创建输出失败时保留原日志器。 */
  void configure(const logger_options& options) {
    const auto lock = std::lock_guard{mutex_};
    // Drain the old file handles before opening or rotating the same paths.
    flush_backend();
    auto replacement = make_backend(options);
    backend_.swap(replacement);
  }

  void set_level(log::level value) {
    const auto native = to_native(value);
    const auto lock = std::lock_guard{mutex_};
    backend_->set_level(native);
  }

  [[nodiscard]] auto get_level() const -> log::level {
    const auto lock = std::lock_guard{mutex_};
    return from_native(backend_->level());
  }

  /** @brief 查询日志器级别过滤；各输出还会应用自己的 min_level。 */
  [[nodiscard]] auto should_log(log::level value) const -> bool {
    const auto native = to_native(value);
    const auto lock = std::lock_guard{mutex_};
    return value != level::off && backend_->should_log(native);
  }

  /** @brief 设置所有输出的行格式，例如 [%l] %v。 */
  void set_pattern(std::string_view pattern) {
    const auto lock = std::lock_guard{mutex_};
    try {
      backend_->set_pattern(std::string{pattern});
    } catch (const spdlog::spdlog_ex& error) {
      throw logging_error{error.what()};
    }
  }

  /** @brief 达到此级别时刷新所有输出；off 关闭自动刷新。 */
  void flush_on(log::level value) {
    const auto native = to_native(value);
    const auto lock = std::lock_guard{mutex_};
    backend_->flush_on(native);
  }

  [[nodiscard]] auto get_flush_level() const -> log::level {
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
  void log(log::level severity, std::string_view message) {
    const auto native = to_native(severity);
    const auto lock = std::lock_guard{mutex_};
    if (severity == level::off || !backend_->should_log(native))
      return;
    try {
      backend_->log(native, spdlog::string_view_t{message.data(), message.size()});
    } catch (const spdlog::spdlog_ex& error) {
      throw logging_error{error.what()};
    }
  }

  /** @brief 使用标准格式语法；被级别过滤的消息不执行格式化。 */
  template <class... Args>
    requires(sizeof...(Args) > 0)
  void log(log::level severity, std::format_string<Args...> format, Args&&... args) {
    if (should_log(severity))
      log(severity, std::format(format, std::forward<Args>(args)...));
  }

  void trace(std::string_view message) { log(level::trace, message); }

  void debug(std::string_view message) { log(level::debug, message); }

  void info(std::string_view message) { log(level::info, message); }

  void warn(std::string_view message) { log(level::warn, message); }

  void error(std::string_view message) { log(level::error, message); }

  void critical(std::string_view message) { log(level::critical, message); }

  template <class... Args>
    requires(sizeof...(Args) > 0)
  void trace(std::format_string<Args...> format, Args&&... args) {
    log(level::trace, format, std::forward<Args>(args)...);
  }

  template <class... Args>
    requires(sizeof...(Args) > 0)
  void debug(std::format_string<Args...> format, Args&&... args) {
    log(level::debug, format, std::forward<Args>(args)...);
  }

  template <class... Args>
    requires(sizeof...(Args) > 0)
  void info(std::format_string<Args...> format, Args&&... args) {
    log(level::info, format, std::forward<Args>(args)...);
  }

  template <class... Args>
    requires(sizeof...(Args) > 0)
  void warn(std::format_string<Args...> format, Args&&... args) {
    log(level::warn, format, std::forward<Args>(args)...);
  }

  template <class... Args>
    requires(sizeof...(Args) > 0)
  void error(std::format_string<Args...> format, Args&&... args) {
    log(level::error, format, std::forward<Args>(args)...);
  }

  template <class... Args>
    requires(sizeof...(Args) > 0)
  void critical(std::format_string<Args...> format, Args&&... args) {
    log(level::critical, format, std::forward<Args>(args)...);
  }

 private:
  void flush_backend() {
    try {
      backend_->flush();
    } catch (const spdlog::spdlog_ex& error) {
      throw logging_error{error.what()};
    }
  }

  static auto to_native(log::level value) -> spdlog::level::level_enum {
    switch (value) {
      case level::trace:
        return spdlog::level::trace;
      case level::debug:
        return spdlog::level::debug;
      case level::info:
        return spdlog::level::info;
      case level::warn:
        return spdlog::level::warn;
      case level::error:
        return spdlog::level::err;
      case level::critical:
        return spdlog::level::critical;
      case level::off:
        return spdlog::level::off;
    }
    throw logging_error{"invalid log level"};
  }

  static auto from_native(spdlog::level::level_enum value) -> log::level {
    switch (value) {
      case spdlog::level::trace:
        return level::trace;
      case spdlog::level::debug:
        return level::debug;
      case spdlog::level::info:
        return level::info;
      case spdlog::level::warn:
        return level::warn;
      case spdlog::level::err:
        return level::error;
      case spdlog::level::critical:
        return level::critical;
      case spdlog::level::off:
        return level::off;
      default:
        throw logging_error{"invalid log level"};
    }
  }

  static auto to_native(color_mode value) -> spdlog::color_mode {
    switch (value) {
      case color_mode::automatic:
        return spdlog::color_mode::automatic;
      case color_mode::always:
        return spdlog::color_mode::always;
      case color_mode::never:
        return spdlog::color_mode::never;
    }
    throw logging_error{"invalid console color mode"};
  }

  static auto make_backend(const logger_options& options) -> std::unique_ptr<spdlog::logger> {
    // Validate common settings before opening any files.
    const auto min_level = to_native(options.min_level);
    const auto flush_level = to_native(options.flush_level);
    const auto console_level = to_native(options.console.min_level);
    const auto color = to_native(options.console.color);
    if (options.console.stream != console_stream::standard_output
        && options.console.stream != console_stream::standard_error)
      throw logging_error{"invalid console stream"};
    for (const auto& file : options.files) {
      (void)to_native(file.min_level);
      if (file.path.empty())
        throw logging_error{"log file path must not be empty"};
      if (file.path.native().find(std::filesystem::path::value_type{})
          != std::filesystem::path::string_type::npos)
        throw logging_error{"log file path must not contain a null character"};
      if (file.max_size != 0 && file.truncate)
        throw logging_error{"truncate is not supported for rotating log files"};
    }

    try {
      std::vector<spdlog::sink_ptr> sinks;
      if (options.console.enabled) {
        spdlog::sink_ptr sink;
        if (options.console.stream == console_stream::standard_output)
          sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>(color);
        else
          sink = std::make_shared<spdlog::sinks::stderr_color_sink_mt>(color);
        sink->set_level(console_level);
        sinks.push_back(std::move(sink));
      }
      for (const auto& file : options.files) {
#if defined(SPDLOG_WCHAR_FILENAMES)
        const auto path = file.path.wstring();
#else
        const auto path = file.path.string();
#endif
        spdlog::sink_ptr sink;
        if (file.max_size == 0)
          sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path, file.truncate);
        else
          sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
              path, file.max_size, file.max_files);
        sink->set_level(to_native(file.min_level));
        sinks.push_back(std::move(sink));
      }
      auto result = std::make_unique<spdlog::logger>(options.name, sinks.begin(), sinks.end());
      result->set_pattern(options.pattern);
      result->set_level(min_level);
      result->flush_on(flush_level);
      result->set_error_handler([](const std::string& message) { throw logging_error{message}; });
      return result;
    } catch (const spdlog::spdlog_ex& error) {
      throw logging_error{error.what()};
    }
  }

  mutable std::mutex mutex_;
  std::unique_ptr<spdlog::logger> backend_;
};

/** @brief 返回 common 单例工具持有的局部静态日志器。 */
[[nodiscard]] inline auto logger() -> logger_type& {
  return faio::util::singleton<logger_type>::instance();
}

inline void configure(const logger_options& options) {
  logger().configure(options);
}

inline void set_level(level value) {
  logger().set_level(value);
}

[[nodiscard]] inline auto get_level() -> level {
  return logger().get_level();
}

[[nodiscard]] inline auto should_log(level value) -> bool {
  return logger().should_log(value);
}

inline void set_pattern(std::string_view pattern) {
  logger().set_pattern(pattern);
}

inline void flush_on(level value) {
  logger().flush_on(value);
}

[[nodiscard]] inline auto get_flush_level() -> level {
  return logger().get_flush_level();
}

inline void flush() {
  logger().flush();
}

inline void log(level severity, std::string_view message) {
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
void log(level severity, std::format_string<Args...> format, Args&&... args) {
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
