# TCP 回显服务器

本章实现一个 TCP 回显服务器：监听 `127.0.0.1:8080`，接受连接，并持续回显收到的字节，直到对端关闭。完整程序见 [`examples/net/tcp/tcp_echo_server.cpp`](../../examples/net/tcp/tcp_echo_server.cpp)。

## 程序结构

程序由 `serve()`、`echo_connection()` 和 `main()` 三个函数组成。`main()` 使用默认监听地址，也接受第一个命令行参数覆盖地址。完整代码如下：

```cpp
/**
 * @file tcp_echo_server.cpp
 * @brief 持续接受连接并原样回显 TCP 字节流。
 */
#include <faio/faio.hpp>

#include <array>
#include <exception>
#include <span>
#include <string>
#include <utility>

namespace {
/** @brief 持续处理一条连接，直到对端关闭或读写失败。 */
faio::task<void> echo_connection(faio::net::tcp_stream stream) {
  std::array<char, 4096> buffer{};
  for (;;) {
    const auto count = co_await stream.read(buffer);
    if (!count) {
      faio::log::logger().error("读取失败：{}", count.error().message());
      co_return;
    }
    if (*count == 0)
      co_return;
    const auto written = co_await stream.write_all(std::span<const char>{buffer}.first(*count));
    if (!written) {
      faio::log::logger().error("回显失败：{}", written.error().message());
      co_return;
    }
  }
}

/** @brief 直接绑定字符串地址，并持续接纳客户端。 */
faio::task<int> serve(std::string address) {
  auto listener = faio::net::tcp_listener::bind(address);
  if (!listener) {
    faio::log::logger().error("绑定 {} 失败：{}", address, listener.error().message());
    co_return 1;
  }
  faio::log::logger().info("TCP 回显服务监听 {}", address);
  for (;;) {
    auto accepted = co_await listener->accept();
    if (!accepted) {
      faio::log::logger().error("接受连接失败：{}", accepted.error().message());
      co_return 1;
    }
    faio::log::logger().info("接受连接：{}", accepted->second.to_string());
    faio::spawn_detached(echo_connection(std::move(accepted->first)));
  }
}
}  // namespace

/** @brief 可选参数指定监听地址，按 Ctrl+C 结束服务器。 */
int main(int argc, char** argv) {
  if (argc > 2) {
    faio::log::logger().error("用法：{} [监听地址]", argv[0]);
    return 2;
  }
  try {
    return faio::block_on(serve(argc == 2 ? argv[1] : "127.0.0.1:8080"));
  } catch (const std::exception& error) {
    faio::log::logger().error("TCP 回显服务器失败：{}", error.what());
    return 1;
  }
}
```

## `tcp_listener::bind()` 同步返回

服务入口先绑定地址：

```cpp
auto listener = faio::net::tcp_listener::bind(address);
if (!listener) {
  faio::log::logger().error("绑定失败：{}", listener.error().message());
  co_return 1;
}
```

`bind(address)` 在这里接收数字端点字符串，同步完成解析和绑定，返回 `expected<tcp_listener>`。失败时错误放在 `expected` 里，直接用 `if (!listener)` 处理。`serve()` 返回 `task<int>`，因此绑定失败用 `co_return 1` 结束任务。数字 IPv6 使用 `[::1]:8080` 格式；字符串绑定不执行 DNS。完整输入规则见[网络 API](../api/network.md#用字符串绑定和连接)。

## `accept()` 是可等待操作

绑定成功后，服务在循环里接受连接：

```cpp
for (;;) {
  auto accepted = co_await listener->accept();
  if (!accepted) {
    faio::log::logger().error("接受连接失败：{}", accepted.error().message());
    co_return 1;
  }
  faio::spawn_detached(echo_connection(std::move(accepted->first)));
}
```

`accept()` 返回可等待操作；`co_await` 后得到 `expected<std::pair<tcp_stream, endpoint>>`。错误在 `co_await` 的返回值上处理，不会走异常路径。连接流和客户端地址都从 `expected` 中取出。

## `spawn_detached()` 派生连接任务

每个连接的流交给独立任务处理：

```cpp
faio::spawn_detached(echo_connection(std::move(accepted->first)));
```

`spawn_detached()` 提交任务后立即返回，不提供句柄。`tcp_stream` 是移动独占的，必须用 `std::move` 传进处理函数。`accept()` 循环因此只负责接受连接，不会被某个慢客户端拖住。

## `read()` 报告本次读取量

连接处理函数在循环里读取字节：

```cpp
const auto count = co_await stream.read(buffer);
if (!count) {
  faio::log::logger().error("读取失败：{}", count.error().message());
  co_return;
}
if (*count == 0) {
  co_return;  // 对端关闭
}
```

`read()` 返回 `expected<size_t>`。成功时，值是本次读到的字节数，可能小于缓冲区大小，因此不能假设一次读满。缓冲区非空而返回 0 表示对端关闭；读失败则通过 `expected` 返回错误。正常关闭和 I/O 错误在这里分开处理。

## `write_all()` 写完整段数据

读到数据后，把这一段原样写回：

```cpp
const auto written =
    co_await stream.write_all(std::span<const char>{buffer}.first(*count));
if (!written) {
  faio::log::logger().error("写回失败：{}", written.error().message());
  co_return;
}
```

`write_all()` 会持续写入，直到这一段字节全部发出。它已经处理短写，因此不需要自己循环调用 `write()`。`std::span` 把本次读到的前缀交给写操作。

## `block_on()` 驱动服务

`serve()` 是 `task<int>`，`main()` 不能写 `co_await`，因此用 `block_on()` 驱动：

```cpp
int main() {
  try {
    return faio::block_on(serve("127.0.0.1:8080"));
  } catch (const std::exception& error) {
    faio::log::logger().error("TCP 回显服务异常退出：{}", error.what());
    return 1;
  }
}
```

`block_on()` 在当前线程运行服务任务，直到任务结束。任务体抛出异常时，异常会在这里按原类型重新抛出，`try/catch` 负责记录并返回非零退出码。

## 运行

按快速开始中的预设构建服务器和客户端。以 macOS 为例：

```sh
cmake --build --preset mac-main-release --target tcp_echo_server tcp_client
./target/cmake-build-mac-main-release/examples/tcp_echo_server
```

另开一个终端运行配套的 [客户端](../../examples/net/tcp/tcp_client.cpp)：

```sh
./target/cmake-build-mac-main-release/examples/tcp_client
```

客户端从 `hello tcp : 1` 开始，逐次递增编号，发送并核对十条回显后退出。它用 `read_exact()` 读满当前消息长度，因此一次短读不会被误当作完整回显。服务器持续接受连接，客户端退出后仍保持监听，按 Ctrl+C 结束服务。

两个程序都可用第一个参数指定地址，例如服务器使用 `tcp_echo_server 127.0.0.1:9000` 时，客户端使用 `tcp_client 127.0.0.1:9000`。UDP 和 Unix 域的对应服务器、客户端及默认地址见 [示例清单](../../examples/README.md)。

## 小结

服务端的处理流程是：`bind()` 建立监听，`accept()` 接受连接，`spawn_detached()` 为每条连接派生任务，`read()` 和 `write_all()` 完成字节读写，`block_on()` 启动服务。所有 I/O 错误都在 `expected` 返回值上处理。

[上一章：Hello faio](hello-faio.md) · [返回教程首页](../learn-faio.md)
