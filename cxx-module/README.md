# faio 模块支持

`cxx-module/` 包含 faio 的 C++20 模块接口（`.cppm`），使用 C++23 编译，底层与头文件版共用 `include/faio/` 实现。入口为 `import faio;`，也可以按功能单独导入子模块。

同一项目在同一构建配置下只接入一个模块目标，供各消费目标复用 BMI。单个最终程序在头文件接入与模块接入中二选一。

## 接入项目

环境要求：spdlog、CMake 3.28+、Ninja 1.11+ 以及支持 C++23 模块的编译器。Linux GCC 16.1.1（搭配 CMake 4.3）已通过核心、TLS、进程与反射实验模块的[契约测试](../tests/modules/)。使用 Clang 时，`clang++` 与 `clang-scan-deps` 必须来自同一份 LLVM 安装；macOS 上使用 Homebrew LLVM 并将其 `bin` 目录加入 `PATH`。

将仓库置于 `third_party/faio/` 后，在应用根目录编写 `CMakeLists.txt`：

```cmake
cmake_minimum_required(VERSION 3.28)
project(my_app LANGUAGES CXX)

add_subdirectory(third_party/faio/cxx-module faio-modules)
add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE faio::module)
set_target_properties(my_app PROPERTIES CXX_SCAN_FOR_MODULES ON CXX_EXTENSIONS OFF)
```

`main.cpp` 可直接拷贝 [examples/module/quickstart.cpp](../examples/module/quickstart.cpp)。配置并运行：

```sh
cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DFAIO_ENABLE_IO_URING=OFF
cmake --build build
./build/my_app
```

上述命令关闭 io_uring 以便在默认 seccomp 容器中运行；Linux 默认启用 io_uring，macOS 使用 kqueue。

从安装包接入时，将 `add_subdirectory(...)` 改为 `find_package(faioModules CONFIG REQUIRED)`，仍链接 `faio::module`，配置时通过 `CMAKE_PREFIX_PATH` 指定安装前缀（完整命令见 [examples/module/README.md](../examples/module/README.md#从安装包接入)）。消费端会重建 BMI，编译器、标准库与构建配置需与提供方兼容。

## 模块列表

`import faio;` 导出以下全部稳定模块，也可按需单独导入：

| 模块 | 内容 |
| --- | --- |
| `faio.common` | 错误类型、`Expected`、`match`（对应 [error.hpp](../include/faio/common/error.hpp) 与 [match.hpp](../include/faio/common/match.hpp)） |
| `faio.coroutine` | `Task`、`join`、`select`、`task_group`、`this_coro` 等协程组合 |
| `faio.log` | 同步日志 |
| `faio.io` | 缓冲区、流算法、内存流、双工流与原生描述符 |
| `faio.stdio` | 协程标准流与格式化输出 |
| `faio.fs` | 文件与目录操作 |
| `faio.net` | TCP、UDP、Unix 域套接字与地址解析 |
| `faio.runtime` | 运行时配置、实例与 `spawn_blocking` |
| `faio.sync` | 协程互斥锁、信号量、条件变量、闩、屏障与 MPSC |
| `faio.time` | 睡眠、周期定时器与 I/O 超时 |

`util` 和 `blocking` 属于内部实现，不提供公共模块。导入 `faio.coroutine` 或依赖它的模块后，编写协程无需额外包含 `<coroutine>`。

## 可选组件

TLS 与异步进程默认关闭：

| 组件 | CMake 选项 | 单独导入 |
| --- | --- | --- |
| TLS | `-DFAIO_ENABLE_TLS=ON`（需 OpenSSL 3.5+） | `import faio.tls;` |
| 异步进程 | `-DFAIO_ENABLE_PROCESS=ON` | `import faio.process;` |

启用后继续链接 `faio::module`，`import faio;` 会自动导出对应接口。使用安装包时可通过 `COMPONENTS tls` 或 `COMPONENTS process` 声明必需组件；`faio::module_tls` 和 `faio::module_process` 保留为兼容目标。

## Bazel 与 xmake

运行示例的命令见 [examples/module/README.md](../examples/module/README.md#用-bazel-或-xmake-运行)。

| 构建系统 | 目标名 | 下游接入说明 |
| --- | --- | --- |
| Bazel | `//cxx-module:faio`（外部仓用 `@faio//cxx-module:faio`） | [Bazel 下游项目](../docs/getting-started.md#bazel-下游项目) |
| xmake | `faio_module` | [xmake 下游项目](../docs/getting-started.md#xmake-下游项目) |

## 实验模块

实验接口通过 `import faio.experimental;` 单独导入，要求 Linux、GCC 16.1.x、配套 libstdc++ 16 与 C++26。CMake 构建需 4.1+，配置 `-DFAIO_MODULE_ENABLE_EXPERIMENTAL=ON` 并链接 `faio::module_experimental`。

使用反射前先包含 `<meta>`；异步入口宏在导入后包含 `<faio-module/entry.hpp>`。execution 模块支持默认关闭，锁定的 stdexec 在 GCC 16.1 模块构建中会触发编译器内部错误，Sender/Receiver 桥接请使用头文件版。接口说明见[实验性接口](../docs/api/experimental.md)，依赖准备见 [scripts/README.md](../scripts/README.md#实验依赖)。

## 已知限制

AppleClang 无法通过当前 CMake 模块扫描配置，macOS 需使用 Homebrew LLVM。其余平台工具链说明见[快速开始](../docs/getting-started.md#faio-模块支持)。
