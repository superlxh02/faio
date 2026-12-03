module;

#include <faio/process/child.hpp>
#include <faio/process/command.hpp>

export module faio.process;
export import faio.fs;
export import faio.runtime;

export namespace faio::process {
using ::faio::process::capture_options_t;
using ::faio::process::Child;
using ::faio::process::ChildStderr;
using ::faio::process::ChildStdin;
using ::faio::process::ChildStdout;
using ::faio::process::Command;
using ::faio::process::environment_change_t;
using ::faio::process::environment_variable_t;
using ::faio::process::Errc;
using ::faio::process::ExitStatus;
using ::faio::process::output_t;
using ::faio::process::ProcessId;
using ::faio::process::Stdio;
using ::faio::process::StdioFileMode;
using ::faio::process::StdioKind;
}  // namespace faio::process
