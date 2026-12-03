# Coroutine and frame-allocation benchmarks

[简体中文](README.md) | **English**

`faio_coro_benchmark.cpp` and `tokio-benchmark/` execute the same set of workflows: ready tasks, yielding, spawn/join, synchronization primitives, and structured concurrency. Both sides validate return values and operation counts so the compared workloads match.

## Build and run

CMake (coroutine benchmark only):

```sh
cmake --preset linux-main-release
cmake --build --preset linux-main-release --target faio_coro_benchmark -j4
./target/cmake-build-linux-main-release/benchmark/faio_coro_benchmark 100000 batch
./target/cmake-build-linux-main-release/benchmark/faio_coro_benchmark 100000 sampled
cargo build --manifest-path benchmark/coro/tokio-benchmark/Cargo.toml --release --locked
```

Bazel registers all benchmark targets under `//benchmark`:

```sh
bazel run --config=faio_headers //benchmark:faio_coro_benchmark -- 100000 sampled
```

xmake runs by target name directly:

```sh
xmake f -c -y -m release --faio_benchmarks=y
xmake run faio_coro_benchmark 100000 sampled
```

All three build systems compile these targets against the header-only library; faio module support is not needed.

## Measurement modes

| Mode | Output | Notes |
| --- | --- | --- |
| `batch` | ns/op, ops/s | Total elapsed time divided by operation count, with no per-operation clock reads |
| `sampled` | Mean latency, P50/P90/P99 | Per-operation samples including clock and recording overhead |

One operation is a single yield, message, round trip, or 32-task group depending on the row. Do not sum nanosecond figures across rows. `timer_calibration` only measures clock overhead.

## Covered workflows

- Ready tasks, `yield`, `spawn`/`join`, and `block_on` from an external thread.
- Same-worker handoff, cross-runtime handoff, and external wakeups.
- Uncontended and contended `Mutex`, `Semaphore`, `ConditionVariable`, `Latch`, and `Barrier`.
- `Mpsc` fast-path completion, backpressure, and multi-producer delivery.
- `join`, `join_all`, `scope`, and `select` startup, joining, and draining.

## Notes on Tokio comparisons

Tokio does not have one-to-one counterparts for every primitive: condition-variable and latch cases pair `Notify` with counters, and `scope` uses `JoinSet`. They compare happy-path workflows with different API semantics. Rust ready futures can also be inlined, whereas a C++ lazy `Task` usually owns a coroutine frame, which shows up in allocation and switch costs.

## Frame allocation and other programs

`current_thread_benchmark.cpp` compares driving on the calling thread against a single background worker. `frame_allocation_benchmark.cpp` creates small, 512-byte, and 4 KiB frames via factories in a separate translation unit and measures burst allocation. Both the cached and global-`new` binaries disable LTO:

```sh
./target/cmake-build-linux-main-release/benchmark/faio_frame_allocation_benchmark 2000000
./target/cmake-build-linux-main-release/benchmark/faio_frame_allocation_new_benchmark 2000000
```

Bazel targets are `//benchmark:faio_frame_allocation_benchmark` and `//benchmark:faio_frame_allocation_new_benchmark` (same names in xmake). On Linux, run the global-`new` binary with `LD_PRELOAD` pointing to tcmalloc to compare allocators.

## Comparability

Worker count, CPU set, compiler, and idle policy all shift the numbers. Record your exact configuration, separate warmup from measured rounds, and keep per-round variance. Full program list and measurement rules are in [benchmark/README_EN.md](../README_EN.md).
