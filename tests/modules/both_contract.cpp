#include <chrono>
#include <optional>
#include <stop_token>
#include <type_traits>

#if defined(FAIO_USE_HEADERS) && FAIO_USE_HEADERS
#include <faio/faio.hpp>
#else
import faio;
#endif

static_assert(std::is_same_v<decltype(faio::process::capture_options_t::operation_),
                             faio::io::operation_options_t>);

int main() {
  std::stop_source stop;
  faio::io::operation_options_t operation{.stop_ = stop.get_token()};
  faio::process::capture_options_t capture;
  capture.operation_ = operation;
  const auto name = faio::tls::ServerName::parse("localhost");
  stop.request_stop();
  return name && capture.operation_.stop_.stop_requested() ? 0 : 1;
}
