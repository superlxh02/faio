#include <cerrno>
#include <cstdio>
#include <cstring>
#include <expected>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#if defined(FAIO_USE_HEADERS) && FAIO_USE_HEADERS
#include <faio/common/error.hpp>
#else
import faio;
#endif

faio::Expected<int> peer_result(bool fail);
void peer_cancel();

static_assert(std::is_same_v<faio::Expected<int>, std::expected<int, faio::Error>>);
static_assert(static_cast<int>(faio::ErrorDomain::PROCESS) == 7);

int main() {
  const auto success = peer_result(false);
  const auto failure = peer_result(true);
  if (!success || *success != 42 || failure) {
    std::fputs("unexpected cross-TU result\n", stderr);
    return 1;
  }

  const auto& error = failure.error();
  const auto updated = error.with_progress(12);
  if (error.transferred() != 7 || updated.progress() != 12 || updated.native_code() != 3
      || updated.domain() != faio::ErrorDomain::PROCESS || !updated.context()
      || updated.context() != error.context()) {
    std::fputs("error identity or progress changed across TUs\n", stderr);
    return 1;
  }
  const auto& context = *updated.context();
  if (context.process_exit_code_ != 17 || context.captured_stdout_ != std::vector<char>{'x', '\0'}
      || !context.cause_ || context.cause_->message() != "Write return zero"
      || std::format("{}", updated) != "child failed (error 3)") {
    std::fputs("error context or formatting changed across TUs\n", stderr);
    return 1;
  }

  const auto native = faio::make_error(EINVAL);
  const faio::Expected<void> empty;
  if (!empty || native.domain() != faio::ErrorDomain::POSIX || native.progress() != 0
      || native.context() || native.message() != std::strerror(EINVAL)
      || faio::Error{3, 0, faio::ErrorDomain::TLS}.message() != "TLS error"
      || faio::Error{3, 0, faio::ErrorDomain::PROCESS}.message() != "Process error") {
    std::fputs("native or component error lookup changed\n", stderr);
    return 1;
  }

  try {
    peer_cancel();
  } catch (const faio::OperationCancelled& cancelled) {
    if (std::string_view{cancelled.what()} == "协程等待操作已取消")
      return 0;
  }
  std::fputs("cross-TU cancellation failed\n", stderr);
  return 1;
}
