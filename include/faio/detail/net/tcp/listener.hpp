/**
 * @file faio/detail/net/tcp/listener.hpp
 * @brief 监听器与批量接受。
 */
#ifndef FAIO_DETAIL_NET_TCP_LISTENER_HPP
#define FAIO_DETAIL_NET_TCP_LISTENER_HPP
#include "faio/detail/net/platform/select.hpp"
#include "faio/detail/net/socket_options.hpp"
#include "faio/detail/net/base/listener.hpp"
#include "faio/detail/net/tcp/stream.hpp"

namespace faio::net::detail {
/**  @brief TCP 监听器，bind/accept/close 与后端选择无关。 */
class TcpListener : public BaseListener<TcpListener, TcpStream, Endpoint>,
                    public ImplSocketOptions<TcpListener> {
 public:
  using BaseListener::bind;

  /** @brief 接管源对象的状态和资源租约。 */
  explicit TcpListener(Socket&& socket) : BaseListener{std::move(socket)} {}

  /** @brief 同步绑定数字 IP:port 文本，不执行主机名解析。 */
  template <class Text>
    requires std::convertible_to<Text, std::string_view>
  [[nodiscard]] static auto bind(Text&& text,
                                 io::IoContext context = io::IoContext::current(),
                                 int backlog = SOMAXCONN) -> Expected<TcpListener> {
    const auto address = Endpoint::parse(endpoint_text_view(std::forward<Text>(text)));
    if (!address)
      return std::unexpected{address.error()};
    return BaseListener::bind(*address, std::move(context), backlog);
  }

  /** @brief 在显式 I/O 上下文中同步绑定数字端点文本。 */
  template <class Text>
    requires std::convertible_to<Text, std::string_view>
  [[nodiscard]] static auto bind(io::IoContext context, Text&& text, int backlog = SOMAXCONN)
      -> Expected<TcpListener> {
    return bind(std::forward<Text>(text), std::move(context), backlog);
  }

  /**
   *  @brief 主机名绑定先经独立 resolver 解析，再逐地址同步创建、bind 和
   * listen。
   * @details 返回组合 task；最终监听器与数字端点的同步 expected 接口行为一致。
   */
  static auto bind(io::IoContext context, HostPort endpoint, int backlog = SOMAXCONN)
      -> Task<Expected<TcpListener>> {
    auto addresses =
        co_await lookup_host(context, std::move(endpoint.host_), std::move(endpoint.service_));
    if (!addresses)
      co_return std::unexpected{addresses.error()};
    Error last{::faio::Error::INVALID_ADDRESSES};
    for (const auto& address : *addresses) {
      auto result = BaseListener::bind(address, context, backlog);
      if (result)
        co_return result;
      last = result.error();
    }
    co_return std::unexpected{last};
  }
};
}  // namespace faio::net::detail
#endif
