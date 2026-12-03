# 性能基准

**简体中文** | [English](README_EN.md)

本目录的基准程序覆盖协程调度、协程帧分配、文件与 CPU 任务、用户阻塞池以及 TCP 服务。除两个 TCP 服务端外，结果均以 CSV 输出到标准输出，可直接重定向给脚本汇总。基准独立于单元测试，需手动运行，不设自动回归门槛。

C++ 基准依赖 C++23 编译器、spdlog 与平台线程库；CMake 下的 `asio_tcp_benchmark` 另需 standalone Asio。Tokio 对照程序位于 `benchmark/*/tokio-benchmark/`，依赖由各自的 `Cargo.lock` 锁定，Cargo 构建产物统一落在 `target/cargo/release/`。跨实现比较前请固定优化级别、worker 数量与 CPU 集合。

## 构建与运行

三套构建系统分别将产物写入 `target/` 下的独立子目录，基准始终按头文件形态编译，无需启用 faio 模块支持。

### CMake

CMake 预设默认开启 `FAIO_BUILD_BENCHMARKS`（Linux 主线预设使用 Clang 23，macOS 换成 `mac-main-release`）：

```sh
cmake --preset linux-main-release
cmake --build --preset linux-main-release -j4
```

产物位于 `target/cmake-build-linux-main-release/benchmark/`。

### Bazel

Bazel 锁定 9.2.0，基准目标带 `manual` 标签，需显式指定目标名：

```sh
bazel build --config=faio_headers //benchmark:faio_coro_benchmark
bazel run --config=faio_headers //benchmark:faio_coro_benchmark -- 100000 batch
```

产物链接在 `target/bazel/bin/benchmark/`。若 Linux 容器限制 io_uring 系统调用，加 `--config=faio_epoll`。Asio 由 Bzlmod 拉取锁定版本。

### xmake

需 xmake 3.0.1+，基准默认关闭且仅在头文件目标启用时注册：

```sh
xmake f -c -y -m release --faio_benchmarks=y
xmake build faio_coro_benchmark
xmake run faio_coro_benchmark 100000 batch
```

构建 `asio_tcp_benchmark` 前先将 `FAIO_ASIO_INCLUDE_DIR` 设为 `asio.hpp` 所在目录。若默认编译器不支持 C++23，按 [docs/getting-started.md](../docs/getting-started.md#xmake-构建) 传入 `--toolchain=clang` 与对应的 `--cxx`/`--ld`。

## 程序清单

Windows 不包含 `faio_current_thread_benchmark` 与 `tcp_connect_load`；CMake 下 `asio_tcp_benchmark` 仅在找到 Asio 时注册。

| 程序 | 内容 |
| --- | --- |
| `faio_coro_benchmark` | 任务、切换、同步原语与并发工作流 |
| `faio_current_thread_benchmark` | 单线程运行时与阻塞池 |
| `faio_frame_allocation_benchmark` | 缓存协程帧分配 |
| `faio_frame_allocation_new_benchmark` | 全局 `new`/`delete` 帧分配 |
| `faio_mpsc_ready_queue_benchmark` | 多生产者就绪队列 |
| `faio_io_cpu_benchmark` | 普通文件与 CPU 密集任务 |
| `faio_blocking_pool_benchmark` | 固定与弹性用户阻塞池 |
| `faio_tcp_benchmark`、`asio_tcp_benchmark` | TCP 服务对照 |
| `tcp_echo_load` | 持久连接回显客户端，输出 QPS 与时延 |
| `tcp_connect_load` | 每连接一次请求的短连接客户端 |

## 协程与帧分配

```sh
./target/cmake-build-linux-main-release/benchmark/faio_coro_benchmark 100000 batch
./target/cmake-build-linux-main-release/benchmark/faio_coro_benchmark 100000 sampled
./target/cmake-build-linux-main-release/benchmark/faio_frame_allocation_benchmark 2000000
./target/cmake-build-linux-main-release/benchmark/faio_frame_allocation_new_benchmark 2000000
cargo build --manifest-path benchmark/coro/tokio-benchmark/Cargo.toml --release --locked
```

`batch` 以总耗时除以操作数，`sampled` 逐项读时钟并统计分位数，两类结果应分开解读。各场景的工作单位定义见 [coro/README.md](coro/README.md)。使用 Bazel 或 xmake 时，直接替换上述可执行路径并保持参数不变。

两个帧分配基准使用独立负载翻译单元并关闭 LTO，防止编译器消除分配；Linux 上可通过 `LD_PRELOAD` 加载 tcmalloc 对比系统分配器。

## 文件与 CPU

```sh
mkdir -p target/perf-files
./target/cmake-build-linux-main-release/benchmark/faio_io_cpu_benchmark target/perf-files 4096 4 all
cargo build --manifest-path benchmark/io/tokio-benchmark/Cargo.toml --release --locked
```

最后一个参数取 `io`、`cpu` 或 `all`，`4096` 为 4 KiB 操作数。测试目录须预先存在，程序会在其中创建并清理临时文件。报告结果时请标明测试条件属于热页缓存、冷盘读取还是耐久写入。

## 用户阻塞池

```sh
./target/cmake-build-linux-main-release/benchmark/faio_blocking_pool_benchmark fixed 64
./target/cmake-build-linux-main-release/benchmark/faio_blocking_pool_benchmark elastic 64
```

`fixed` 与 `elastic` 分别测量空闲池及单线程运行时的构造销毁开销。调度延迟从提交前记时至闭包开始执行；直接提交与 `spawn_blocking` 均采用 2 ms 稀疏间隔。冷突发间隔 90 ms，弹性池保活 50 ms 以覆盖多次回收，每次冷突发连续提交 16 个各阻塞 1 ms 的任务。热吞吐测最小任务和 20000 轮整数运算任务。

CSV 中的 `blocking_threads` 仅统计用户阻塞池工作线程，冷突发行分别记录突发前与提交完成后的最大线程数。

## TCP

服务端与客户端分终端启动：

```sh
./target/cmake-build-linux-main-release/benchmark/faio_tcp_benchmark 127.0.0.1 9000 4 echo
```

```sh
./target/cmake-build-linux-main-release/benchmark/tcp_echo_load 127.0.0.1 9000 4 64 64 10 1
```

`tcp_echo_load` 参数依次为：地址、端口、客户端线程数、连接数、payload 字节数、测量秒数、预热秒数，输出校验通过的 QPS、平均时延、P99 与错误数。短连接客户端 `tcp_connect_load` 参数依次为：地址、端口、并发连接数、payload 字节数、测量秒数、预热秒数。

Tokio 对照服务：

```sh
cargo build --manifest-path benchmark/tcp/tokio-benchmark/Cargo.toml --release --locked
```

## 测量约定

- 比较时固定协议、负载、worker 数、CPU 亲和性、预热与编译选项，各实现串行运行。
- 采样器、检测器、编译与绘图均放在计时之外；每轮使用独立进程，保存原始 CSV、源码与二进制摘要、均值、样本标准差与 CV，保留离群值。
- QPS 仅统计窗口内完成的请求，时延样本包含窗口内发起且窗口后完成的慢请求。各轮 P99 均值不等同于合并样本后的 P99；出现错误或超时需记录原因及数据覆盖范围。
