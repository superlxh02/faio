# 术语表

这里按字母顺序与主题整理 faio 文档中反复出现的核心概念。

## Async / 异步

异步代码指通过 `co_await` 编写、在等待期间能够让出线程的代码，使大量任务可以在少数工作线程上并发推进。异步不等于并行：任务既可以在单线程上交错执行，也可以在多线程上同时运行。

## Awaitable / Awaiter / 可等待对象

能写在 `co_await` 右侧的表达式或对象统称为**可等待对象（Awaitable）**；编译器或 `operator co_await` 将其转换为 **Awaiter**，由 Awaiter 实现三个控制方法：

- `await_ready()`：检查结果是否已就绪，返回 `true` 时不挂起并直接继续执行。
- `await_suspend(handle)`：尚未就绪时挂起当前协程，并把协程句柄 `handle` 登记到运行时或外部事件源。
- `await_resume()`：协程恢复后调用，向 `co_await` 表达式交付最终结果或重抛异常。

faio 的 `Task<T>`、I/O 操作、定时器和同步原语等待均属于可等待对象；自定义外部操作可继承 `AwaiterFacade`，通过 `on_suspend` 与 `on_resume` 接入 `co_await`。

## `co_await`

C++ 协程的挂起运算符。写在可等待对象之前，用于等待一项异步操作完成：若操作未就绪，当前协程保存现场并让出线程；操作完成后，协程从该挂起点恢复执行并取得返回值。只能在协程函数内部使用，不能出现在普通函数（如 `main()`）中。

## `co_return`

协程函数的结束语句，用于替代普通函数的 `return`。返回 `Task<void>` 时写 `co_return;` 结束任务；返回 `Task<T>` 时写 `co_return value;` 将结果写入结果槽并唤醒等待方。函数体内只要出现 `co_await` 或 `co_return`，就不能再使用普通的 `return`。

## Coroutine / 协程

可以挂起并在之后从挂起点恢复执行的函数。C++20 协程属于**无栈协程（Stackless Coroutine）**：挂起时不保存整个线程调用栈，编译器仅将参数、局部变量和挂起位置保存在协程帧中。因此协程切换开销极低，但挂起操作只能发生在直接包含 `co_await` 的协程函数体内部（不能从嵌套的普通同步子函数里直接挂起）。

## Coroutine Frame / 协程帧

编译器为单次协程调用分配的一块状态内存，用来存放参数副本、局部变量、当前挂起点、返回结果槽以及异常和停止状态。未启动的 `Task` 销毁时会直接释放协程帧；任务交给运行时后，协程帧在执行结束且结果被领取（或 `JoinHandle` 析构）时释放。注意，协程帧不会延长引用或指针参数所指外部对象的生命周期。

## `std::coroutine_handle` / 协程句柄

标准库提供的底层非拥有型句柄，指向一个已分配的协程帧，用于在外部恢复（`resume()`）或销毁（`destroy()`）挂起的协程。faio 调度器内部通过它驱动任务流转；业务代码通常使用更高层的 `Task` 或 `JoinHandle`，无需直接操作协程句柄。

## Continuation / 后续协程

在 `co_await child` 中挂起等待 `child` 完成的父协程。`child` 记录该父协程的句柄作为自己的 continuation，待 `child` 执行完毕后，通过对称转移直接恢复父协程。

## Executor / Scheduler / 执行器与调度器

执行器负责推进任务，调度器决定任务在哪个线程上、何时运行。faio 的调度器在编译期固定为 `DefaultScheduler`（即 `domain_scheduler`），任务不经动态虚表。调度器引用通过线程本地的 `execution_thread_binding` 传递。

## Expected

`faio::Expected<T>` 是 `std::expected<T, faio::Error>` 的别名。faio 的 I/O 操作用它把失败作为值返回，调用方必须先检查成功状态再解引用，不会自动转为异常。

## Future

表示一个尚未完成操作的结果对象，C++ 标准库对应 `std::promise` / `std::future`。faio 用协程 `Task<T>` 表达异步计算，在编写方式上更接近顺序代码，底层同样围绕挂起与结果交付完成调度。

## I/O 域（`io_domain`）

`io_domain` 是 faio 完成端的统一抽象，持有后端包装、操作槽池与完成消费者，负责仲裁完成、取消、关闭与停机并发布终态。同一时刻只有一个线程消费完成事件。

## JoinHandle

`spawn()` 返回的结果句柄。通过 `co_await` 领取任务结果，通过 `request_stop()` 提出协作停止请求，通过 `done()` 非阻塞查询状态。销毁句柄不会取消任务。

## `promise_type` / 承诺对象

C++ 协程的定制点类型，定义了协程帧的分配方式、初始与最终挂起策略，以及 `co_return` 如何保存返回值或异常。`faio::Task<T>::promise_type` 在初始挂起阶段选择始终挂起，从而实现了 `Task` 的惰性语义，并负责结果槽存储与停止令牌传递。

## Proactor / Reactor

两种 I/O 完成模型。Proactor 由操作系统完成整个操作后再通知程序（如 `io_uring`、IOCP）；Reactor 只通知就绪，程序仍需自行发起系统调用（如 `epoll`、`kqueue`）。faio 将 Reactor 封装为与原生 Proactor 一致的完成语义，上层使用同一套接口。

## Runtime / 运行时

运行时包含调度器及配套的定时器、I/O 和线程池等基础设施。faio 提供两种模式：`MULTI_THREAD` 使用多个 worker 驱动任务并支持工作窃取；`CURRENT_THREAD` 由调用 `block_on()` 的线程驱动，不创建额外 worker。

## `stop_token` / 停止令牌

`std::stop_token` 用于观察协作式停止请求。在 faio 协程中通过 `co_await this_coro::stop_token()` 获取，`JoinHandle::request_stop()` 或任务组的 `request_stop()` 用于发出停止请求。任务自行检查令牌并决定退出时机，不会被强制销毁。

## Symmetric Transfer / 对称转移

一种不增加 C++ 调用栈深度的协程切换机制。当一个协程结束并恢复其 continuation、或挂起切换到另一个协程时，调度器直接将控制权交给目标协程句柄（等价于尾调用），不会在栈上层层叠加栈帧，从而避免深层 `co_await` 链导致的栈溢出。

## Task

`faio::Task<T>` 是 faio 最基本的并发与调度单元，将 C++ 协程封装为惰性、移动独占且一次性消费的任务对象：调用协程函数只创建协程帧，交给 `co_await`、`spawn()` 或 `block_on()` 时才启动；不可复制，也不可重复等待。

## 并发与并行

并发（concurrency）指多个任务交替推进，并行（parallelism）指多个任务在同一时刻于不同 CPU 核心上同时执行。并行一定并发，并发不一定并行。faio 既支持多 worker 并行，也支持单 worker 并发。

## 协作取消

一种停止方式：请求方发出停止信号后不强行终止线程或销毁协程帧，由任务在安全点检查停止令牌并自行退出，从而有机会执行清理逻辑。

## 工作窃取

一种多线程负载均衡策略：空闲的 worker 从其他 worker 的队列中窃取就绪任务来执行。faio 多线程运行时默认启用，单个任务可通过 `.with_no_stealing()` 禁止被窃取。

## 结构化并发

一种管理子任务生命周期的方式：子任务在词法作用域内创建，作用域返回前必须等待它们全部退出。`scope`、`task_group`、`with_stream` 与 `complete_before` 均遵循这一原则，避免产生悬空后台任务。

## 阻塞池

独立于协程 worker 的线程池，用于执行 `spawn_blocking()` 提交的阻塞同步函数，以及 Reactor 后端上的普通文件操作。阻塞池中的同步调用不会阻塞协程 worker。

[专题首页](topics/index.md) · [教程](learn-faio.md)
