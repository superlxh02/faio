#include "../test_support.hpp"
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

#if defined(FAIO_USE_HEADERS) && FAIO_USE_HEADERS
#include <faio/log/logger.hpp>
#else
import faio.log;
#endif

namespace {
static_assert(std::is_same_v<decltype(faio::log::logger()), faio::log::LoggerType&>);

class ResetDefaultLogger {
 public:
  ~ResetDefaultLogger() { faio::log::configure(faio::log::logger_options_t{}); }
};
}  // namespace

int main() {
  try {
    faio_test::TemporaryDirectory directory;
    const ResetDefaultLogger reset;
    faio::log::logger_options_t options;
    options.name_ = "contract";
    options.min_level_ = faio::log::Level::DEBUG;
    options.pattern_ = "%n|%l|%v";
    options.console_.enabled_ = false;
    options.console_.stream_ = faio::log::ConsoleStream::STANDARD_OUTPUT;
    options.console_.color_ = faio::log::ColorMode::NEVER;
    options.files_.push_back(faio::log::file_options_t{.path_ = directory.path() / "global.log",
                                                       .truncate_ = true,
                                                       .min_level_ = faio::log::Level::INFO});
    faio::log::configure(options);
    if (faio::log::logger().name() != "contract"
        || faio::log::get_level() != faio::log::Level::DEBUG
        || !faio::log::should_log(faio::log::Level::INFO))
      throw std::runtime_error("default logger configuration failed");
    faio::log::set_level(faio::log::Level::TRACE);
    faio::log::flush_on(faio::log::Level::CRITICAL);
    if (faio::log::get_flush_level() != faio::log::Level::CRITICAL)
      throw std::runtime_error("flush threshold not exported");
    faio::log::trace("trace {}", 1);
    faio::log::debug("debug {}", 2);
    faio::log::info("value {:04}", 42);
    faio::log::warn("warning {}", 3);
    faio::log::error("error {}", 4);
    faio::log::critical("critical {}", 5);
    faio::log::log(faio::log::Level::INFO, std::string_view{"raw {}"});
    faio::log::set_pattern("%v");
    faio::log::log(faio::log::Level::INFO, "checked {}", 6);
    faio::log::flush();
    const auto global = faio_test::read_file(options.files_.front().path_);
    if (global.find("contract|info|value 0042") == std::string::npos
        || global.find("contract|info|raw {}") == std::string::npos
        || global.find("checked 6") == std::string::npos
        || global.find("trace 1") != std::string::npos
        || global.find("debug 2") != std::string::npos)
      throw std::runtime_error("formatted file output failed");

    options.files_.front().path_ = directory.path() / "local.log";
    faio::log::LoggerType local{options};
    local.log(faio::log::Level::INFO, "local {}", 7);
    local.flush();
    if (faio_test::read_file(options.files_.front().path_).find("local 7") == std::string::npos)
      throw std::runtime_error("local logger not exported");
    options.files_.front().path_ = directory.path();
    try {
      local.configure(options);
      throw std::runtime_error("invalid file configuration accepted");
    } catch (const faio::log::LoggingError&) {
      if (local.name() != "contract")
        throw std::runtime_error("failed configuration changed the logger");
    }
  } catch (const std::exception& failure) {
    std::fprintf(stderr, "%s\n", failure.what());
    return 1;
  }
}
