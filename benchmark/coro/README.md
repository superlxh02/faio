# 协程与帧分配基准

**简体中文** | [English](README_EN.md)

`faio_coro_benchmark.cpp` 与 `tokio-benchmark/` 运行同一组工作流：就绪任务、让出、spawn/join、同步原语与结构化并发。两侧都会校验返回值和实际操作数，确保对照负载一致。

## 构建与运行

CMake 仅构建协程基准：

```sh
cmake --preset linux-main-release
cmake --build --preset linux-main-release --target faio_coro_benchmark -j4
./target/cmake-build-linux-main-release/benchmark/faio_coro_benchmark 100000 batch
./target/cmake-build-linux-main-release/benchmark/faio_coro_benchmark 100000 sampled
cargo build --manifest-path benchmark/coro/tokio-benchmark/Cargo.toml --release --locked
```

Bazel 将基准统一注册在 `//benchmark` 包下：

```sh
bazel run --config=faio_headers //benchmark:faio_coro_benchmark -- 100000 sampled
```

xmake 直接按 target 名运行：

```sh
xmake f -c -y -m release --faio_benchmarks=y
xmake run faio_coro_benchmark 100000 sampled
```

三套构建均以头文件形态编译协程基准，无需启用 faio 模块支持。

## 计量模式

| 模式 | 输出 | 说明 |
| --- | --- | --- |
| `batch` | ns/op、ops/s | 总耗时除以实际操作数，不逐操作读时钟 |
| `sampled` | 平均时延、P50/P90/P99 等 | 逐操作采样，包含时钟读取与记录开销 |

不同场景的单次操作含义不同（一次让出、一条消息、一次往返或一组 32 个任务），不要将不同行的纳秒数直接相加。`timer_calibration` 仅用于校准计时开销。

## 覆盖场景

- 就绪任务、`yield`、`spawn`/`join` 及普通线程 `block_on` 入口。
- 同 worker 交接、跨运行时交接与外部唤醒。
- 无争用与有争用的 `Mutex`、`Semaphore`、`ConditionVariable`、`Latch`、`Barrier`。
- `Mpsc` 的立即完成、背压与多生产者路径。
- `join`、`join_all`、`scope`、`select` 的启动、汇合与排空。

## 与 Tokio 对照的差异说明

Tokio 侧没有与每个原语一一对应的类型：条件变量与闩通过 `Notify` 加计数器组合，`scope` 使用 `JoinSet` 实现，因此对照的是成功路径工作流，接口语义不完全一致。此外，Rust 的 ready future 可能被内联，而 C++ 的惰性 `Task` 通常拥有独立协程帧，这会直接体现在分配与切换耗时上。

## 帧分配与其他程序

`current_thread_benchmark.cpp` 对比调用线程直接驱动与单个后台 worker 驱动。`frame_allocation_benchmark.cpp` 通过独立翻译单元工厂创建小帧、512 字节帧与 4 KiB 帧并测量突发分配；缓存版与全局 `new` 版均为独立目标且关闭 LTO：

```sh
./target/cmake-build-linux-main-release/benchmark/faio_frame_allocation_benchmark 2000000
./target/cmake-build-linux-main-release/benchmark/faio_frame_allocation_new_benchmark 2000000
```

Bazel 目标为 `//benchmark:faio_frame_allocation_benchmark` 和 `//benchmark:faio_frame_allocation_new_benchmark`，xmake 同名。Linux 上可对全局 `new` 版使用 `LD_PRELOAD` 加载 tcmalloc 对照系统分配器。

## 可比性

worker 数量、CPU 集合、编译器和空闲策略都会影响结果。比较时请记录完整配置、分开预热与测量阶段，并保留多轮数据与波动统计。完整程序清单与测量约定见 [benchmark/README.md](../README.md)。
