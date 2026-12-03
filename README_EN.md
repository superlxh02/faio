<div align="center">

<img src=".github/site/assets/favicon.svg" width="84" height="84" alt="faio logo" />

# faio

**High-Performance Cross-Platform Async I/O Runtime in Modern C++**

[![C++23](https://img.shields.io/badge/C%2B%2B-23-5061cf?style=flat-square&logo=cplusplus&logoColor=white)](docs/getting-started.md)
[![C++20 Modules](https://img.shields.io/badge/C%2B%2B20-Modules-7c3aed?style=flat-square)](cxx-module/README.md)
[![Platforms](https://img.shields.io/badge/Platform-Linux%20%7C%20macOS%20%7C%20Windows-12a594?style=flat-square)](docs/getting-started.md)
[![License](https://img.shields.io/badge/License-Apache--2.0-blue?style=flat-square)](LICENSE)

[Website](https://superlxh02.github.io/faio/) · [Quick start](docs/getting-started.md) · [Learn faio](docs/learn-faio.md) · [Topics](docs/topics/index.md) · [API guide](docs/api/index.md) · [API reference](https://superlxh02.github.io/faio/api/)

[简体中文](README.md) | **English**

</div>

`faio` uses `faio::Task<T>` coroutines to organize asynchronous code, providing runtime scheduling, structured concurrency, networking, filesystem I/O, synchronization primitives, and error handling. It ships as a header-only library by default and supports C++20 modules.

The I/O backend is selected at compile time: `io_uring` or `epoll` on Linux, `kqueue` on macOS, and `IOCP` on Windows.

## Highlights

- **Unified coroutine model**: Lazy, move-only `faio::Task<T>` with `co_await` suspension and symmetric transfer without manual callback chains.
- **Proactor model**: Exposes a unified completion-based async I/O interface across Linux (`io_uring` / `epoll`), macOS (`kqueue`), and Windows (`IOCP`).
- **Work-stealing scheduler**: Supports `MULTI_THREAD` (work-stealing) and `CURRENT_THREAD` modes with configurable task scheduling attributes.
- **Sync-to-async bridging**: Integrates blocking functions and external callback APIs into `faio::Task<T>` via `spawn_blocking` and `AwaiterFacade`.
- **Structured concurrency & cancellation**: Includes `join`, `join_all`, `select`, `scope`, `task_group`, cooperative cancellation via `std::stop_token`, and ordered shutdown.
- **Batteries included**: TCP / UDP / Unix domain sockets, async filesystem operations, coroutine sync primitives, `Expected<T>` + `faio::match`, OpenSSL TLS, and async subprocesses.

## At a Glance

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
<summary>More examples: concurrent composition / C++20 modules / C++26 experimental entry</summary>

**Concurrent composition**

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

**C++20 modules**: Replace `#include <faio/faio.hpp>` with `import faio;`. The rest of the code stays unchanged, and `<coroutine>` does not need to be included separately. Submodule entry points are listed in [cxx-module/README.md](cxx-module/README.md).

**C++26 experimental entry (no `main()`, runtime annotation options; Linux + GCC 16.1 + C++26)**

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

## Modules & Capabilities

| Area | Capabilities | Docs |
| --- | --- | --- |
| **Tasks & composition** | `Task<T>`, `spawn`, `join`, `select`, `scope`, `task_group`, `SerialDomain`, `SharedTask` | [Topics](docs/topics/concurrency.md) · [API](docs/api/tasks.md) |
| **Runtime & bridging** | Single/multi-thread work-stealing, `spawn_blocking`, `AwaiterFacade`, graceful shutdown | [Bridging](docs/topics/bridging.md) · [Shutdown](docs/topics/shutdown.md) |
| **Networking & TLS** | TCP, UDP, Unix domain sockets, async DNS, OpenSSL TLS (`FAIO_ENABLE_TLS`) | [Network](docs/api/network.md) · [TLS](docs/api/tls.md) |
| **Files & stdio** | Async files and directories, buffered adapters, coroutine `stdio` | [Filesystem](docs/api/filesystem.md) · [Stdio](docs/api/stdio.md) |
| **Sync & timers** | Timers, I/O timeouts, mutexes, condvars, semaphores, latches, barriers, MPSC | [Sync](docs/topics/sync.md) · [Time](docs/api/time.md) |
| **Errors & matching** | `Expected<T>` (`std::expected`), `faio::match`, partial progress, logging | [Errors](docs/topics/errors.md) · [Match](docs/api/match.md) |
| **Process & experimental** | Async subprocesses (`FAIO_ENABLE_PROCESS`), C++26 entry & `stdexec` interop | [Process](docs/api/process.md) · [Experimental](docs/api/experimental.md) |

## Quick Build

Minimal Linux build for `quickstart` (see [docs/getting-started.md](docs/getting-started.md) for full dependencies, macOS, and Windows toolchains):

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
<summary>Bazel, xmake builds & CMake presets</summary>

### Bazel (9.2.0) & xmake (3.0.1+)

Both support header-only and module builds over the same `include/faio/` implementation:

```sh
# Bazel (point CC to a Clang release supporting C++ modules)
export CC="$(command -v clang)"
bazel test --config=faio_headers //...
bazel test --config=faio_modules --config=faio_tls --config=faio_process //...
bazel run --config=faio_modules //examples:quickstart_module
```

```sh
# xmake (macOS Homebrew LLVM example; use /usr/sbin/clang++ in the Linux dev container)
faio_cxx="$(brew --prefix llvm)/bin/clang++"
xmake f -c -y -m release --toolchain=clang \
  --cxx="$faio_cxx" --ld="$faio_cxx" --faio_modules=y
xmake test -j 4
xmake run quickstart_module
```

For header-only builds, pass `--config=faio_headers` to Bazel, or omit `--faio_modules=y` and run `xmake build quickstart_header` with xmake. All build outputs go under `target/` (`target/cmake-build-<preset>/`, `target/bazel/`, `target/xmake/`, and `target/cargo/`).

### CMake presets & options

Configure, build, and test share the same preset names, each with `release` and `debug` variants:

| Platform | Mainline (stable) | All (with experimental) |
| --- | --- | --- |
| Linux | `linux-main-*` | `linux-all-*` |
| macOS | `mac-main-*` | `mac-all-*` |
| Windows clang-cl | `windows-clang-main-*` | `windows-clang-all-*` |
| Windows MinGW | `windows-mingw-main-*` | `windows-mingw-all-*` |
| Windows MSVC | `windows-msvc-main-*` | `windows-msvc-all-*` |

The experimental layer requires Linux, GCC 16.1.x, matching libstdc++ 16, and C++26 (`scripts/bootstrap_experimental_deps.py` fetches its pinned dependencies). Common CMake options:

- `FAIO_ENABLE_IO_URING`: switches between `io_uring` and `epoll` on Linux at compile time.
- `FAIO_ENABLE_TLS`, `FAIO_ENABLE_PROCESS`: enables OpenSSL TLS and async subprocesses.
- `FAIO_BUILD_HEADERS`, `FAIO_BUILD_MODULES`: selects header-only or module targets (modules require CMake 3.28+).
- `FAIO_BUILD_EXAMPLES`, `FAIO_BUILD_TESTS`, `FAIO_BUILD_BENCHMARKS`, `FAIO_INSTALL`: toggles examples, tests, benchmarks, and install exports.

</details>

## Integration

### Header-only (CMake)

Install `spdlog`, add faio via `add_subdirectory` (or `find_package(faio CONFIG REQUIRED)` after installing), and link `faio::faio`:

```cmake
set(FAIO_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(FAIO_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FAIO_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/faio)
target_link_libraries(my_app PRIVATE faio::faio)
```

`faio::faio` propagates C++23, include paths, threads, `spdlog`, and any enabled TLS or process dependencies. Keep linking `faio::faio` and including `<faio/faio.hpp>` when optional components are turned on.

### C++20 modules

After installing the module package, use `find_package(faioModules CONFIG REQUIRED)` and link `faio::module`. Bazel consumers depend on `//cxx-module:faio`; xmake consumers use `add_deps("faio_module")`. The consumer must match the provider's compiler, standard library, and build settings; see [cxx-module/README.md](cxx-module/README.md).

<details>
<summary>Docker development & build images</summary>

| File | Purpose |
| --- | --- |
| [docker/dev-image.dockerfile](docker/dev-image.dockerfile) | CLion / Dev Container environment (Clang 23, GCC 16.1, Bazel 9.2.0, xmake 3.0.9) |
| [docker/duild-all.dockerfile](docker/duild-all.dockerfile) | GCC 16.1 all-feature build |
| [docker/build-main.dockerfile](docker/build-main.dockerfile) | Clang 23 stable-feature build |
| [Dockerfile](Dockerfile) | Default all-feature build (matches `duild-all.dockerfile`) |

Build commands and container setup are in [docker/README_EN.md](docker/README_EN.md).

</details>

## Further Reading

- [Quick start](docs/getting-started.md): toolchains, dependencies, and downstream integration.
- [Learn faio](docs/learn-faio.md): walkthroughs, core topics, and [glossary](docs/glossary.md).
- [API guide](docs/api/index.md) · [API reference](docs/api-reference.md): public headers and Doxygen search.
- [Examples](examples/README.md) · [Benchmarks](benchmark/README_EN.md) · [Scripts](scripts/README.md) · [Site tools](.github/site/README.md).

> Project documentation and Doxygen comments are written in Chinese.

## License

[Apache-2.0](LICENSE)
