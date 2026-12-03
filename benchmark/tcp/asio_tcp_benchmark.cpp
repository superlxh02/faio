/**
 * @file benchmark/tcp/asio_tcp_benchmark.cpp
 * @brief Asio TCP 回显对照基准。
 */
#include <asio.hpp>
#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/use_awaitable.hpp>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using asio::ip::tcp;
using asio::awaitable;
using asio::co_spawn;
using asio::detached;
using asio::use_awaitable;

namespace {
/** @brief 处理 Asio 基准连接的字节回显或 HTTP 响应。 */
auto handle_session(tcp::socket socket, bool echo) -> awaitable<void> {
  std::array<char, 65536> buf{};
  std::string request_buffer;
  request_buffer.reserve(4096);

  static const std::string response =
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: text/plain; charset=utf-8\r\n"
      "Content-Length: 16\r\n"
      "Connection: keep-alive\r\n"
      "\r\n"
      "hello benchmark\n";

  try {
    socket.set_option(tcp::no_delay{true});
    while (true) {
      std::size_t n = co_await socket.async_read_some(asio::buffer(buf), use_awaitable);
      if (n == 0) {
        break;
      }

      if (echo) {
        co_await asio::async_write(socket, asio::buffer(buf.data(), n), use_awaitable);
        continue;
      }

      if (request_buffer.size() + n > buf.size())
        co_return;
      request_buffer.append(buf.data(), n);
      while (true) {
        auto pos = request_buffer.find("\r\n\r\n");
        if (pos == std::string::npos) {
          break;
        }
        co_await asio::async_write(socket, asio::buffer(response), use_awaitable);
        request_buffer.erase(0, pos + 4);
      }
    }
  } catch (...) {
  }

  std::error_code ec;
  socket.shutdown(tcp::socket::shutdown_both, ec);
  socket.close(ec);
  co_return;
}

/** @brief 接受 Asio 连接并启动独立会话协程。 */
auto listener(tcp::acceptor acceptor, bool echo) -> awaitable<void> {
  try {
    while (true) {
      tcp::socket socket = co_await acceptor.async_accept(use_awaitable);
      co_spawn(acceptor.get_executor(), handle_session(std::move(socket), echo), detached);
    }
  } catch (const std::exception& e) {
    std::cerr << "asio listener error: " << e.what() << '\n';
  }
  co_return;
}
}  // namespace

/** @brief 解析参数并启动 Asio TCP 回显或 HTTP 基准服务。 */
int main(int argc, char** argv) try {
  std::string host = "0.0.0.0";
  uint16_t port = 18082;
  if (argc > 1) {
    host = argv[1];
  }
  if (argc > 2) {
    port = static_cast<uint16_t>(std::strtoul(argv[2], nullptr, 10));
  }

  asio::io_context io;
  tcp::endpoint endpoint(asio::ip::make_address(host), port);
  tcp::acceptor acceptor(io, endpoint);
  const bool echo = argc > 4 && std::string_view{argv[4]} == "echo";
  std::cout << "asio tcp benchmark listening on " << host << ':' << port
            << " mode=" << (echo ? "echo" : "http") << " nodelay=1\n"
            << std::flush;
  co_spawn(io, listener(std::move(acceptor), echo), detached);

  const std::size_t workers = argc > 3 ? std::max(1ul, std::strtoul(argv[3], nullptr, 10)) : 4;
  std::vector<std::thread> pool;
  pool.reserve(workers > 0 ? workers - 1 : 0);
  for (std::size_t i = 1; i < workers; ++i) {
    pool.emplace_back([&io]() { io.run(); });
  }
  io.run();
  for (auto& t : pool) {
    if (t.joinable()) {
      t.join();
    }
  }
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
