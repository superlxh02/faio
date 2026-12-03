# 网络 I/O

[查看此模块的 Doxygen 逐项接口：签名、形参、返回值与重载 →](../../api/group__network.html)

`faio::net` 提供 IP 地址与端点、TCP 监听与全双工读写、UDP 数据报收发，以及原生句柄所有权。`Ipv4Addr` 和 `Ipv6Addr` 表示纯 IP，`Endpoint` 表示 IP 与端口。地址在 `<faio/net/address.hpp>`，TCP 在 `<faio/net/tcp.hpp>`，UDP 在 `<faio/net/udp.hpp>`，Unix 域套接字与本地管道在 `<faio/net/local.hpp>`。

## 接口

| 类别 | 接口 | 行为 |
| --- | --- | --- |
| 地址与端点 | `Ipv4Addr` / `Ipv6Addr` | `parse()` 从文本构造，`to_string()` 输出规范形式；含 loopback、multicast 等判断 |
| | `Endpoint` | 完整 IPv4/IPv6 端点；`ip()`/`port()`/`scope_id()`/`family()`/`sockaddr()`/`length()` |
| | `Endpoint::parse` | 只做数字解析；IPv6 用 `[addr]:port`，端口必须在 0 到 65535 |
| | `Endpoint::from_string` | 返回 `Expected<Endpoint>`；字符串字面量在编译期校验格式，动态字符串在运行时解析 |
| | `HostPort` | 主机名与服务名；构造时复制，临时 `string_view` 也能传入 |
| | `lookup_host(context, host, port)` | 纯数字直接返回，否则进入 resolver；结果去重，空结果返回 `EADDRNOTAVAIL` |
| TCP | `TcpListener::bind` | `Endpoint` 或数字端点字符串同步返回 `Expected`，`HostPort` 重载返回 `Task`；端口 0 由 `local_addr()` 给出实际端口 |
| | `accept()` / `accept(context)` | 接受连接；默认按 balanced 策略选择归属，也可指定 context |
| | `accept_options_t` | `placement_` 为 `LISTENER_LOCAL`、`BALANCED` 或 `EXPLICIT_CONTEXT`，后者使用 `target_` |
| | `try_accept()` / `accept_many(maximum, options)` | 非阻塞接受 / 批量领取已排队连接；`maximum` 为 0 返回 `EINVAL` |
| | `TcpStream::connect` | 接受 `Endpoint`、字符串或 `HostPort`；字符串可含域名，解析后逐地址尝试，全部失败才返回最后错误 |
| | `read` / `read_exact` | 单次短读 / 读满指定长度；非空缓冲区读到 0 表示 EOF |
| | `write` / `write_all` | 允许短写 / 写完固定内容；零进展写入返回 `WRITE_ZERO` |
| | `IoBuffer` 重载 | 缓冲区所有权交给操作，完成时由 `io_transfer_t` 带回数据 |
| | `shutdown(behavior)` / `close()` | 半关闭指定方向 / 等待在途操作结束后释放句柄 |
| | `split()` / `into_split()` | 借用式半部 / 拥有式半部，拥有式可 `reunite()` |
| | `reunite()` | 合并同一次拆分的两个拥有式半部，不匹配返回 `REUNITE_FAILED` |
| | `set_nodelay` / `set_keepalive` / `set_linger` / `set_reuseaddr` | 套接字选项；与资源关闭在同一临界区串行 |
| | `take_error()` | 读取并清除挂起的 `SO_ERROR`，返回 `Expected<optional<Error>>` |
| | `TcpSocket` | `new_v4()`/`new_v6()` 后先设选项，再 `bind()`、`listen()` 或 `connect()` |
| UDP | `UdpSocket::bind` / `unbound` / `connect` | 数字端点同步绑定 / 创建未绑定 socket / 异步连接默认目标；字符串连接支持域名 |
| | `recv` / `recv_from` | 借用或拥有缓冲区接收单包，后者带来源地址 |
| | `recv_many` / `peek` / `peek_from` | 一次领取已排队数据报 / 读取但不消费 |
| | `send` / `send_to` | 向默认目标或显式目标发送单个数据报 |
| | `send_many` / `send_message` | 批量发送 `{bytes_, peer_}` / 自定义 iovec 与控制数据 |
| | `owned_datagram_t` / `datagram_message_t` | 接收缓冲区与 `copied_bytes_`、`truncated_`、控制信息一起返回 |
| 原生句柄 | `OwnedNativeSocket` | 原生 socket 的 RAII 所有者；`get()` 借用，`release()` 归还关闭责任 |
| | `into_native()` / `from_native()` | 转出原生句柄 / 校验类型与地址族后接管 |
| Unix 域 | `unix::Endpoint` | 拥有路径或 Linux abstract 名字的本地端点，也可表示未命名地址 |
| | `unix::UnixListener` / `unix::UnixStream` | 监听、接受和连接 Unix 域字节流，支持路径字符串 |
| | `unix::UnixDatagram` / `unix::UnixSocket` | 本地数据报和可先配置的 socket，支持路径字符串绑定与连接 |
| | `unix::pipe` | FIFO 管道，共用 `accept_options_t` |

## 从字符串构造端点

`Endpoint::from_string` 接受 IPv4 的 `ip:port` 和 IPv6 的 `[ip]:port`。IPv4 每段使用十进制，拒绝多位前导零。直接传字符串字面量时，非法 IP、缺失端口或越界端口会导致编译错误。端点对象在运行时构造，返回值沿用 `faio::Expected<Endpoint>`。

```cpp
auto ipv4 = faio::net::Endpoint::from_string("192.0.2.1:8080");
auto ipv6 = faio::net::Endpoint::from_string("[2001:db8::1]:443");
// auto invalid = faio::net::Endpoint::from_string("192.0.2.1:65536");  // 编译错误

std::string configured_endpoint = "192.0.2.1:8080";
auto configured = faio::net::Endpoint::from_string(configured_endpoint);
if (!configured) {
  // 处理 configured.error()，格式错误返回 EINVAL。
}
```

`std::string`、`std::string_view` 和字符指针使用运行时解析。动态字符数组需显式转换为 `std::string_view`，例如 `Endpoint::from_string(std::string_view{buffer})`。IPv6 作用域可写为 `[fe80::1%3]:8080` 或 `[fe80::1%接口名]:8080`；接口名是否存在在运行时检查。主机名解析使用 `lookup_host`。

实现见 [地址接口](../../include/faio/net/address.hpp) 和 [字面量校验](../../include/faio/net/address.hpp)，用例见 [地址测试](../../tests/test_net.cpp) 和 [编译检查](../../tests/test_compile_contracts.cpp)。

## 用字符串绑定和连接

TCP 与 UDP 的 `bind` 可直接接收数字端点字符串，保持同步返回。`connect` 始终返回可等待任务，字符串还可使用域名。字符串重载接受字面量、`std::string` 和 `std::string_view`，格式错误通过 `Expected` 返回。与 `Endpoint::from_string` 不同，这些便利重载对字符串字面量也使用运行时校验。

| 调用 | 返回值 | 输入与用途 |
| --- | --- | --- |
| `TcpListener::bind(text, context = IoContext::current(), backlog = SOMAXCONN)` | `Expected<TcpListener>` | 数字 IPv4/IPv6 端点；创建并监听 socket |
| `UdpSocket::bind(text, context = IoContext::current())` | `Expected<UdpSocket>` | 数字 IPv4/IPv6 端点；创建并绑定 socket |
| `TcpSocket::bind(text)` | `Expected<void>` | 将当前 socket 绑定到数字端点 |
| `TcpStream::connect(text, context = IoContext::current())` | `Task<Expected<TcpStream>>` | 数字端点或 `host:port`；创建连接 |
| `std::move(socket).connect(text)`，`socket` 为 `TcpSocket` | `Task<Expected<TcpStream>>` | 使用当前 socket 连接数字端点或主机名，调用时转移 socket 所有权 |
| `UdpSocket::connect(text)` | `Task<Expected<void>>` | 连接数字端点或主机名，设置默认目标与入包过滤 |

`TcpListener::bind`、`UdpSocket::bind` 和 `TcpStream::connect` 也提供首参数为 `IoContext` 的重载，参数顺序为 `(context, text, ...)`。显式指定的 context 决定创建资源的 I/O 归属。

```cpp
auto listener = faio::net::TcpListener::bind("127.0.0.1:8081");
auto datagram = faio::net::UdpSocket::bind("[::1]:8081");
auto stream = co_await faio::net::TcpStream::connect("example.com:443");
```

数字端点使用 `IPv4:port` 或 `[IPv6]:port`，端口必须是 0 到 65535 的十进制整数。`bind("localhost:8081")` 返回 `EINVAL`；主机名绑定使用现有的异步 `bind(context, HostPort{"localhost", 8081})`。缺失端口、越界端口或包含 NUL 的文本同样返回 `EINVAL`。字符数组保留实际长度，仅忽略末尾终止符；字符指针遵循 C 字符串规则。

`TcpStream` 和 UDP 的字符串连接在调用时保存输入文本，惰性任务启动前可以销毁原字符串。数字地址不执行 DNS；主机名经独立 resolver 解析后按结果顺序尝试，全部失败时返回最后一次连接错误，名称解析失败保留 resolver 错误域。

`std::move(socket).connect(text)` 在 `socket` 为 `TcpSocket` 时接管已有 socket，并保存输入文本。主机名解析后只尝试首个与 socket 地址族匹配的端点，没有匹配项时返回 `EAFNOSUPPORT`；连接失败时保留该错误，不重建 socket。实现见 [TCP 连接](../../include/faio/net/tcp.hpp)、[UDP socket](../../include/faio/net/udp.hpp) 和 [resolver](../../include/faio/net/address.hpp)。

## Unix 域端点与路径字符串

非 Windows 平台通过 `<faio/net/local.hpp>` 提供 `faio::net::unix::Endpoint`。`Endpoint::pathname(path)` 与 `Endpoint::parse(path)` 构造文件系统路径端点，`Endpoint::abstract(name)` 显式构造 Linux abstract 端点，默认构造表示未命名地址。Unix 端点不含 IP 或端口，路径查询使用 `path()`，抽象名字使用 `abstract_name()`。

| 调用 | 返回值 | 输入与用途 |
| --- | --- | --- |
| `UnixListener::bind(path, context = IoContext::current(), backlog = SOMAXCONN)` | `Expected<UnixListener>` | 同步绑定路径并监听 |
| `UnixStream::connect(path, context = IoContext::current())` | `Task<Expected<UnixStream>>` | 异步连接路径 |
| `UnixDatagram::bind(path, context = IoContext::current())` | `Expected<UnixDatagram>` | 同步绑定数据报路径 |
| `UnixDatagram::connect(path)` | `Task<Expected<void>>` | 设置默认数据报目标 |
| `UnixSocket::bind(path)` | `Expected<void>` | 绑定已创建的 socket |
| `std::move(socket).connect(path)`，`socket` 为 `UnixSocket` | `Task<Expected<UnixStream>>` | 消费已配置的流 socket 并连接 |

以上路径重载接受字面量、`std::string` 和 `std::string_view`。字符串始终表示 pathname，abstract 名字须先通过 `Endpoint::abstract` 构造端点，再传给相应接口。空路径、超长路径和内嵌 NUL 返回 `EINVAL`；字符数组保留长度，仅忽略末尾终止符。端点在调用时复制路径，异步任务启动前可以销毁原字符串。

```cpp
auto listener = faio::net::unix::UnixListener::bind("/tmp/faio-echo.sock");
auto stream = co_await faio::net::unix::UnixStream::connect("/tmp/faio-echo.sock");
```

pathname 的文件删除责任属于调用方，关闭 socket 不会自动删除路径。Unix 流示例分为持续运行的 [服务器](../../examples/net/unixsocket/unix_echo_server.cpp) 和收发十次后退出的 [客户端](../../examples/net/unixsocket/unix_client.cpp)。实现见 [Unix 端点](../../include/faio/net/local.hpp) 和 [Unix socket](../../include/faio/net/local.hpp)。
