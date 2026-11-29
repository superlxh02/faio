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
static_assert(std::is_same_v<decltype(faio::log::logger()), faio::log::logger_type&>);

struct reset_default_logger {
  ~reset_default_logger() { faio::log::configure(faio::log::logger_options{}); }
};
}  // namespace

int main() {
  try {
    faio_test::temporary_directory directory;
    const reset_default_logger reset;
    faio::log::logger_options options;
    options.name = "contract";
    options.min_level = faio::log::level::debug;
    options.pattern = "%n|%l|%v";
    options.console.enabled = false;
    options.console.stream = faio::log::console_stream::standard_output;
    options.console.color = faio::log::color_mode::never;
    options.files.push_back(faio::log::file_options{.path = directory.path() / "global.log",
                                                    .truncate = true,
                                                    .min_level = faio::log::level::info});
    faio::log::configure(options);
    if (faio::log::logger().name() != "contract"
        || faio::log::get_level() != faio::log::level::debug
        || !faio::log::should_log(faio::log::level::info))
      throw std::runtime_error("default logger configuration failed");
    faio::log::set_level(faio::log::level::trace);
    faio::log::flush_on(faio::log::level::critical);
    if (faio::log::get_flush_level() != faio::log::level::critical)
      throw std::runtime_error("flush threshold not exported");
    faio::log::trace("trace {}", 1);
    faio::log::debug("debug {}", 2);
    faio::log::info("value {:04}", 42);
    faio::log::warn("warning {}", 3);
    faio::log::error("error {}", 4);
    faio::log::critical("critical {}", 5);
    faio::log::log(faio::log::level::info, std::string_view{"raw {}"});
    faio::log::set_pattern("%v");
    faio::log::log(faio::log::level::info, "checked {}", 6);
    faio::log::flush();
    const auto global = faio_test::read_file(options.files.front().path);
    if (global.find("contract|info|value 0042") == std::string::npos
        || global.find("contract|info|raw {}") == std::string::npos
        || global.find("checked 6") == std::string::npos
        || global.find("trace 1") != std::string::npos
        || global.find("debug 2") != std::string::npos)
      throw std::runtime_error("formatted file output failed");

    options.files.front().path = directory.path() / "local.log";
    faio::log::logger_type local{options};
    local.log(faio::log::level::info, "local {}", 7);
    local.flush();
    if (faio_test::read_file(options.files.front().path).find("local 7") == std::string::npos)
      throw std::runtime_error("local logger not exported");
    options.files.front().path = directory.path();
    try {
      local.configure(options);
      throw std::runtime_error("invalid file configuration accepted");
    } catch (const faio::log::logging_error&) {
      if (local.name() != "contract")
        throw std::runtime_error("failed configuration changed the logger");
    }
  } catch (const std::exception& failure) {
    std::fprintf(stderr, "%s\n", failure.what());
    return 1;
  }
}
