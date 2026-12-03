# Performance benchmarks

[简体中文](README.md) | **English**

These benchmarks cover coroutine scheduling, coroutine frame allocation, file and CPU workloads, user blocking pools, and TCP servers. Aside from the two TCP server binaries, every program writes CSV to stdout for script aggregation. Benchmarks are kept outside the test suite, run manually, and have no CI regression gate.

C++ benchmarks require a C++23 compiler, spdlog, and the platform thread library. The CMake target `asio_tcp_benchmark` also needs standalone Asio. Tokio reference programs live under `benchmark/*/tokio-benchmark/` with dependencies pinned by `Cargo.lock`, and Cargo places their binaries in `target/cargo/release/`. Fix optimization flags, worker count, and CPU affinity before comparing runtimes.

## Build and run

All three build systems write into separate subdirectories under `target/`. Benchmarks always build against the header-only library and do not require faio module support.

### CMake

CMake presets enable `FAIO_BUILD_BENCHMARKS` by default (the Linux mainline preset uses Clang 23; on macOS use `mac-main-release`):

```sh
cmake --preset linux-main-release
cmake --build --preset linux-main-release -j4
```

Binaries are written to `target/cmake-build-linux-main-release/benchmark/`.

### Bazel

Bazel is pinned to 9.2.0. Benchmark targets are tagged `manual`, so name them explicitly:

```sh
bazel build --config=faio_headers //benchmark:faio_coro_benchmark
bazel run --config=faio_headers //benchmark:faio_coro_benchmark -- 100000 batch
```

Outputs are linked under `target/bazel/bin/benchmark/`. Add `--config=faio_epoll` in Linux containers that block io_uring syscalls. Bzlmod fetches the pinned Asio release automatically.

### xmake

Requires xmake 3.0.1+. Benchmarks are off by default and only registered when header targets are enabled:

```sh
xmake f -c -y -m release --faio_benchmarks=y
xmake build faio_coro_benchmark
xmake run faio_coro_benchmark 100000 batch
```

For `asio_tcp_benchmark`, set `FAIO_ASIO_INCLUDE_DIR` to the directory containing `asio.hpp` before configuring. If the default compiler lacks C++23, pass `--toolchain=clang` with matching `--cxx` and `--ld` paths per [docs/getting-started.md](../docs/getting-started.md#xmake-构建).

## Programs

Windows excludes `faio_current_thread_benchmark` and `tcp_connect_load`. In CMake, `asio_tcp_benchmark` is built only when Asio is found.

| Program | Coverage |
| --- | --- |
| `faio_coro_benchmark` | Tasks, switching, synchronization primitives, concurrent workflows |
| `faio_current_thread_benchmark` | Single-thread runtime and blocking pool |
| `faio_frame_allocation_benchmark` | Cached coroutine frame allocation |
| `faio_frame_allocation_new_benchmark` | Global `new`/`delete` frame allocation |
| `faio_mpsc_ready_queue_benchmark` | Multi-producer ready queue |
| `faio_io_cpu_benchmark` | Regular file I/O and CPU-bound tasks |
| `faio_blocking_pool_benchmark` | Fixed and elastic user blocking pools |
| `faio_tcp_benchmark`, `asio_tcp_benchmark` | TCP server comparison |
| `tcp_echo_load` | Persistent-connection echo client (QPS and latency) |
| `tcp_connect_load` | Short-connection client (one request per connection) |

## Coroutines and frame allocation

```sh
./target/cmake-build-linux-main-release/benchmark/faio_coro_benchmark 100000 batch
./target/cmake-build-linux-main-release/benchmark/faio_coro_benchmark 100000 sampled
./target/cmake-build-linux-main-release/benchmark/faio_frame_allocation_benchmark 2000000
./target/cmake-build-linux-main-release/benchmark/faio_frame_allocation_new_benchmark 2000000
cargo build --manifest-path benchmark/coro/tokio-benchmark/Cargo.toml --release --locked
```

`batch` divides total elapsed time by operation count; `sampled` reads the clock per operation and reports percentiles. Interpret the two modes separately. Per-scenario operation units are documented in [coro/README_EN.md](coro/README_EN.md). Bazel and xmake accept the same runtime arguments.

Both frame-allocation binaries keep workloads in a separate translation unit with LTO disabled so allocations are not optimized away. On Linux, set `LD_PRELOAD` to tcmalloc to compare against the system allocator.

## Files and CPU

```sh
mkdir -p target/perf-files
./target/cmake-build-linux-main-release/benchmark/faio_io_cpu_benchmark target/perf-files 4096 4 all
cargo build --manifest-path benchmark/io/tokio-benchmark/Cargo.toml --release --locked
```

The final argument selects `io`, `cpu`, or `all`; `4096` is the number of 4 KiB operations. The target directory must already exist, and the benchmark creates and removes its own test files inside it. Always state whether a reported result measures warm page-cache throughput, cold reads, or durable writes.

## User blocking pool

```sh
./target/cmake-build-linux-main-release/benchmark/faio_blocking_pool_benchmark fixed 64
./target/cmake-build-linux-main-release/benchmark/faio_blocking_pool_benchmark elastic 64
```

Both policies measure idle pool and current-thread runtime construction/teardown. Dispatch latency runs from just before submission to closure entry, using a 2 ms sparse interval for both direct and `spawn_blocking` submissions. Cold bursts arrive every 90 ms with a 50 ms elastic keep-alive so one run spans multiple reclamation cycles; each burst submits 16 jobs that block for 1 ms each. Warm throughput tests a minimal job and a 20000-round integer loop.

`blocking_threads` in the CSV counts user blocking-pool worker threads only. Cold-burst rows record peak thread count before the burst and after submitting the full batch.

## TCP

Start the server and load generator in separate terminals:

```sh
./target/cmake-build-linux-main-release/benchmark/faio_tcp_benchmark 127.0.0.1 9000 4 echo
```

```sh
./target/cmake-build-linux-main-release/benchmark/tcp_echo_load 127.0.0.1 9000 4 64 64 10 1
```

`tcp_echo_load` arguments: host, port, client threads, connections, payload bytes, measurement seconds, warmup seconds. Output reports checksum-validated QPS, mean latency, P99, and errors. `tcp_connect_load` takes host, port, concurrent clients, payload bytes, measurement seconds, and warmup seconds.

Tokio server:

```sh
cargo build --manifest-path benchmark/tcp/tokio-benchmark/Cargo.toml --release --locked
```

## Measurement rules

- Fix protocol, workload, worker count, CPU affinity, warmup, and compiler flags; run implementations one at a time.
- Keep profilers, sanitizers, builds, and plotting outside the timed window. Run each round in a fresh process, archive per-run CSVs along with source/binary digests, mean, sample standard deviation, and CV, and keep outliers intact.
- QPS counts requests completed inside the window; latency samples also include slow requests started inside the window and completed after it. The mean of per-run P99 values differs from the P99 of pooled samples. When errors or timeouts occur, record the cause and the affected interval.
