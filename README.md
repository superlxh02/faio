<div align="center">

<img src=".github/site/assets/favicon.svg" width="84" height="84" alt="faio logo" />

# faio

**基于现代 C++ 的高性能跨平台异步 I/O 运行时**

[![C++23](https://img.shields.io/badge/C%2B%2B-23-5061cf?style=flat-square&logo=cplusplus&logoColor=white)](docs/getting-started.md)
[![C++20 Modules](https://img.shields.io/badge/C%2B%2B20-Modules-7c3aed?style=flat-square)](cxx-module/README.md)
[![Platforms](https://img.shields.io/badge/Platform-Linux%20%7C%20macOS%20%7C%20Windows-12a594?style=flat-square)](docs/getting-started.md)
[![License](https://img.shields.io/badge/License-Apache--2.0-blue?style=flat-square)](LICENSE)

[官网主页](https://superlxh02.github.io/faio/) · [快速开始](docs/getting-started.md) · [认识 faio](docs/learn-faio.md) · [专题](docs/topics/index.md) · [API 文档](docs/api/index.md) · [API 查询](https://superlxh02.github.io/faio/api/)

**简体中文** | [English](README_EN.md)

</div>

`faio` 统一使用 `faio::Task<T>` 协程异步任务组织代码，提供运行时调度、结构化并发、网络、文件、同步原语与错误处理能力。默认以头文件形式提供，同时支持 C++20 模块导入。

底层在编译期自动适配各平台 I/O 后端：Linux 支持 `io_uring` 与 `epoll`，macOS 使用 `kqueue`，Windows 使用 `IOCP`。

## 核心特性

- **统一协程模型**：以惰性、移动独占的 `faio::Task<T>` 为调度基本单元，通过 `co_await` 挂起与对称转移无栈调度，无需手写回调链。
- **基于 Proactor 模型**：跨平台采用一致的异步完成语义接口（Linux `io_uring` / `epoll`、macOS `kqueue`、Windows `IOCP`）。
- **多线程工作窃取调度器**：支持 `MULTI_THREAD`（工作窃取）与 `CURRENT_THREAD` 两种运行模式，充分利用多核并行并支持细粒度调度属性配置。
- **同步接口异步化**：通过 `spawn_blocking` 阻塞池与 `AwaiterFacade`，将同步阻塞函数与外部异步回调接入 `faio::Task<T>` 体系。
- **结构化并发与协同取消**：提供 `join`、`join_all`、`select`、`scope`、`task_group` 等组合器，支持 `std::stop_token` 协作取消与优雅停机。
- **开箱即用的基础设施**：内置 TCP / UDP / Unix 域套接字、异步文件与目录、协程同步原语、`Expected<T>` + `faio::match`、OpenSSL TLS 与异步子进程。

## 代码一览

```cpp
#include <faio/faio.hpp>

faio::Task<void> hello() {
    co_await faio::stdio::println("Hello, world!");
    co_return;
}

int main() {
    faio::block_on(hello());
}
```

<details>
<summary>查看更多写法：并发组合 / C++20 模块 / C++26 实验入口</summary>

**并发组合示例**

```cpp
#include <chrono>
#include <faio/faio.hpp>

faio::Task<int> delayed_value(int value) {
    co_await faio::time::sleep(std::chrono::milliseconds{10});
    co_return value;
}

faio::Task<int> sum() {
    auto [left, right] = co_await faio::join(delayed_value(20), delayed_value(22));
    co_return left + right;
}

int main() {
    const int result = faio::block_on(sum());
    return result == 42 ? 0 : 1;
}
```

**C++20 模块版**：将 `#include <faio/faio.hpp>` 替换为 `import faio;`，其余代码不变，无需额外包含 `<coroutine>`。按功能拆分的子模块入口见 [cxx-module/README.md](cxx-module/README.md)。

**C++26 实验入口（无 `main` 函数 + 运行时注解配置，需 Linux + GCC 16.1 + C++26）**

```cpp
#include <meta>
import faio.experimental;
#include <faio-module/entry.hpp>

[[= faio::experimental::main(app)]]
[[= faio::experimental::runtime_options_t{
    .mode_ = faio::runtime::Mode::MULTI_THREAD,
    .workers_ = 4,
    .max_blocking_threads_ = 16,
    .blocking_keep_alive_ms_ = 5000,
    .blocking_queue_limit_ = 1024}]]
faio::Task<int> app(int, char**) {
    co_await faio::stdio::println("Hello, world!");
    co_return 0;
}
```

</details>

## 模块与能力

| 模块 | 能力概述 | 文档 |
| --- | --- | --- |
| **Task 与并发组合** | `Task<T>`、`spawn`、`join`、`select`、`scope`、`task_group`、`SerialDomain`、`SharedTask` | [专题](docs/topics/concurrency.md) · [API](docs/api/tasks.md) |
| **运行时与桥接** | 单线程 / 多线程工作窃取、阻塞池（`spawn_blocking`）、`AwaiterFacade`、优雅停机 | [桥接](docs/topics/bridging.md) · [停机](docs/topics/shutdown.md) |
| **网络与 TLS** | TCP、UDP、Unix 域套接字、异步 DNS 解析、OpenSSL TLS（`FAIO_ENABLE_TLS`） | [网络](docs/api/network.md) · [TLS](docs/api/tls.md) |
| **文件与标准流** | 异步文件与目录操作、缓冲流适配器、协程 `stdio` 格式化读写 | [文件](docs/api/filesystem.md) · [标准流](docs/api/stdio.md) |
| **同步与定时** | 定时器、I/O 超时、互斥锁、条件变量、信号量、闩、屏障与有界 MPSC 通道 | [同步专题](docs/topics/sync.md) · [时间](docs/api/time.md) |
| **错误与模式匹配** | `Expected<T>`（`std::expected`）、`faio::match` 模式匹配、部分进度与日志 | [错误专题](docs/topics/errors.md) · [匹配](docs/api/match.md) |
| **异步进程与实验层** | 异步子进程（`FAIO_ENABLE_PROCESS`）、C++26 注解入口与 `stdexec` 互操作 | [进程](docs/api/process.md) · [实验层](docs/api/experimental.md) |

## 快速构建

以下以 Linux 为例编译并运行 `quickstart`（macOS、Windows 依赖与工具链配置见[快速开始](docs/getting-started.md)）：

```sh
sudo apt install -y libspdlog-dev
cmake --preset linux-main-release \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DFAIO_BUILD_MODULES=OFF -DFAIO_ENABLE_TLS=OFF -DFAIO_ENABLE_PROCESS=OFF \
  -DFAIO_ENABLE_IO_URING=OFF -DFAIO_BUILD_TESTS=OFF -DFAIO_BUILD_BENCHMARKS=OFF
cmake --build --preset linux-main-release --target quickstart
./target/cmake-build-linux-main-release/examples/quickstart
```

<details>
<summary>Bazel、xmake 构建与 CMake 预设选项</summary>

### Bazel（9.2.0）与 xmake（3.0.1+）

两套构建都支持纯头文件和模块两种形态，共用 `include/faio/` 实现：

```sh
# Bazel（将 CC 指向支持 C++ 模块的 Clang）
export CC="$(command -v clang)"
bazel test --config=faio_headers //...
bazel test --config=faio_modules --config=faio_tls --config=faio_process //...
bazel run --config=faio_modules //examples:quickstart_module
```

```sh
# xmake（macOS Homebrew LLVM 示例，Linux 容器中使用 /usr/sbin/clang++）
faio_cxx="$(brew --prefix llvm)/bin/clang++"
xmake f -c -y -m release --toolchain=clang \
  --cxx="$faio_cxx" --ld="$faio_cxx" --faio_modules=y
xmake test -j 4
xmake run quickstart_module
```

构建纯头文件目标时，Bazel 使用 `--config=faio_headers`，xmake 去掉 `--faio_modules=y` 后运行 `xmake build quickstart_header`。所有产物统一写入 `target/`（CMake：`target/cmake-build-<preset>/`，Bazel：`target/bazel/`，xmake：`target/xmake/`，Rust 对照基准：`target/cargo/`）。

### CMake 预设与常用开关

configure、build、test 共用同名预设，每组均包含 `release` 与 `debug`：

| 平台 | 主线（稳定特性） | 全特性（含实验层） |
| --- | --- | --- |
| Linux | `linux-main-*` | `linux-all-*` |
| macOS | `mac-main-*` | `mac-all-*` |
| Windows clang-cl | `windows-clang-main-*` | `windows-clang-all-*` |
| Windows MinGW | `windows-mingw-main-*` | `windows-mingw-all-*` |
| Windows MSVC | `windows-msvc-main-*` | `windows-msvc-all-*` |

实验层仅支持 Linux、GCC 16.1.x、配套 libstdc++ 16 与 C++26，依赖通过 `scripts/bootstrap_experimental_deps.py` 准备。常用 CMake 开关：

- `FAIO_ENABLE_IO_URING`：Linux 下编译期切换 `io_uring` 与 `epoll`。
- `FAIO_ENABLE_TLS`、`FAIO_ENABLE_PROCESS`：启用 OpenSSL TLS 与异步进程。
- `FAIO_BUILD_HEADERS`、`FAIO_BUILD_MODULES`：选择头文件或模块构建（模块需要 CMake 3.28+）。
- `FAIO_BUILD_EXAMPLES`、`FAIO_BUILD_TESTS`、`FAIO_BUILD_BENCHMARKS`、`FAIO_INSTALL`：控制示例、测试、基准与安装导出。

</details>

## 接入项目

### 头文件方式（CMake）

安装 `spdlog` 后，通过 `add_subdirectory` 引入仓库（或安装后使用 `find_package(faio CONFIG REQUIRED)`）：

```cmake
set(FAIO_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(FAIO_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FAIO_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/faio)
target_link_libraries(my_app PRIVATE faio::faio)
```

`faio::faio` 会自动传递 C++23 要求、头文件路径、线程库、`spdlog` 以及构建时启用的 TLS 和进程依赖；启用可选组件后仍只需链接 `faio::faio` 并包含 `<faio/faio.hpp>`。

### C++20 模块方式

安装模块包后使用 `find_package(faioModules CONFIG REQUIRED)` 并链接 `faio::module`。Bazel 下游依赖 `//cxx-module:faio`，xmake 下游使用 `add_deps("faio_module")`。模块方式要求消费端与构建端的编译器、标准库和配置兼容，细节见 [cxx-module/README.md](cxx-module/README.md)。

<details>
<summary>Docker 开发与构建镜像</summary>

| 文件 | 用途 |
| --- | --- |
| [docker/dev-image.dockerfile](docker/dev-image.dockerfile) | CLion / Dev Container 开发环境（内置 Clang 23、GCC 16.1、Bazel 9.2.0、xmake 3.0.9） |
| [docker/duild-all.dockerfile](docker/duild-all.dockerfile) | GCC 16.1 全特性构建 |
| [docker/build-main.dockerfile](docker/build-main.dockerfile) | Clang 23 稳定特性构建 |
| [Dockerfile](Dockerfile) | 默认全特性构建（与 `duild-all.dockerfile` 一致） |

完整构建命令与容器配置见 [docker/README.md](docker/README.md)。

</details>

## 相关文档

- [快速开始](docs/getting-started.md)：各平台工具链、依赖安装与下游接入步骤。
- [认识 faio](docs/learn-faio.md)：入门示例教程、核心专题与[术语表](docs/glossary.md)。
- [API 介绍](docs/api/index.md) · [API 查询](docs/api-reference.md)：公开头文件说明与 Doxygen 检索。
- [示例程序](examples/README.md) · [性能基准](benchmark/README.md) · [构建脚本](scripts/README.md) · [站点维护](.github/site/README.md)。

## 许可证

[Apache-2.0](LICENSE)
