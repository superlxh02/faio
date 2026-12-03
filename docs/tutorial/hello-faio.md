# Hello faio

这一章通过仓库里的第一个示例 [`examples/quickstart.cpp`](../../examples/quickstart.cpp) 带你入门。可以先阅读以下程序：这个程序非常简单，创建一个协程任务打印 `Hello, world!`，然后 `main` 函数通过 `block_on` 接口驱动这个任务运行。

## 完整代码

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

如果已经按[快速开始](../getting-started.md)编好了项目，直接运行 `quickstart` 就能看到终端输出 `Hello, world!`。

这段代码首先将 `hello()` 的返回类型声明为 `faio::Task<void>`，构建出一个异步任务；任务内部调用 `faio::stdio::println` 并通过 `co_await` 异步等待标准输出完成，随后以 `co_return` 结束任务；最后在 `main()` 中调用 `faio::block_on(hello())`，在主线程上驱动这个异步任务运行至结束。

## 创建异步程序

```cpp
faio::Task<int> func() {
  co_return 1;
}
```

在 faio 中，只要把函数的返回类型声明为 `faio::Task<T>`，并在函数体内部使用 `co_await` 或 `co_return`，它就会被视为一个异步任务。例如上面的 `func()` 返回 `faio::Task<int>`，代表一个最终产出 `int` 值 `1` 的异步任务。同时，由于 `faio::Task<T>` 本身实现了 awaitable 接口，因此可以直接在另一个协程里通过 `co_await` 调用它，例如写下 `int val = co_await func();`，当前协程就会挂起等待 `func()` 执行完成，恢复后直接拿到返回值 `1`（若 `T` 为 `void`，`co_await` 则只等待任务执行结束）。

`Task<T>` 是 faio 中调度和并发的基本单元，本质上是一个 C++ 协程：模板参数 `T` 表示任务最终返回的结果类型，如果任务只关心执行是否完成而不需要返回值（如前面的 `hello()`），则使用 `faio::Task<void>`。

需要注意的是，faio 的 `Task` 是**惰性**的。调用 `func()` 或 `hello()` 时，函数体里的代码不会马上执行，它只是分配并初始化协程帧，然后停在起点；如果只写一行 `func();` 而不去 `co_await` 或 `spawn` 它，任务就永远不会运行，编译器通常也不会报错。同时，`Task` 是移动独占、不可复制的，一个协程帧始终只归单一所有者管理。

## 驱动异步任务运行：block_on

因为 `faio::Task<T>` 是惰性的，任务创建后必须由外部驱动才会真正执行。但受限于 C++ 语言标准，`main()` 函数本身无法成为协程（不能在 `main()` 里直接写 `co_await`），这使得 C++ 编写异步代码时会比较割裂，无法像 Go 或者 Rust 一样保持逻辑统一。

为此，faio 推荐一种清晰的工程组织方式：**让 `main()` 只充当启动与配置的作用，由用户自己定义一个主异步任务（即逻辑上定义一个 `faio::Task<T>` 来充当原本由 `main()` 承载的核心主流程）**：

- 在 `main()` 中仅完成运行时参数配置（如需要），然后调用 `faio::block_on(...)` 阻塞驱动主异步任务直到结束；
- 业务逻辑统一写进协程里，遇到无法改造成异步的耗时同步阻塞操作，通过 `faio::spawn_blocking()` 转交阻塞池，避免直接卡住调度线程。

```cpp
faio::Task<int> async_main() {
  co_await faio::stdio::println("Hello, world!");
  co_return 0;
}

int main() {
  // 如有需要，可在此先配置运行时参数
  return faio::block_on(async_main());
}
```

在这段推荐结构里，`block_on()` 会启动默认运行时，在当前线程上持续驱动传入的 `async_main()`，直到它彻底执行完毕再将返回值（或未捕获的异常）带回 `main()`。一旦进入 `async_main()` 内部，等待其他任务就全部使用 `co_await`；在工作线程内部误调 `block_on()` 会直接抛出 `std::logic_error`。

## `stdio::println` / `stdio::print`：异步标准输出

`faio::stdio::print` 和 `faio::stdio::println` 是 faio 提供的异步格式化标准输出接口。它们的本质都是返回 `faio::Task<Expected<void>>`（即 `faio::Task<T>`）的协程任务，因此可以直接通过 `co_await` 异步等待，并支持与 `std::format` 一致的格式串（如 `faio::stdio::println("value={}", 42)`）：

- `stdio::print(...)`：将格式化后的文本异步写入标准输出。
- `stdio::println(...)`：写入标准输出并在末尾自动追加换行（对应写入标准错误的是 `eprint` / `eprintln`）。

由于标准输出底层在阻塞服务中执行，如果直接用同步阻塞的方式写 I/O，当前工作线程会在写入完成前原地卡住，同线程上的其他任务全得干等。换成 `co_await faio::stdio::println(...)` 后，当前协程会在这一行挂起，把线程交还给运行时去跑别的任务；等输出完成，运行时再把 `hello()` 从下一行唤醒，执行 `co_return;` 结束任务（标准异步输出流详细接口见[标准输入输出](../api/stdio.md)）。

[教程首页](../learn-faio.md) · [下一章：TCP 回显服务器 →](tcp-echo-server.md)
