/**
 * @file faio/detail/net/tcp/stream.hpp
 * @brief 字节流公共封装。
 */
#ifndef FAIO_DETAIL_NET_TCP_STREAM_HPP
#define FAIO_DETAIL_NET_TCP_STREAM_HPP
#include "faio/detail/net/platform/select.hpp"
#include "faio/detail/net/socket_options.hpp"
#include "faio/detail/net/base/address_value.hpp"
#include "faio/detail/net/resolver.hpp"
#include "faio/detail/net/base/stream.hpp"
#include "faio/detail/net/base/halves.hpp"
#include <tuple>

namespace faio::net::detail {
/**  @brief 全双工 TCP 字节流，读写方向分别由底层资源控制块串行化。 */
class TcpStream : public BaseStream<TcpStream, Endpoint>, public ImplSocketOptions<TcpStream> {
 public:
  using BaseStream::connect;
  using ReadHalf = BasicReadHalf<TcpStream,
                                 Endpoint,
                                 false>; /**< 借用式读半部类型，底层流须在整个借用期内存活。 */
  using WriteHalf = BasicWriteHalf<TcpStream,
                                   Endpoint,
                                   false>; /**< 借用式写半部类型，底层流须在整个借用期内存活。 */
  using OwnedReadHalf =
      BasicReadHalf<TcpStream, Endpoint, true>; /**< 持有资源租约的拥有式读半部类型。 */
  using OwnedWriteHalf =
      BasicWriteHalf<TcpStream, Endpoint, true>; /**< 持有资源租约的拥有式写半部类型。 */

  /** @brief 接管源对象的状态和资源租约。 */
  explicit TcpStream(Socket&& socket) : BaseStream{std::move(socket)} {}

  /** @brief 调用时复制端点文本，异步解析并尝试数字地址或域名的所有候选。 */
  template <class Text>
    requires std::convertible_to<Text, std::string_view>
  static auto connect(Text&& text, io::IoContext context = io::IoContext::current())
      -> Task<Expected<TcpStream>> {
    return connect_text(std::move(context),
                        std::string{endpoint_text_view(std::forward<Text>(text))});
  }

  /** @brief 在显式 I/O 上下文中连接端点文本。 */
  template <class Text>
    requires std::convertible_to<Text, std::string_view>
  static auto connect(io::IoContext context, Text&& text) -> Task<Expected<TcpStream>> {
    return connect(std::forward<Text>(text), std::move(context));
  }

  /**  @brief 主机名连接在 resolver lane 异步解析，依输入次序尝试全部地址。 */
  static auto connect(io::IoContext context, HostPort endpoint) -> Task<Expected<TcpStream>> {
    auto addresses =
        co_await lookup_host(context, std::move(endpoint.host_), std::move(endpoint.service_));
    if (!addresses)
      co_return std::unexpected{addresses.error()};
    co_return co_await BaseStream::connect(*addresses, std::move(context));
  }

  /** @brief 连接到指定对端，返回连接结果。 */
  static auto connect(HostPort endpoint, io::IoContext context = io::IoContext::current())
      -> Task<Expected<TcpStream>> {
    co_return co_await connect(std::move(context), std::move(endpoint));
  }

  /**  @brief 创建安全借用半部，父 stream 与半部同时保持同一资源。 */
  [[nodiscard]] auto split() & -> std::pair<ReadHalf, WriteHalf> {
    auto identity = std::make_shared<char>();
    return {std::piecewise_construct,
            std::forward_as_tuple(share_socket(), identity),
            std::forward_as_tuple(share_socket(), identity)};
  }

  /**  @brief 消费 stream，两个半部可分别转移给不同协程。 */
  [[nodiscard]] auto into_split() && -> std::pair<OwnedReadHalf, OwnedWriteHalf> {
    auto identity = std::make_shared<char>();
    Socket first = take_socket();
    Socket second = first.share();
    return {std::piecewise_construct,
            std::forward_as_tuple(std::move(first), identity),
            std::forward_as_tuple(std::move(second), identity)};
  }

 private:
  static auto connect_text(io::IoContext context, std::string text) -> Task<Expected<TcpStream>> {
    auto addresses = co_await lookup_endpoint(context, std::move(text));
    if (!addresses)
      co_return std::unexpected{addresses.error()};
    co_return co_await BaseStream::connect(*addresses, std::move(context));
  }
};
}  // namespace faio::net::detail
#endif
