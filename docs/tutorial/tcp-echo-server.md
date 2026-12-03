# TCP 回显服务器

上一章我们用十来行代码认识了 `Task`、`stdio::println` 和 `block_on`。这一章通过仓库里的第二个示例 [`examples/net/tcp/tcp_echo_server.cpp`](../../examples/net/tcp/tcp_echo_server.cpp) 看看它们如何落到真实的网络服务中。可以先阅读以下程序：它监听 `127.0.0.1:8080`（也支持通过命令行第一个参数指定地址），为每个连入的客户端派生独立协程任务，持续将收到的字节原样写回，直到对端关闭连接。

## 完整代码

```cpp
#include <faio/faio.hpp>

#include <array>
#include <exception>
#include <span>
#include <string>
#include <utility>

faio::Task<void> echo_connection(faio::net::TcpStream stream) {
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

faio::Task<int> serve(std::string address) {
  auto listener = faio::net::TcpListener::bind(address);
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

这段代码按照与上一章相同的入口组织方式构建：先由主异步任务 `serve()` 调用 `TcpListener::bind()` 绑定端口，在循环中通过 `co_await listener->accept()` 等待新连接，再用 `faio::spawn_detached()` 为每条连接派生独立的 `echo_connection()` 任务完成 `read()` / `write_all()` 回显；最后 `main()` 只负责参数校验与异常兜底，并通过 `faio::block_on(serve(...))` 驱动主异步任务运行。

## `TcpListener::bind()`：绑定监听地址

服务启动后的第一步是绑定监听地址：

```cpp
auto listener = faio::net::TcpListener::bind(address);
if (!listener) {
  faio::log::logger().error("绑定 {} 失败：{}", address, listener.error().message());
  co_return 1;
}
```

`bind(address)` 接收的是数字端点字符串（例如 `"127.0.0.1:8080"` 或 IPv6 的 `"[::1]:8080"`），它会直接同步完成地址解析和端口绑定，不触发 DNS 查询，因此前面不需要 `co_await`。

## `Expected<T>`：I/O 错误处理

`TcpListener::bind()` 的返回类型是 `faio::Expected<faio::net::TcpListener>`（本质上是 `std::expected<T, faio::Error>`）。在 faio 里，端口被占用、连接断开这类常见的 I/O 失败不会靠抛异常打断流程，而是放进返回值里；只有违反程序契约的逻辑错误或业务主动抛出的异常，才会走 C++ 异常通道。

`Expected<T>` 的用法和标准库 `std::optional` 很像：先用 `if (!listener)` 检查是否出错，失败时通过 `listener.error().message()` 读取原因并 `co_return 1` 结束 `serve()`；确认成功后，再通过 `listener->...` 或 `*listener` 取出里面的监听器对象。

## `accept()`：挂起等待新连接

端口绑定成功后，`serve()` 在循环中不断等待新客户端连入：

```cpp
auto accepted = co_await listener->accept();
if (!accepted) {
  faio::log::logger().error("接受连接失败：{}", accepted.error().message());
  co_return 1;
}
faio::log::logger().info("接受连接：{}", accepted->second.to_string());
```

`listener->accept()` 本身返回一个异步任务，没有新连接时 `co_await` 会挂起当前协程而不占用线程；客户端连入后返回 `Expected<std::pair<TcpStream, Endpoint>>`，通过 `accepted->first` 取出连接流 `TcpStream`，`accepted->second` 取出对端地址 `Endpoint`，调用 `to_string()` 即可格式化打印。

## `spawn_detached()`：把每条连接交给独立任务

拿到新连接后，服务端并没有在循环里直接 `co_await echo_connection(...)`，而是调用 `spawn_detached()`：

```cpp
faio::spawn_detached(echo_connection(std::move(accepted->first)));
```

如果直接在循环里 `co_await`，`serve()` 就必须等当前客户端断开才能继续 `accept()`，服务器会退化成单连接串行处理。改用 `faio::spawn_detached(...)` 将任务提交给运行时后，它会立即返回，让 `serve()` 立刻进入下一轮 `accept()`，各条连接的 `echo_connection()` 在运行时内并发推进。

`TcpStream` 与 `Task` 一样移动独占、不可复制，因此必须通过 `std::move(accepted->first)` 转移连接所有权。如果后续还需要等待子任务完成或主动取消它，可改用 `faio::spawn()` 拿回 `JoinHandle`；回显连接彼此独立、无需主循环等待，使用 `spawn_detached()` 即可，任务内部的错误自行记录并 `co_return` 退出。

## `read()`：处理流式读取与 EOF

进入 `echo_connection()` 后，循环从 `TcpStream` 读取数据：

```cpp
const auto count = co_await stream.read(buffer);
if (!count) {
  faio::log::logger().error("读取失败：{}", count.error().message());
  co_return;
}
if (*count == 0)
  co_return;
```

`stream.read(buffer)` 返回 `Expected<std::size_t>`。处理 TCP 字节流需区分三种结果：

1. `!count`：发生 I/O 错误（如连接被重置），记录错误后退出。
2. `*count == 0`：缓冲区非空却返回 0 字节，表示对端已正常关闭写方向（EOF），直接 `co_return` 结束任务，连接句柄随作用域退出自动关闭。
3. `*count > 0`：成功读取 `*count` 字节。TCP 是流式协议，单次 `read()` 可能只读到部分数据，后续仅消费前 `*count` 字节切片。

## `write_all()`：把读到的字节完整写回

读到数据后，将其原样写回给客户端：

```cpp
const auto written = co_await stream.write_all(std::span<const char>{buffer}.first(*count));
if (!written) {
  faio::log::logger().error("回显失败：{}", written.error().message());
  co_return;
}
```

底层的 `write()` 同样可能出现只写出部分字节的情况（短写）。`stream.write_all(...)` 内部封装了循环补写逻辑，只需传入本次实际读到的切片 `std::span<const char>{buffer}.first(*count)`，它会持续写入直到全部发出或通过 `Expected<void>` 返回错误。

## `block_on()` 与异常兜底

最后看 `main()`：

```cpp
try {
  return faio::block_on(serve(argc == 2 ? argv[1] : "127.0.0.1:8080"));
} catch (const std::exception& error) {
  faio::log::logger().error("TCP 回显服务器失败：{}", error.what());
  return 1;
}
```

和上一章一样，`main()` 用 `block_on()` 驱动 `serve()`。区别在于 `serve()` 返回的是 `Task<int>`，所以 `block_on()` 也会把协程里的 `co_return 1` 作为整数返回出来，直接充当进程退出码。外层包一层 `try/catch`，则用来接住运行过程中可能抛出的异常，避免程序未经记录就直接中止。

## 动手跑一遍

用快速开始里的预设同时编译服务端和配套客户端（以 macOS 为例，Linux 换成 `linux-main-release`）：

```sh
cmake --build --preset mac-main-release --target tcp_echo_server tcp_client
./target/cmake-build-mac-main-release/examples/tcp_echo_server
```

另开一个终端运行配套的 [`tcp_client`](../../examples/net/tcp/tcp_client.cpp)：

```sh
./target/cmake-build-mac-main-release/examples/tcp_client
```

客户端会依次发送 `hello tcp : 1` 到 `hello tcp : 10`，逐条校验服务端回显的内容，全部通过后正常退出。客户端退出后，服务端仍然继续监听新的连接，按 `Ctrl+C` 即可结束。

如果想换个端口测试，服务端和客户端都支持把地址作为第一个参数传入，两边保持一致即可（例如 `tcp_echo_server 127.0.0.1:9000` 和 `tcp_client 127.0.0.1:9000`）。

[上一章：Hello faio](hello-faio.md) · [返回教程首页](../learn-faio.md) · [专题 →](../topics/index.md)
