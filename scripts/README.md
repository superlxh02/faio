# 构建与验证脚本

日常配置、编译和单元测试直接使用根目录的 CMake 预设。`scripts/` 下的脚本用于独立下游消费验证、实验依赖准备、Windows 工具链引导与源码打包。

## 下游消费验证

四个 `verify_*` 脚本都在 `target/verification/<tool>/` 下创建临时下游工程，不复用仓库构建缓存，用于验证源码和安装包的实际消费路径。

### verify_build_organization.py

统一调度脚本，按构建工具和后端组合运行下面三个验证脚本。每个组合作为独立 cell 执行，单个失败不中断其余组合，全部结束后汇总退出码。

```sh
python3 scripts/verify_build_organization.py --backend kqueue
python3 scripts/verify_build_organization.py --docker-image faio:dev --tool cmake --backend all --compiler /usr/bin/clang++
```

常用参数：

- `--tool`：可重复指定 `cmake`、`bazel`、`xmake`，默认全部运行。
- `--backend`：取 `all`、`epoll`、`io_uring`、`kqueue`；`all` 在 Linux 下跑 epoll 和 io_uring，在 macOS 下跑 kqueue。
- `--docker-image`：在指定 Linux 容器内执行（需已包含所选工具与依赖）；测试 io_uring 时自动加 `seccomp=unconfined`。
- `--compiler`：传给 CMake 和 xmake 的编译器路径；`--bazel-cc` 指定 Bazel 本地工具链的 clang；`--bazel` 指定 Bazel/Bazelisk 路径。
- `--xmake-offline`：开启 xmake 离线模式；`--dry-run` 仅打印将执行的命令。

### verify_cmake_consumers.py

分别构建并安装头文件包和模块包，移动安装前缀后用独立下游工程验证消费，覆盖 quickstart、foundation、核心、TLS、进程及 TLS+进程组合，并校验头文件包不含模块接口、模块包包含共享头。

```sh
python3 scripts/verify_cmake_consumers.py --compiler clang++
python3 scripts/verify_cmake_consumers.py --compiler clang++ --io-uring
```

`--compiler` 传给 `CMAKE_CXX_COMPILER`，`--io-uring` 在 Linux 下将后端切换为 io_uring（默认 epoll）。

### verify_bazel_consumers.py

在独立 Bzlmod 根工程中通过 `local_path_override` 引入 faio，验证头文件和模块两种消费形态，覆盖核心、TLS、进程及组合；模块形态还会检查修改导出声明或消费单元时的增量构建范围。

```sh
python3 scripts/verify_bazel_consumers.py --form both --suite all --jobs 4
```

参数：`--form`（`headers`/`modules`/`both`，默认 `both`）、`--suite`（`all`/`components`/`incremental`，默认 `all`，`incremental` 仅用于模块）、`--io-uring`（`auto`/`on`/`off`，Linux 默认 `off`，其余默认 `auto`）、`--jobs`（默认 4）、`--bazel`（默认 `bazel`）。

### verify_xmake_consumers.py

在隔离的 xmake 工程中验证源码消费头文件与模块（覆盖核心、TLS、进程与组合），再安装模块包并移动前缀，由独立工程验证安装消费。

```sh
python3 scripts/verify_xmake_consumers.py --compiler "$(command -v clang++)" --offline
```

`--compiler` 必填（`clang++` 路径）；`--io-uring` 切换 Linux 后端；`--offline` 启用 xmake 私有网络模式。

## 依赖引导与打包

| 文件 | 用途 |
| --- | --- |
| `bootstrap_experimental_deps.py` | 准备日常构建的 stdexec checkout，或为独立实验副本拉取、离线重建并校验对照源码 |
| `experimental_dependencies.lock.json` | 锁定 stdexec、standalone Asio、Flare 与 Flare native fiber 的 Bazel 源码归档 |
| `bootstrap_windows.ps1` | 下载并校验 Windows 依赖源码与 MinGW 工具链 |
| `windows_environment.ps1` | 将 MSVC、Clang 或 MinGW 环境导入当前 PowerShell 进程 |
| `windows-dependencies.json`、`windows-mingw-packages.json` | Windows 依赖与工具链包清单 |
| `package_source.py` | 生成发布源码包、文件清单与 SHA256 摘要 |

### 实验依赖

无参执行时在 `../faio-deps/src/stdexec` 拉取或校验 CMake 构建用的 stdexec checkout（可用 `--dependency-root` 修改路径）：

```sh
python3 scripts/bootstrap_experimental_deps.py
```

准备独立实验副本与共享归档缓存：

```sh
python3 scripts/bootstrap_experimental_deps.py --experiment-root "$FAIO_EXPERIMENT" \
  --archive-dir "$FAIO_ARCHIVES" --with-flare-bazel
```

板端测试同步已校验的 `third_party/`、归档缓存、同版脚本与锁文件以及本机构建好的二进制后，仅执行离线校验：

```sh
python3 "$FAIO_EXPERIMENT/scripts/bootstrap_experimental_deps.py" \
  --experiment-root "$FAIO_EXPERIMENT" --archive-dir "$FAIO_ARCHIVES" \
  --offline --verify-only --with-flare-bazel
```

加 `--offline` 可从缓存离线重建本机实验副本；缓存缺失、摘要不符或源码被修改均报错。源码分别位于 `third_party/stdexec`、`third_party/asio-standalone` 和 `third_party/flare`，`third_party/manifest.json` 记录各仓库的 URL、tag、commit、SHA256、源码树摘要及入口头文件（Flare 固定提交无上游标签，`tag` 为 `null`）。

- Asio 对照使用 standalone 头文件（`-DASIO_STANDALONE -I"$FAIO_EXPERIMENT/third_party/asio-standalone/include"`）。
- stdexec 对照以 `third_party/stdexec/include` 为头文件根目录；faio 的 `FAIO_STDEXEC_SOURCE_DIR` 仍接受 Git checkout 或锁定的 vcpkg 包。
- Flare 对照将锁定源码复制到独立工作区并保留原始 `third_party/` 以便复核，使用 Bazel 7.5.0 配合 `--noenable_bzlmod --repository_disable_download --distdir="$FAIO_ARCHIVES"` 离线构建。

### 源码包

```sh
python3 scripts/package_source.py --output target/faio-source.tar.gz
```

归档包含源码、示例、基准、单元测试与用户文档，排除开发过程资料、本地缓存和构建产物。

### Windows

`bootstrap_windows.ps1` 按 `windows-dependencies.json` 与 `windows-mingw-packages.json` 下载并校验依赖及 MinGW 工具链，`windows_environment.ps1` 将 MSVC、Clang 或 MinGW 环境导入当前 PowerShell 会话。
