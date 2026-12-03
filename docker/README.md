# Docker 工具链

**简体中文** | [English](README_EN.md)

本目录提供预装 GCC 16.1、Clang 23 及项目系统依赖的镜像，支持 x86_64 与 aarch64。所有 `docker build` 命令都在仓库根目录执行，构建上下文为 `.`。

| Dockerfile | 编译器 | 用途 |
| --- | --- | --- |
| `dev-image.dockerfile` | Clang 23 + GCC 16.1 | CLion / Dev Container 开发调试环境 |
| `duild-all.dockerfile` | GCC 16.1 | 全特性构建与安装（含实验组件） |
| `build-main.dockerfile` | Clang 23 + GCC 16.1 | 稳定特性构建与安装 |

根目录的 `Dockerfile` 与 `duild-all.dockerfile` 内容一致。

## 构建与运行

```sh
docker build -f docker/dev-image.dockerfile -t faio:dev .
docker build -f docker/duild-all.dockerfile -t faio:all .
docker build -f docker/build-main.dockerfile -t faio:main .
docker build -t faio:all .
```

构建 `faio:all` 与 `faio:main` 时会编译全部 C++ 示例、单元测试、基准程序及 `benchmark/{coro,io,tcp}/tokio-benchmark` 三个锁定版本的 Tokio 对照程序，最后执行 `cmake --install` 安装到 `/usr/local`。产物写入 `target/cmake-build-linux-{all,main}-<构建类型>/`，构建阶段不运行依赖宿主内核的 I/O 测试。

常用构建参数：

- `BUILD_TYPE`：`Release`（默认）或 `Debug`。
- `BUILD_JOBS`：`--parallel` 并发度，默认 `4`。
- `BASE_IMAGE`：覆盖默认的 `fedora:45`（替换镜像需自带 Clang 23 与对应系统依赖）。
- `KOJI_ADDRESS`：仅在当前构建中覆盖官方 RPM 源的 DNS 解析（HTTPS 证书仍按域名校验）。

```sh
docker build -f docker/build-main.dockerfile --build-arg BUILD_TYPE=Debug --build-arg BUILD_JOBS=2 -t faio:main-debug .
docker run --rm --security-opt seccomp=unconfined faio:all ctest --preset linux-all-release
docker run --rm -it -v "$PWD:/workspace/faio" -w /workspace/faio faio:dev
```

io_uring 依赖宿主内核且需要容器放开相应系统调用，因此运行测试时加了 `--security-opt seccomp=unconfined`；在默认 seccomp 下使用 epoll 请传入 `-DFAIO_ENABLE_IO_URING=OFF`。

## 依赖与编译器布局

- **系统库**：通过 Fedora dnf 全局安装 spdlog、GoogleTest、Asio、OpenSSL、liburing 和 gperftools，CMake 配置阶段无需联网。`/opt/vcpkg` 保留一份 vcpkg 供按需使用，镜像构建本身不依赖它。实验用 stdexec 按 `scripts/experimental_dependencies.lock.json` 拉取到 `/opt/faio-deps/src/stdexec` 并软链至 `/usr/local/include`。
- **GCC 16.1**：来自 SHA256 校验的 Fedora `16.1.1-2.fc44` RPM，装于 `/opt/gcc-16.1`，`/usr/bin/gcc` 与 `/usr/bin/g++` 指向该工具链，`LD_LIBRARY_PATH` 包含配套 libstdc++。
- **Clang / clangd**：`dev-image` 与 `build-main` 安装完整 Clang 23 并通过 `--gcc-toolchain=/opt/gcc-16.1/usr` 使用 GCC 16.1 标准库；`duild-all` 与根目录 `Dockerfile` 不安装 Clang 编译器，仅从 `clang-tools-extra` 提取 `clangd` 及其运行库，以满足实验工具链校验（镜像内无 clang、clang-tidy、LLD、LLDB）。
- **CLion 兼容库**：额外安装 `openssl3-libs`。Fedora 45 仅自带 OpenSSL 4，而 CLion 的 Rider/radler 索引后端仍链接 `libssl.so.3`，缺失会导致退出码 134 崩溃。

## Dev Container

`.devcontainer/devcontainer.json` 复用 `dev-image.dockerfile`。CLion 会将容器标记为 `jb-devcontainer-<name>`，因此 `name` 只能包含小写字母、数字、`.`、`_`、`-`（包含空格、`·`、`/`、`+` 会报 `invalid tag ... invalid reference format`）。

开发镜像内置 Bazel 9.2.0（按 `.bazelversion` 下载官方发行包并校验 SHA256，`/usr/local/bin/bazel` 为自动定位工作区根的包装脚本）与 xmake 3.0.9（从校验源码包编译安装）。三套构建产物统一收敛在 `target/` 下，devcontainer 将 `target/` 挂为命名数据卷：

| 构建系统 | 输出目录 |
| --- | --- |
| CMake | `target/cmake-build-<preset>/` |
| Bazel | `target/bazel/`（由 `.bazelrc` 固定 `--output_user_root` 与 `--symlink_prefix`） |
| xmake | `target/xmake/`（`xmake.lua` 设置 `builddir`，容器设置 `XMAKE_CONFIGDIR`） |

### clice 与 clangd

开发镜像将 SHA256 校验的 [clice](https://clice.io) 1.0.0 解压至 `/root/.local`（二进制在 `/root/.local/bin/clice`，保留 `lib/clang/23` 并加入 `PATH`）。`postCreateCommand` 会运行 `cmake --preset linux-all-debug` 并将 `target/compile_commands.json` 链接到对应的编译数据库。

- 可在本地 `clice.toml` 中将编译数据库指向 `target`，并将索引缓存放到 `/tmp/faio-clice-cache`，避免 macOS 共享挂载 `/workspace` 的文件系统语义限制。该配置文件不随源码发布。
- VS Code 通过 `clice-io.clice` 扩展启用 clice 并关闭 clangd（`clangd.enable: false`）；Zed 需从扩展市场安装 clice 扩展，并在本地 `.zed/settings.json` 中将 `lsp.clice.binary.path` 设为容器内的 `/root/.local/bin/clice`。
- GCC 16.1 的 `-freflection` 与 `<meta>` 不在 clice 内置 Clang 23 支持范围内，反射文件在 clice 下仍会显示诊断，但实际构建由 GCC 执行，不受影响。

## CMake 预设与分配器

预设命名规则为 `{平台}-{特性}-{构建类型}`（configure、build、test 同名）：Linux 为 `linux-{all,main}-{release,debug}`，macOS 为 `mac-{all,main}-{release,debug}`，Windows 为 `windows-{clang,mingw,msvc}-{all,main}-{release,debug}`。实验组件仅支持 Linux + GCC 16.1 + 配套 libstdc++，macOS 与 Windows 的稳定构建使用 `main`（macOS 需将 Homebrew LLVM 23 的 `bin` 加入 `PATH`）。CLion 工具链配置见 [CLion.md](CLion.md)。

`FAIO_ALLOCATOR=AUTO|SYSTEM|TCMALLOC` 控制进程分配器：`AUTO` 在 Linux 且未开启检测器时优先使用 tcmalloc，其余场景使用系统分配器；`TCMALLOC` 要求 Linux 与可用的 gperftools 且不可与检测器混用。链接 tcmalloc 替换进程全局 `malloc`/`new`，协程帧缓存与大帧池配置照常生效（`FAIO_COROUTINE_FRAME_USE_GLOBAL_NEW` 默认 `OFF`）。下游消费安装包时，若手动通过 `target_compile_options` 添加检测器，需显式传入 `-DFAIO_ALLOCATOR=SYSTEM` 或使用 `FAIO_SANITIZERS`。

工具链来源：[Fedora GCC](https://packages.fedoraproject.org/pkgs/gcc/gcc/)、[Fedora Clang 23](https://packages.fedoraproject.org/pkgs/llvm/clang/fedora-45.html)、[clangd 包](https://packages.fedoraproject.org/pkgs/llvm/clang-tools-extra/)、[vcpkg 固定发行版](https://github.com/microsoft/vcpkg/releases/tag/2026.10.16)。
