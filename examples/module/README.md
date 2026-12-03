# faio 模块接入示例

[`quickstart.cpp`](quickstart.cpp) 只写 `import faio;`，通过 `faio::block_on` 并发等待两个任务得到 42，校验通过后返回退出码 0（不打印输出，也无需额外包含 `<coroutine>` 或导入 `std`）。

同目录下的 [`CMakeLists.txt`](CMakeLists.txt) 可直接作为下游项目的模板。模块列表和工具链要求见 [cxx-module/README.md](../../cxx-module/README.md)。

## 从源码接入

要求：CMake 3.28+、Ninja 1.11+、spdlog 以及支持 C++23 模块的编译器。使用 Clang 时，`clang++` 与 `clang-scan-deps` 需来自同一份 LLVM 安装（macOS 使用 Homebrew LLVM）。

在仓库根目录执行（默认关闭 io_uring）：

```sh
cmake -S examples/module -B target/cmake-build-module-example -G Ninja \
  -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Release
cmake --build target/cmake-build-module-example
./target/cmake-build-module-example/quickstart_module
```

将该目录复制到外部项目后，传入 `-DFAIO_SOURCE_DIR=/path/to/faio` 指定仓库路径。目标链接 `faio::module`，模块依赖由 CMake 自动扫描；构建时开启 TLS 或异步进程后，`import faio;` 会自动包含对应接口。

## 从安装包接入

先构建并安装模块包（示例将前缀放在仓库 `target/` 下）：

```sh
cmake -S cxx-module -B target/cmake-build-module-provider -G Ninja \
  -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Release \
  -DFAIO_ENABLE_IO_URING=OFF
cmake --build target/cmake-build-module-provider
cmake --install target/cmake-build-module-provider --prefix "$PWD/target/faio-module-prefix"
```

传入 `FAIO_MODULE_EXAMPLE_USE_PACKAGE=ON` 后，示例通过 `find_package(faioModules CONFIG REQUIRED)` 链接 `faio::module`（消费端需与安装端使用兼容的编译器、标准库和构建配置）：

```sh
cmake -S examples/module -B target/cmake-build-module-example-installed -G Ninja \
  -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Release \
  -DFAIO_MODULE_EXAMPLE_USE_PACKAGE=ON -DCMAKE_PREFIX_PATH="$PWD/target/faio-module-prefix"
cmake --build target/cmake-build-module-example-installed
./target/cmake-build-module-example-installed/quickstart_module
```

## 用 Bazel 或 xmake 运行

Bazel（需指向支持 C++ 模块的 Clang）：

```sh
export CC="$(command -v clang)"
bazel run --config=faio_modules //examples:quickstart_module
```

xmake（macOS 使用 Homebrew LLVM，Linux 开发容器改用 `/usr/sbin/clang++`）：

```sh
faio_cxx="$(brew --prefix llvm)/bin/clang++"
xmake f -c -y -m release --toolchain=clang \
  --cxx="$faio_cxx" --ld="$faio_cxx" --faio_modules=y
xmake run quickstart_module
```
