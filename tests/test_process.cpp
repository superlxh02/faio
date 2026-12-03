/**
 * @file test_process.cpp
 * @brief 进程命令、退出状态与输出采集的单元测试。
 */
#include "test_helpers.hpp"
#include <faio/process/command.hpp>
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <vector>
#ifdef FAIO_BAZEL_RUNFILES
#include "bazel_runfiles.hpp"
#endif

namespace {
using namespace faio::process;

/** @brief 创建指向测试子程序的命令。 */
Command child(std::string mode, std::string value) {
#ifdef FAIO_BAZEL_RUNFILES
#ifdef _WIN32
  const auto executable = faio_test::bazel_runfile("tests/process_child.exe");
#else
  const auto executable = faio_test::bazel_runfile("tests/process_child");
#endif
#else
  const auto executable = FAIO_PROCESS_TEST_CHILD;
#endif
  return Command{executable}.args({std::move(mode), std::move(value)});
}

/** @brief 等待子进程并检查退出码。 */
faio::Task<bool> check_exit_status() {
  const auto success = faio_test::take(co_await child("exit", "0").status());
  const auto failure = faio_test::take(co_await child("exit", "7").status());
  co_return success.success() && failure.code() == 7u && !failure.success();
}

/** @brief 同时采集标准输出与错误输出并验证容量限制。 */
faio::Task<bool> capture_output() {
  capture_options_t options;
  options.operation_.deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  const auto result = faio_test::take(co_await child("write-both", "4096").output(options));
  if (!result.status_.success() || result.stdout_data_.size() != 4096
      || result.stderr_data_.size() != 4096)
    co_return false;
  options.max_stdout_bytes_ = 4;
  options.max_stderr_bytes_ = 4;
  options.max_total_bytes_ = 8;
  const auto limited = co_await child("write-both", "16").output(options);
  co_return !limited && limited.error().value() == static_cast<int>(Errc::OUTPUT_LIMIT_EXCEEDED);
}

/** @brief 启动完整读取后向父任务交接取消控制。 */
faio::Task<faio::Expected<std::size_t>> pending_exact_read(const ChildStdout& output,
                                                           faio::sync::Latch& started) {
  std::array<char, 1> bytes{};
  started.count_down();
  co_return co_await faio::io::read_exact(output, bytes);
}

/** @brief 取消后的完整传输仍能跨越多个内核管道容量，并保留空输入语义。 */
faio::Task<bool> complete_pipe_roundtrip() {
  constexpr std::size_t size = 256 * 1024;
  auto command = child("echo", std::to_string(size));
  command.set_stdin(Stdio::piped()).set_stdout(Stdio::piped());
  auto process = faio_test::take(command.spawn());
  auto input = process.take_stdin();
  auto output = process.take_stdout();
  if (!input || !output)
    co_return false;
  faio::sync::Latch started{1};
  auto cancelled_read = faio::spawn(pending_exact_read(*output, started));
  co_await started.wait();
  cancelled_read.request_stop();
  const auto cancelled = co_await cancelled_read;
  if (cancelled || cancelled.error().value() != ECANCELED || cancelled.error().progress())
    co_return false;

  std::vector<char> payload(size);
  std::vector<char> received(size);
  for (std::size_t index = 0; index != size; ++index)
    payload[index] = static_cast<char>(index % 251);
  const auto& constant_output = *output;
  auto receiving = faio::spawn(faio::io::read_exact(constant_output, received));
  const auto written = co_await faio::io::write_all(*input, std::span<const char>{payload});
  const auto closed_input = co_await input->close();
  const auto read = co_await receiving;
  const auto closed_output = co_await output->close();
  const auto empty_read = co_await faio::io::read_exact(constant_output, std::span<char>{});
  const auto empty_write = co_await faio::io::write_all(*input, std::span<const char>{});
  const auto status = co_await process.wait();
  co_return written && closed_input && read && *read == size&& payload == received && closed_output
      && empty_read && !*empty_read && empty_write && status && status->success();
}

/** @brief stdout/stderr 完整读取在 EOF 时分别保留已经完成的字节数。 */
faio::Task<bool> complete_pipe_eof_progress() {
  constexpr std::size_t size = 64 * 1024;
  auto command = child("write-both", std::to_string(size));
  command.set_stdout(Stdio::piped()).set_stderr(Stdio::piped());
  auto process = faio_test::take(command.spawn());
  auto output = process.take_stdout();
  auto errors = process.take_stderr();
  if (!output || !errors)
    co_return false;
  std::vector<char> output_bytes(size + 1);
  std::vector<char> error_bytes(size + 1);
  auto reading_output = faio::spawn(faio::io::read_exact(*output, output_bytes));
  auto reading_errors = faio::spawn(faio::io::read_exact(*errors, error_bytes));
  const auto stdout_result = co_await reading_output;
  const auto stderr_result = co_await reading_errors;
  const auto status = co_await process.wait();
  co_return !stdout_result && stdout_result.error().value() == faio::Error::UNEXPECTED_EOF
      && stdout_result.error().progress() == size && !stderr_result
      && stderr_result.error().value() == faio::Error::UNEXPECTED_EOF
      && stderr_result.error().progress() == size
      && std::all_of(
          output_bytes.begin(), output_bytes.begin() + size, [](char byte) { return byte == 'o'; })
      && std::all_of(
          error_bytes.begin(), error_bytes.begin() + size, [](char byte) { return byte == 'e'; })
      && status && status->success();
}
}  // namespace

/** @brief 命令值保存参数、环境与标准流选项。 */
TEST(Process, CommandConfiguration) {
  Command command{"program"};
  command.args({"one", "二"}).env("KEY", "value").set_stdout(Stdio::piped());
  EXPECT_EQ(command.get_args().size(), 2u);
  EXPECT_EQ(command.get_envs().size(), 1u);
  EXPECT_EQ(command.get_stdout().kind(), StdioKind::PIPED);
  command.args_clear();
  EXPECT_TRUE(command.get_args().empty());
}

/** @brief 进程状态保留成功与非零退出结果。 */
TEST(Process, exit_status) {
  faio::runtime::detail::RuntimeContext context{faio_test::config()};
  EXPECT_TRUE(context.block_on(check_exit_status()));
}

/** @brief 输出采集同时排空两个通道并遵守容量上限。 */
TEST(Process, CapturedOutput) {
  faio::runtime::detail::RuntimeContext context{faio_test::config()};
  EXPECT_TRUE(context.block_on(capture_output()));
}

TEST(Process, CompletePipeRoundtripAfterCancellation) {
  faio::runtime::detail::RuntimeContext context{faio_test::config()};
  EXPECT_TRUE(context.block_on(complete_pipe_roundtrip()));
}

TEST(Process, CompletePipeReadsPreserveEofProgress) {
  faio::runtime::detail::RuntimeContext context{faio_test::config()};
  EXPECT_TRUE(context.block_on(complete_pipe_eof_progress()));
}
