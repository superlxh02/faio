# 快速开始

本章步骤覆盖环境准备、仓库编译、运行 `examples/quickstart.cpp` 示例，以及将 faio 集成到已有项目。CMake、Bazel、xmake 三套工具链共用同一份 `include/faio/` 源码，任选其一即可。

克隆仓库并在仓库根目录执行后续命令：

```sh
git clone https://github.com/superlxh02/faio.git
cd faio
```

## 编译器要求

faio 主线基于 C++23（使用协程、`std::expected`、`std::format` 与显式对象参数 `deducing this`）。CMake 构建需要 CMake 3.20+ 和 Ninja；Bazel 需要 9.2.0；xmake 需要 3.0.1+。编译器最低版本如下：

| 编译器 | 最低版本 |
| --- | --- |
| GCC | 14 |
| Clang | 20 |
| MSVC | 19.43（Visual Studio 2022 17.13） |

## CMake 构建

### 1. 安装依赖

CMake 通过 `find_package` 查找依赖：Linux 使用发行版包管理器，macOS 与 Windows 使用 vcpkg。如不希望在宿主机配置依赖，可直接使用 [Docker 构建说明](../docker/README.md) 提供的 Linux 镜像。

**Linux**

Debian / Ubuntu：

```sh
sudo apt install -y libspdlog-dev liburing-dev libgtest-dev libasio-dev libgoogle-perftools-dev libssl-dev
```

Red Hat / Fedora：

```sh
sudo dnf install -y spdlog-devel liburing-devel gtest-devel asio-devel gperftools-devel openssl-devel
```

> 默认配置会启用 TLS，要求 **OpenSSL 3.5+**。若系统源版本低于 3.5，请自行升级或改用 vcpkg 安装。

**macOS**（在仓库根目录执行，需先设置 `VCPKG_ROOT`）：

```sh
"$VCPKG_ROOT/vcpkg" install --triplet arm64-osx --x-feature=protocols
```

Intel 芯片将 `arm64-osx` 替换为 `x64-osx`。

**Windows**（在仓库根目录 PowerShell 中执行，需先设置 `VCPKG_ROOT`）：

```powershell
& "$env:VCPKG_ROOT\vcpkg.exe" install --triplet x64-windows --x-feature=protocols
```

MinGW 工具链将 triplet 替换为 `x64-mingw-static` 或 `x64-mingw-dynamic`，并在后续配置中保持 `VCPKG_TARGET_TRIPLET` 一致。

### 2. 配置与编译

以下命令使用仓库预设配置并编译库、示例与基准程序（首次上手关闭单元测试与 C++20 模块）：

**Linux**

```sh
cmake --preset linux-main-release \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DFAIO_BUILD_MODULES=OFF -DFAIO_BUILD_TESTS=OFF
cmake --build --preset linux-main-release
```

**macOS**

```sh
export PATH="$(brew --prefix llvm)/bin:$PATH"
cmake --preset mac-main-release \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DVCPKG_TARGET_TRIPLET=arm64-osx \
  -DFAIO_BUILD_MODULES=OFF -DFAIO_BUILD_TESTS=OFF
cmake --build --preset mac-main-release
```

Intel Mac 将 `arm64-osx` 替换为 `x64-osx`。

**Windows**（Visual Studio 开发者 PowerShell）

```powershell
cmake --preset windows-msvc-main-release `
  -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT\scripts/buildsystems/vcpkg.cmake" `
  -DVCPKG_TARGET_TRIPLET=x64-windows `
  -DFAIO_USE_WORKSPACE_DEPS=OFF `
  -DFAIO_BUILD_MODULES=OFF -DFAIO_BUILD_TESTS=OFF
cmake --build --preset windows-msvc-main-release
```

使用 clang-cl 或 MinGW 时，将预设名分别替换为 `windows-clang-main-release`（triplet 为 `x64-windows`）或 `windows-mingw-main-release`（triplet 为 `x64-mingw-static` / `x64-mingw-dynamic`）。MinGW 预设默认从 `../faio-deps` 查找编译器，本机无该目录时需额外传入 `-DCMAKE_C_COMPILER` 和 `-DCMAKE_CXX_COMPILER`。

**常用 CMake 配置项说明**

| 配置项 | 说明 | 默认/预设行为 |
| --- | --- | --- |
| `FAIO_BUILD_MODULES` | 是否构建 C++20 模块目标 | Linux/macOS `main` 预设默认 `ON`，Windows 默认 `OFF`；首次纯头文件构建设为 `OFF` |
| `FAIO_BUILD_TESTS` | 是否编译单元测试（需 GoogleTest） | 首次上手设为 `OFF` |
| `FAIO_USE_WORKSPACE_DEPS` | 是否从 `../faio-deps` 读取依赖 | Windows 预设默认 `ON`（用 vcpkg 需设为 `OFF`），macOS 预设默认 `OFF` |
| `FAIO_ENABLE_TLS` | 是否启用 TLS（需 OpenSSL 3.5+） | `main` 预设默认启用 |
| `FAIO_ENABLE_PROCESS` | 是否启用异步进程组件 | `main` 预设默认启用 |
| `CMAKE_C_COMPILER` / `CMAKE_CXX_COMPILER` | 覆盖预设编译器 | `linux-main-*` 默认指向 `clang-23` / `clang++-23`，可覆盖为本机 `clang` / `clang++` |

#### CMake 预设一览

`CMakePresets.json` 的 configure、build、test 预设共用 `<平台>-<特性>-<构建类型>` 命名，产物输出至 `target/cmake-build-<preset>/`：

| 平台 | 主线预设（稳定特性） | 全特性预设（含实验层） |
| --- | --- | --- |
| Linux | `linux-main-release` / `linux-main-debug` | `linux-all-release` / `linux-all-debug` |
| macOS | `mac-main-release` / `mac-main-debug` | `mac-all-release` / `mac-all-debug` |
| Windows clang-cl | `windows-clang-main-release` / `debug` | `windows-clang-all-release` / `debug` |
| Windows MinGW | `windows-mingw-main-release` / `debug` | `windows-mingw-all-release` / `debug` |
| Windows MSVC | `windows-msvc-main-release` / `debug` | `windows-msvc-all-release` / `debug` |

> `all` 预设额外开启实验层，目前要求 **Linux + GCC 16.1.x + libstdc++ 16 + C++26**。macOS 与 Windows 日常开发使用 `main` 预设。

日常开发配置、编译与测试三步命令（以 Linux Debug 为例）：

```sh
cmake --preset linux-main-debug
cmake --build --preset linux-main-debug -j4
ctest --preset linux-main-debug
```

完整构建矩阵见 [scripts/README.md](../scripts/README.md)。

### 3. 运行示例

Linux：

```sh
./target/cmake-build-linux-main-release/examples/quickstart
```

macOS 将路径中的 `linux` 替换为 `mac`。Windows：

```powershell
.\target\cmake-build-windows-msvc-main-release\examples\quickstart.exe
```

终端直接输出如下内容：

```text
Hello, world!
```

## Bazel 构建

### 1. 依赖说明

依赖通过 `MODULE.bazel`（BCR 与 `http_archive`）在首次构建时自动拉取，无需提前安装 spdlog、GoogleTest、vcpkg 或 xrepo。查看锁定依赖图：

```sh
bazel mod graph
```

### 2. 配置与编译

仓库在 `.bazelversion` 中锁定了 Bazel 9.2.0（建议通过 Bazelisk 自动切换）。

**macOS**（需使用 LLVM 22；Homebrew LLVM 23 的 `SDKSettings.json` 会触发 Bazel 9 头文件检查报错）：

```sh
export PATH="$(brew --prefix llvm@22)/bin:$PATH"
export CC="$(command -v clang)"
bazel build --config=faio_headers --config=faio_tls --config=faio_process \
  -- //... //benchmark:all -//tests/...
```

**Linux**

```sh
export CC="$(command -v clang)"
bazel build --config=faio_headers --config=faio_tls --config=faio_process \
  -- //... //benchmark:all -//tests/...
```

**常用 Bazel 配置项说明**

| 配置开关 | 作用 |
| --- | --- |
| `--config=faio_headers` | 启用纯头文件模式与 C++23 |
| `--config=faio_tls` | 启用 TLS 支持 |
| `--config=faio_process` | 启用异步进程支持 |
| `--config=faio_epoll` | Linux 下切换为 epoll 后端（不传时默认 io_uring；macOS 自动用 kqueue） |
| `--config=faio_modules` | 启用 C++20 模块目标（未传时自动跳过模块目标） |

目标范围中，`//...` 覆盖库与示例，`//benchmark:all` 包含基准程序，`-//tests/...` 跳过单元测试。Windows 下需自行配置 clang-cl 工具链，建议优先使用 CMake。

### 3. 运行示例

```sh
bazel run --config=faio_headers --config=faio_tls --config=faio_process //examples:quickstart
```

macOS 与 Linux 需按上一步预先设置 `PATH` 和 `CC`。

## XMake 构建

### 1. 安装依赖

需要 xmake 3.0.1+。可选择系统包、vcpkg 或 xrepo：

| 平台 | 安装方式 |
| --- | --- |
| Linux | Debian/Ubuntu：`sudo apt install -y libspdlog-dev liburing-dev libssl-dev libgoogle-perftools-dev`；Red Hat/Fedora：`sudo dnf install -y spdlog-devel liburing-devel openssl-devel gperftools-devel` |
| macOS | 推荐 vcpkg：`"$VCPKG_ROOT/vcpkg" install --triplet arm64-osx --x-feature=protocols`；仅需 spdlog 时可执行 `brew install spdlog` |
| Windows | `& "$env:VCPKG_ROOT\vcpkg.exe" install --triplet x64-windows --x-feature=protocols` |

若使用 xrepo 管理全部依赖，先拉取并进入环境 shell：

```sh
xrepo install spdlog openssl
xrepo env -b "spdlog,openssl" bash
```

TLS 同样要求 OpenSSL 3.5+；系统软件源版本不足时改用 vcpkg 或 xrepo。

### 2. 配置与编译

**macOS / Linux**

```sh
xmake f -c -y -m release --toolchain=clang \
  --cxx="$(command -v clang++)" --ld="$(command -v clang++)" \
  --faio_tls=y --faio_process=y --faio_benchmarks=y \
  --faio_modules=n --faio_tests=n
xmake build
```

macOS 使用前需将 Homebrew LLVM 加入 `PATH`；若依赖通过 vcpkg 安装，还需配置 `PKG_CONFIG_PATH`（Intel Mac 将 `arm64-osx` 改为 `x64-osx`）：

```sh
export PATH="$(brew --prefix llvm)/bin:$PATH"
export PKG_CONFIG_PATH="$VCPKG_ROOT/installed/arm64-osx/lib/pkgconfig:$PKG_CONFIG_PATH"
```

**Windows**（PowerShell，需已设置 `VCPKG_ROOT` 并完成 vcpkg 安装）：

```powershell
xmake f -c -y -m release --toolchain=msvc `
  --faio_tls=y --faio_process=y --faio_benchmarks=y `
  --faio_modules=n --faio_tests=n
xmake build
```

**常用 xmake 配置项说明**

| 配置项 | 作用 |
| --- | --- |
| `--faio_tls=y/n` | 启用或关闭 TLS |
| `--faio_process=y/n` | 启用或关闭异步进程 |
| `--faio_benchmarks=y/n` | 是否编译基准测试 |
| `--faio_modules=y/n` | 是否编译 C++20 模块目标 |
| `--faio_tests=y/n` | 是否编译单元测试 |
| `--faio_io_uring=y/n/auto` | 控制 io_uring（默认 `auto`，Linux 自动探测，macOS 关闭） |

### 3. 运行示例

```sh
xmake run quickstart_header
```

## 集成到你的项目

faio 提供**头文件**和 **C++20 模块**两种集成方式，同一个最终程序二选一即可。

### 头文件方式（CMake）

将仓库放到 `third_party/faio`，在工程的 `CMakeLists.txt` 中引入并链接 `faio::faio`（按需追加 `faio::tls` 或 `faio::process`）：

```cmake
cmake_minimum_required(VERSION 3.20)
project(my_app LANGUAGES CXX)

set(FAIO_BUILD_MODULES OFF CACHE BOOL "" FORCE)
set(FAIO_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/faio)

add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE faio::faio)
# 如启用了 TLS 或异步进程，按需追加：
# target_link_libraries(my_app PRIVATE faio::tls faio::process)
```

源码中通过 `#include <faio/faio.hpp>` 引入全部已启用的公开接口，或按需包含细分头文件（清单见 [API 介绍](api/index.md#包含哪个头文件)）。

## faio 模块支持

除头文件外，faio 支持通过 C++20 模块方式导入：`import faio;` 导入核心接口与已启用的 TLS/进程扩展，或按需导入 `faio.coroutine`、`faio.io`、`faio.net` 等子模块。

模块构建要求 **CMake 3.28+**、**Ninja 1.11+** 以及支持 C++20 模块与 C++23 标准的编译器。使用 Clang 时，`clang++` 与 `clang-scan-deps` 必须来自同一份 LLVM 安装；macOS 需使用 Homebrew LLVM（Apple Clang 无法完成模块扫描）。GCC 环境见 [模块接入说明](../cxx-module/README.md#接入项目)。

### 源码集成

想先快速验证本机模块工具链是否就绪，可以在仓库根目录直接编译独立的模块示例：

```sh
cmake -S examples/module -B target/cmake-build-module-example -G Ninja \
  -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Release
cmake --build target/cmake-build-module-example
./target/cmake-build-module-example/quickstart_module
```

接入自己的 CMake 工程时，把 faio 仓库放到 `third_party/faio`，引入 `cxx-module` 子目录并链接 `faio::module`：

```cmake
cmake_minimum_required(VERSION 3.28)
project(my_app LANGUAGES CXX)

add_subdirectory(third_party/faio/cxx-module faio-modules)
add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE faio::module)
set_target_properties(my_app PROPERTIES
    CXX_SCAN_FOR_MODULES ON
    CXX_EXTENSIONS OFF)
```

随后在 `main.cpp` 中直接写 `import faio;`。即便后续开启了 TLS 或异步进程，链接目标和导入语句也不需要改动。

### 安装包接入

默认安装只包含核心模块；如果需要 TLS 或异步进程，在配置时加上 `-DFAIO_ENABLE_TLS=ON` 或 `-DFAIO_ENABLE_PROCESS=ON`（TLS 同样需要 OpenSSL 3.5+），未启用的组件不会被打进安装包。

先构建并安装模块包：

```sh
cmake -S cxx-module -B target/cmake-build-module-provider -G Ninja \
  -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Release \
  -DFAIO_ENABLE_IO_URING=OFF
cmake --build target/cmake-build-module-provider
cmake --install target/cmake-build-module-provider --prefix "$PWD/target/faio-module-prefix"
```

消费工程通过 `find_package(faioModules CONFIG REQUIRED)` 查找安装包，配置时把 `CMAKE_PREFIX_PATH` 指向上面的安装前缀，链接目标保持为 `faio::module`：

```sh
cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_PREFIX_PATH="$PWD/target/faio-module-prefix"
```

```cmake
find_package(faioModules CONFIG REQUIRED)
add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE faio::module)
set_target_properties(my_app PROPERTIES CXX_SCAN_FOR_MODULES ON CXX_EXTENSIONS OFF)
```

启用了 TLS 或进程的安装包会自动传递对应的第三方依赖。如果希望在配置阶段强制检查安装包里确实包含这两个组件，可以写成 `find_package(faioModules CONFIG REQUIRED COMPONENTS tls process)`。由于模块安装包分发的是接口源码并由下游重建 BMI，消费端需要与提供方使用兼容的编译器、标准库和构建配置。

### Bazel 和 xmake

在仓库内直接运行模块示例同样很简洁。

Bazel：

```sh
export CC="$(command -v clang)"
bazel run --config=faio_modules //examples:quickstart_module
```

xmake（指定支持 C++ 模块的 Clang）：

```sh
xmake f -c -y -m release --toolchain=clang \
  --cxx=/path/to/llvm/bin/clang++ --ld=/path/to/llvm/bin/clang++ \
  --faio_modules=y
xmake run quickstart_module
```

#### Bazel 下游项目

如果下游项目通过 Bzlmod 接入本地源码，依赖目录中的 faio 需要保留根目录的 `MODULE.bazel`、`BUILD.bazel`、`REPO.bazel`、`tools/experimental_compiler.cpp`、`bazel/std_module.bzl`，以及 `include/` 和 `cxx-module/`。在下游项目的 `MODULE.bazel` 中声明依赖与工具链扩展：

```python
module(name = "my_app")
bazel_dep(name = "faio", version = "0.0.0")
local_path_override(module_name = "faio", path = "third_party/faio")
bazel_dep(name = "rules_cc", version = "0.2.25")

cc = use_extension("@rules_cc//cc:extensions.bzl", "cc_configure_extension")
use_repo(cc, "local_config_cc_toolchains")
```

下游 `BUILD.bazel` 直接依赖 `@faio//cxx-module:faio`：

```python
load("@rules_cc//cc:cc_binary.bzl", "cc_binary")

cc_binary(
    name = "my_app",
    srcs = ["main.cpp"],
    deps = ["@faio//cxx-module:faio"],
)
```

在下游项目根目录的 `.bazelrc` 中配置模块扫描与编译参数，`CC` 指向选定的 Clang：

```text
startup --output_user_root=target/bazel/state
common --repo_contents_cache=
build --symlink_prefix=target/bazel/
build:faio_modules --repo_env=CC
build:faio_modules --repo_env=BAZEL_USE_LEGACY_MACOS_TOOLCHAIN=1
build:faio_modules --extra_toolchains=@local_config_cc_toolchains//:all
build:faio_modules --features=-supports_start_end_lib
build:faio_modules --features=cpp_modules
build:faio_modules --experimental_cpp_modules
build:faio_modules --cxxopt=-std=c++23
build:faio_modules --cxxopt=-Xclang=-fmodule-file-home-is-cwd
build:faio_modules --cxxopt=-Xclang=-fmodules-embed-all-files
```

配置好后即可执行 `bazel run --config=faio_modules //:my_app`。Linux 下若要使用 epoll，追加 `--@faio//:io_uring=off`；启用 TLS 或进程时追加 `--@faio//:tls=true`、`--@faio//:process=true`，依赖目标仍为 `@faio//cxx-module:faio`。

#### xmake 下游项目

需要 xmake 3.0.1 及以上版本，以及能通过 pkg-config 找到的 spdlog。macOS 先选定 Homebrew LLVM：

```sh
faio_cxx="$(brew --prefix llvm)/bin/clang++"
export PATH="$(dirname "$faio_cxx"):$PATH"
```

在 faio 的 Fedora 开发容器中改用系统自带的 Clang 与标准库：

```sh
faio_cxx=/usr/sbin/clang++
export LD_LIBRARY_PATH="/usr/lib64${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
```

先在 faio 仓库根目录单独构建模块库：

```sh
export XMAKE_CONFIGDIR="$PWD/target/xmake/config-module"
xmake f -P cxx-module -c -y -m release -o target/xmake/cxx-module --toolchain=clang \
  --cxx="$faio_cxx" --ld="$faio_cxx" --faio_io_uring=n
xmake build -P cxx-module faio_module
```

下游应用从源码消费时，将 faio 放在 `third_party/faio/`（模块入口会自动加载仓库的 `tools/xmake/common.lua`），应用的 `xmake.lua` 写法如下：

```lua
set_project("my_app")
set_languages("c++23")
includes("third_party/faio/cxx-module")

target("my_app")
    set_kind("binary")
    set_policy("build.c++.modules", true)
    set_policy("build.c++.modules.std", false)
    add_files("main.cpp")
    add_deps("faio_module")
```

然后在应用根目录配置并运行：

```sh
export XMAKE_CONFIGDIR="$PWD/target/xmake/config-app"
xmake f -P . -c -y -m release -o target/xmake --toolchain=clang \
  --cxx="$faio_cxx" --ld="$faio_cxx" --faio_io_uring=n
xmake build -P . my_app
xmake run -P . my_app
```

开启 TLS 或进程只需加上 `--faio_tls=y` 或 `--faio_process=y`，`add_deps("faio_module")` 无需修改。若需要分发模块包，可在仓库根目录执行 `xmake install -P cxx-module -o "$PWD/target/faio-module-prefix" faio_module`，安装前缀会一并包含接口源码、模块元数据和共享头。下游以包形式消费时保留完整前缀，开启 `build.c++.modules` 重建 BMI，并将 spdlog 等系统依赖加入目标；完整示例可参考 [verify_xmake_consumers.py](../scripts/verify_xmake_consumers.py)。

更多目标名、模块列表与限制说明见[faio 模块支持](../cxx-module/README.md)。

实验模块 `import faio.experimental;` 需要 Linux + GCC 16.1 + C++26，默认关闭，具体用法见[faio 模块支持](../cxx-module/README.md#实验模块)与[实验性接口](api/experimental.md)。

[认识 faio](learn-faio.md) · [API 介绍](api/index.md) · [API 查询](api-reference.md)
