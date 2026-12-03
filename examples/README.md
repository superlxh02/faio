# faio 示例

本目录收录可独立运行的示例程序，全部基于 faio 公开接口编写，由 `faio::block_on` 驱动。回显服务器会持续监听直至手动退出，网络客户端完成十次收发后退出，其余非实验示例执行完毕即返回。尚未构建过仓库时，请先按[快速开始](../docs/getting-started.md)准备环境。

## 示例清单

### 入门与基础

| 源码 | CMake 目标 | 说明 |
| --- | --- | --- |
| [quickstart.cpp](quickstart.cpp) | `quickstart` | 最小异步任务，通过 `stdio::println` 输出 `Hello, world!` |
| [module/quickstart.cpp](module/quickstart.cpp) | `quickstart_module` | 仅写 `import faio;`，并发计算 42 并以退出码 0 校验（无需包含 `<coroutine>`） |
| [common/match.cpp](common/match.cpp) | `match_basics` | `Expected`、`std::optional`、值与守卫条件匹配 |
| [stdio/console.cpp](stdio/console.cpp) | `stdio_console` | 异步格式化输出、标准错误输出与刷新 |

### 协程与并发组合

| 源码 | CMake 目标 | 说明 |
| --- | --- | --- |
| [coroutine/task.cpp](coroutine/task.cpp) | `coroutine_task` | 配置默认运行时、惰性创建、等待任务与异常传播 |
| [coroutine/composition_basics.cpp](coroutine/composition_basics.cpp) | `composition_basics` | 固定/动态汇合，`select` 等待落选分支退出 |
| [coroutine/structured_concurrency.cpp](coroutine/structured_concurrency.cpp) | `structured_concurrency` | `scope` 收束、分离任务通知、共享结果与组内错误 |
| [coroutine/batch_results.cpp](coroutine/batch_results.cpp) | `batch_results` | 单项终态、批量收集与限并发执行 |
| [coroutine/race_strategies.cpp](coroutine/race_strategies.cpp) | `race_strategies` | `select_success` 与任务组内 `race_in` |
| [coroutine/lifecycle.cpp](coroutine/lifecycle.cpp) | `coroutine_lifecycle` | 生命周期钩子与 `with_cleanup` 异步收尾 |
| [coroutine/cancellation_deadline.cpp](coroutine/cancellation_deadline.cpp) | `cancellation_deadline` | 外部停止令牌、截止边界与落选分支收束 |
| [coroutine/sequence.cpp](coroutine/sequence.cpp) | `coroutine_sequence` | 异步序列拉取、限并发消费与提前退出收尾 |
| [coroutine/custom_awaiter.cpp](coroutine/custom_awaiter.cpp) | `custom_awaiter` | 同步完成与外部线程回调接入自定义 awaiter |
| [coroutine/serial_domain.cpp](coroutine/serial_domain.cpp) | `serial_domain` | 挂起期保持独占，关闭后拒绝新任务并排空存量 |

### 运行时、同步与 I/O

| 源码 | CMake 目标 | 说明 |
| --- | --- | --- |
| [runtime/execution.cpp](runtime/execution.cpp) | `blocking_work` | 用 `spawn_blocking` 调用同步接口 |
| [sync/shared_state.cpp](sync/shared_state.cpp) | `sync_shared_state` | 互斥锁、条件变量与信号量 |
| [sync/coordination.cpp](sync/coordination.cpp) | `sync_coordination` | 闩、屏障与有界 MPSC 通道 |
| [io/stream.cpp](io/stream.cpp) | `io_stream` | 内存流、完整读写、缓冲适配器与 EOF 处理 |
| [fs/file_and_directory.cpp](fs/file_and_directory.cpp) | `file_and_directory` | 文件读写、目录枚举与临时目录清理 |

### 网络、TLS 与进程

网络示例仅访问本机回环地址或本地路径，按 TCP、UDP、Unix 域分目录提供配对的服务端与客户端。TLS 示例由系统分配端口。

| 源码 | CMake 目标 | 说明 |
| --- | --- | --- |
| [net/tcp/tcp_echo_server.cpp](net/tcp/tcp_echo_server.cpp) | `tcp_echo_server` | 监听 `127.0.0.1:8080`，按字节回显 |
| [net/tcp/tcp_client.cpp](net/tcp/tcp_client.cpp) | `tcp_client` | 发送 `hello tcp : 1` 到 `10` 并校验回显 |
| [net/udp/udp_echo_server.cpp](net/udp/udp_echo_server.cpp) | `udp_echo_server` | 监听 `127.0.0.1:8081`，原样回显数据报 |
| [net/udp/udp_client.cpp](net/udp/udp_client.cpp) | `udp_client` | 发送 `hello udp:1` 到 `10` 并校验回显 |
| [net/unixsocket/unix_echo_server.cpp](net/unixsocket/unix_echo_server.cpp) | `unix_echo_server` | 监听 `/tmp/faio-unix-echo.sock`（仅非 Windows） |
| [net/unixsocket/unix_client.cpp](net/unixsocket/unix_client.cpp) | `unix_client` | 发送 `hello unix:1` 到 `10` 并校验回显（仅非 Windows） |
| [tls/echo.cpp](tls/echo.cpp) | `tls_echo` | 本机 TLS 加密回显、显式 CA 与主机名校验 |
| [process/command.cpp](process/command.cpp) | `process_command` | 捕获标准输出与错误、超时终止并回收子进程 |

Bazel 与 xmake 中少量目标名与 CMake 不同：

- `quickstart` 在 xmake 中为 `quickstart_header`，Bazel 中仍为 `quickstart`。
- `sync_shared_state` 与 `sync_coordination` 在 Bazel 和 xmake 中为 `shared_state`、`coordination`。
- xmake 的头文件版 TLS 与进程目标为 `tls_echo_header`、`process_command_header`。
- 模块版统一带 `_module` 后缀，例如 `tls_echo_module`、`process_command_module`。

## 构建与运行

### CMake

以 macOS 预设为例，产物输出到 `target/cmake-build-<preset>/examples/`：

```sh
cmake --preset mac-main-release
cmake --build --preset mac-main-release --target faio_examples
./target/cmake-build-mac-main-release/examples/quickstart
./target/cmake-build-mac-main-release/examples/structured_concurrency
ctest --preset mac-main-release -L example --output-on-failure
```

`faio_examples` 聚合全部头文件版非实验示例，也可用 `cmake --build --preset <preset> --target <target>` 单独构建。开启 `FAIO_BUILD_TESTS` 后，普通示例按程序注册 `example` 标签测试，网络示例自动启停服务端进行配对测试。

手动测试网络示例时，在两个终端分别启动服务端与客户端：

```sh
./target/cmake-build-mac-main-release/examples/tcp_echo_server
```

```sh
./target/cmake-build-mac-main-release/examples/tcp_client
```

UDP 和 Unix 域示例运行方式相同。服务端和客户端均支持通过第一个参数指定地址或路径，两者需一致（例如 `tcp_echo_server 127.0.0.1:9000` 与 `tcp_client 127.0.0.1:9000`）。服务端按 `Ctrl+C` 停止。Unix 域服务端默认路径为 `/tmp/faio-unix-echo.sock` 且不会覆盖已有文件，重跑前请先确认旧进程已退出并删除残留 socket 文件。

TLS 与进程组件默认关闭。开启 `FAIO_ENABLE_TLS=ON` 后，向 `tls_echo` 依次传入测试用服务端证书、私钥与客户端 CA：

```sh
./target/cmake-build-mac-main-release/examples/tls_echo \
  tests/fixtures/server.pem tests/fixtures/server.key tests/fixtures/ca.pem
```

开启 `FAIO_ENABLE_PROCESS=ON` 后直接运行 `process_command`（需带路径，程序会使用 `argv[0]` 启动自身作为子进程）：

```sh
./target/cmake-build-mac-main-release/examples/process_command
```

### Bazel

Bazel 锁定 9.2.0，`CC` 指向支持 C++23 的编译器：

```sh
bazel run --config=faio_headers //examples:quickstart
bazel run --config=faio_headers //examples:structured_concurrency
bazel run --config=faio_headers //examples:tcp_echo_server
# 另开终端
bazel run --config=faio_headers //examples:tcp_client
```

模块版示例：

```sh
bazel run --config=faio_modules //examples:quickstart_module
bazel test --config=faio_modules --config=faio_tls --config=faio_process \
  //examples:tls_echo_module //examples:process_command_module
```

非网络示例注册为 `cc_test`，同时支持 `bazel run` 和 `bazel test`；六个网络程序为 `cc_binary`。头文件版 TLS 与进程目标同样需要加 `--config=faio_tls`、`--config=faio_process`。

### xmake

需 xmake 3.0.1+，产物默认输出到 `target/xmake/`。切换开关或工具链时加 `-c` 清理缓存。

头文件版示例：

```sh
xmake f -c -y -m release --toolchain=clang \
  --cxx=/path/to/llvm/bin/clang++ --ld=/path/to/llvm/bin/clang++
xmake build quickstart_header
xmake run quickstart_header
xmake run coroutine_task
```

网络示例在两个终端分别执行 `xmake run tcp_echo_server` 和 `xmake run tcp_client`。

模块版示例（需开启 `--faio_modules=y`）：

```sh
xmake f -c -y -m release --toolchain=clang \
  --cxx=/path/to/llvm/bin/clang++ --ld=/path/to/llvm/bin/clang++ \
  --faio_modules=y --faio_tls=y --faio_process=y
xmake run quickstart_module
xmake run tls_echo_module
```

## 独立模块工程示例

[`module/`](module/README.md) 是独立的下游 CMake 工程，演示从源码或安装包接入 `faio::module`。根目录开启 `FAIO_BUILD_MODULES=ON` 后也可直接构建 `quickstart_module`：

```sh
cmake -S . -B target/cmake-build-modules -G Ninja \
  -DCMAKE_CXX_COMPILER=clang++ -DFAIO_BUILD_MODULES=ON
cmake --build target/cmake-build-modules --target quickstart_module
./target/cmake-build-modules/tests/modules/quickstart_module
```

## 实验示例

实验示例使用 `[[= faio::experimental::main(app)]]` 声明异步入口，应用提供 `faio::Task<int> app(int, char**)`，启动、退出收束与退出码由库接管。

| 源码 | CMake 目标 | 说明 |
| --- | --- | --- |
| [experimental/entry/async_main.cpp](experimental/entry/async_main.cpp) | `faio_experimental_async_main` | 命令行参数传递、并发等待与退出码 |
| [experimental/entry/exit_cleanup.cpp](experimental/entry/exit_cleanup.cpp) | `faio_experimental_exit_cleanup` | 入口返回时请求后台任务停止并等待清理 |
| [experimental/lifecycle/annotated_task.cpp](experimental/lifecycle/annotated_task.cpp) | `faio_experimental_annotated_task` | 惰性任务前置钩子、成功与异常终态 |
| [experimental/execution/sender_bridge.cpp](experimental/execution/sender_bridge.cpp) | `faio_experimental_sender_bridge` | 协程接入 stdexec Sender 图并异步领取结果 |

仅支持 Linux、GCC 16.1.x、配套 libstdc++ 与 C++26：

```sh
cmake --preset linux-all-release
cmake --build --preset linux-all-release --target faio_experimental_examples
./target/cmake-build-linux-all-release/examples/experimental/faio_experimental_async_main faio
./target/cmake-build-linux-all-release/examples/experimental/faio_experimental_exit_cleanup
ctest --preset linux-all-release -L experimental -R '^example_' --output-on-failure
```

`faio_experimental_sender_bridge` 另需开启 `FAIO_EXPERIMENTAL_EXECUTION` 并准备锁定的 stdexec，详见[实验性接口](../docs/api/experimental.md)。
