module;

#include <faio/stdio/print.hpp>
#include <faio/stdio/stream.hpp>

export module faio.stdio;
export import faio.io;
export import faio.runtime;

export namespace faio::stdio {
using ::faio::stdio::StdinStream;
using ::faio::stdio::StdoutStream;
using ::faio::stdio::StderrStream;
using ::faio::stdio::in;
using ::faio::stdio::out;
using ::faio::stdio::err;
using ::faio::stdio::standard_input;
using ::faio::stdio::standard_output;
using ::faio::stdio::standard_error;
using ::faio::stdio::FormatString;
using ::faio::stdio::format;
using ::faio::stdio::print;
using ::faio::stdio::println;
using ::faio::stdio::eprint;
using ::faio::stdio::eprintln;
using ::faio::stdio::print_to;
using ::faio::stdio::println_to;
}  // namespace faio::stdio
