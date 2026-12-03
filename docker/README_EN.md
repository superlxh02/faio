# Docker toolchains

[简体中文](README.md) | **English**

These Dockerfiles package GCC 16.1, Clang 23, and the project's system dependencies for both x86_64 and aarch64. Run every `docker build` command from the repository root with `.` as the build context.

| Dockerfile | Compiler | Purpose |
| --- | --- | --- |
| `dev-image.dockerfile` | Clang 23 + GCC 16.1 | CLion / Dev Container development and debugging environment |
| `duild-all.dockerfile` | GCC 16.1 | Full build and install including experimental components |
| `build-main.dockerfile` | Clang 23 + GCC 16.1 | Stable build and install |

The root `Dockerfile` matches `duild-all.dockerfile`.

## Build and run

```sh
docker build -f docker/dev-image.dockerfile -t faio:dev .
docker build -f docker/duild-all.dockerfile -t faio:all .
docker build -f docker/build-main.dockerfile -t faio:main .
docker build -t faio:all .
```

Building `faio:all` or `faio:main` compiles all C++ examples, unit tests, benchmarks, and the three locked Tokio comparison binaries under `benchmark/{coro,io,tcp}/tokio-benchmark`, then runs `cmake --install` into `/usr/local`. Outputs land in `target/cmake-build-linux-{all,main}-<build-type>/`. No host-kernel I/O test runs during `docker build`.

Common build arguments:

- `BUILD_TYPE`: `Release` (default) or `Debug`.
- `BUILD_JOBS`: `--parallel` job count, default `4`.
- `BASE_IMAGE`: replaces the default `fedora:45` (the replacement must already ship Clang 23 and the listed dependencies).
- `KOJI_ADDRESS`: overrides DNS resolution for official RPM repos during that build only (HTTPS certificates are still verified by hostname).

```sh
docker build -f docker/build-main.dockerfile --build-arg BUILD_TYPE=Debug --build-arg BUILD_JOBS=2 -t faio:main-debug .
docker run --rm --security-opt seccomp=unconfined faio:all ctest --preset linux-all-release
docker run --rm -it -v "$PWD:/workspace/faio" -w /workspace/faio faio:dev
```

io_uring requires host kernel support and container syscall access, which is why the `ctest` command passes `--security-opt seccomp=unconfined`. Under the default seccomp profile, configure with `-DFAIO_ENABLE_IO_URING=OFF` to use epoll.

## Dependencies and compiler layout

- **System libraries**: Fedora dnf installs spdlog, GoogleTest, Asio, OpenSSL, liburing, and gperftools globally, so CMake needs no network access during configure. vcpkg is also placed at `/opt/vcpkg` for optional caller use, while the image build does not pull dependencies through it. Experimental stdexec is fetched per `scripts/experimental_dependencies.lock.json` into `/opt/faio-deps/src/stdexec` and symlinked under `/usr/local/include`.
- **GCC 16.1**: installed into `/opt/gcc-16.1` from SHA256-pinned Fedora `16.1.1-2.fc44` RPMs, with `/usr/bin/gcc` and `/usr/bin/g++` pointing there and the matching libstdc++ on `LD_LIBRARY_PATH`.
- **Clang / clangd**: `dev-image` and `build-main` install Clang 23 with `--gcc-toolchain=/opt/gcc-16.1/usr` against GCC 16.1's standard library. `duild-all` and the root `Dockerfile` omit the Clang compiler and extract only `clangd` plus its runtime libraries from `clang-tools-extra` so the experimental toolchain check passes without clang, clang-tidy, LLD, or LLDB present.
- **CLion compatibility**: `openssl3-libs` is installed explicitly because Fedora 45 ships OpenSSL 4 only, while CLion's Rider/radler indexing backend still links `libssl.so.3` (without it the backend exits with code 134).

## Dev container

`.devcontainer/devcontainer.json` reuses `dev-image.dockerfile`. CLion tags the image as `jb-devcontainer-<name>`, so `name` must be a valid Docker repository name containing only lowercase letters, digits, `.`, `_`, and `-` (spaces, `·`, `/`, or `+` fail with `invalid tag ... invalid reference format`).

The development image preinstalls Bazel 9.2.0 (pinned by `.bazelversion`, verified by SHA256, wrapped by `/usr/local/bin/bazel` to locate the workspace root) and xmake 3.0.9 (built from a checksummed source tarball). All three build systems write under `target/`, which the devcontainer mounts as a named Docker volume:

| Build system | Output directory |
| --- | --- |
| CMake | `target/cmake-build-<preset>/` |
| Bazel | `target/bazel/` (`.bazelrc` sets `--output_user_root` and `--symlink_prefix`) |
| xmake | `target/xmake/` (`xmake.lua` sets `builddir`; devcontainer sets `XMAKE_CONFIGDIR`) |

### clice and clangd

The development image unpacks SHA256-pinned [clice](https://clice.io) 1.0.0 into `/root/.local` (`/root/.local/bin/clice`, keeping `lib/clang/23`, added to `PATH`). `postCreateCommand` runs `cmake --preset linux-all-debug` and links `target/compile_commands.json` to the generated compilation database.

- A local `clice.toml` can point clice at `target` and put its index cache in `/tmp/faio-clice-cache` to avoid the filesystem limitations of the macOS shared mount at `/workspace`. This configuration file is not published with the source.
- VS Code activates clice via `clice-io.clice` and disables clangd (`clangd.enable: false`). For Zed, install the clice extension from the marketplace and set `lsp.clice.binary.path` to `/root/.local/bin/clice` in the local `.zed/settings.json`.
- GCC 16.1's `-freflection` and `<meta>` are outside clice's bundled Clang 23 dialect, so reflection files still report diagnostics in clice while actual compilation runs on GCC unaffected.

## CMake presets and allocator

Presets follow `{platform}-{features}-{build type}` across configure, build, and test: `linux-{all,main}-{release,debug}`, `mac-{all,main}-{release,debug}`, and `windows-{clang,mingw,msvc}-{all,main}-{release,debug}`. Experimental components require Linux, GCC 16.1, and matching libstdc++; macOS and Windows use `main` (macOS needs Homebrew LLVM 23 `bin` on `PATH`). CLion setup is in [CLion.md](CLion.md).

`FAIO_ALLOCATOR=AUTO|SYSTEM|TCMALLOC` selects the process allocator. `AUTO` picks tcmalloc on Linux when present and no sanitizer is enabled, and uses the system allocator elsewhere. `TCMALLOC` requires Linux and gperftools and cannot be paired with sanitizers. Linking tcmalloc replaces process-wide `malloc`/`new` while coroutine frame caching and the large-frame pool continue working (`FAIO_COROUTINE_FRAME_USE_GLOBAL_NEW` defaults to `OFF`). Downstream consumers adding sanitizers via `target_compile_options` should pass `-DFAIO_ALLOCATOR=SYSTEM` or declare them with `FAIO_SANITIZERS`.

Toolchain sources: [Fedora GCC](https://packages.fedoraproject.org/pkgs/gcc/gcc/), [Fedora Clang 23](https://packages.fedoraproject.org/pkgs/llvm/clang/fedora-45.html), [clangd package](https://packages.fedoraproject.org/pkgs/llvm/clang-tools-extra/), and [pinned vcpkg release](https://github.com/microsoft/vcpkg/releases/tag/2026.10.16).
