#include <expected>
#include <memory>

#if defined(FAIO_USE_HEADERS) && FAIO_USE_HEADERS
#include <faio/common/error.hpp>
#else
import faio;
#endif

faio::Expected<int> peer_result(bool fail) {
  if (!fail)
    return 42;
  auto context = std::make_shared<faio::error_context_t>();
  context->message_ = "child failed";
  context->cause_ = faio::make_error(faio::Error::WRITE_ZERO);
  context->captured_stdout_ = {'x', '\0'};
  context->process_exit_code_ = 17;
  return std::unexpected{faio::Error{3, 7, faio::ErrorDomain::PROCESS}.with_context(context)};
}

void peer_cancel() {
  throw faio::OperationCancelled{};
}
