module;

#include <faio/log/logger.hpp>

export module faio.log;
export import faio.common;

// Inline logger allocation needs these overloads visible at the importing call site.
export using ::operator new;
export using ::operator new[];
export using ::operator delete;
export using ::operator delete[];

export namespace faio::log {
using ::faio::log::Level;
using ::faio::log::ConsoleStream;
using ::faio::log::ColorMode;
using ::faio::log::console_options_t;
using ::faio::log::file_options_t;
using ::faio::log::logger_options_t;
using ::faio::log::LoggingError;
using ::faio::log::LoggerType;
using ::faio::log::logger;
using ::faio::log::configure;
using ::faio::log::set_level;
using ::faio::log::get_level;
using ::faio::log::should_log;
using ::faio::log::set_pattern;
using ::faio::log::flush_on;
using ::faio::log::get_flush_level;
using ::faio::log::flush;
using ::faio::log::log;
using ::faio::log::trace;
using ::faio::log::debug;
using ::faio::log::info;
using ::faio::log::warn;
using ::faio::log::error;
using ::faio::log::critical;
}  // namespace faio::log
