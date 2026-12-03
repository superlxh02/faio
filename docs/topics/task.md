# faio::Task\<T\>

在 faio 里，几乎所有异步代码最终都会落到 `faio::Task<T>` 上。它把一个 C++ 协程包装成惰性、移动独占的任务对象：调用返回 `Task<T>` 的函数时，只会分配并初始化协程帧，不会马上执行函数体；直到调用方通过 `co_await`、`spawn()` 或 `block_on()` 消费它，任务才真正进入运行时开始推进。

理解 `Task<T>` 的生命周期、属性继承以及取消和清理机制，是写好后面并发组合和优雅停机的前提。

## 可被 `co_await`

`faio::Task<T>` 本身实现了 C++ 协程的 awaitable 接口（`operator co_await`），因此可以直接在另一个协程里被 `co_await` 等待并取回结果：

```cpp
#include <faio/faio.hpp>

using namespace std::chrono_literals;

faio::Task<int> fetch(int id) {
  co_await faio::time::sleep(10ms);
  co_return id * 2;
}

faio::Task<int> compute() {
  const int a = co_await fetch(10);         // 直接等待临时 Task
  auto b_task = fetch(20);
  const int b = co_await std::move(b_task); // 具名 Task 需通过 std::move 移交
  co_return a + b;
}
```

需要注意，`Task` 的 `operator co_await` 接收右值引用以体现一次性消费所有权：直接 `co_await fetch(10)` 时传入的是临时对象；如果先把任务存进局部变量 `b_task`，等待时必须写 `co_await std::move(b_task)`，移交后原对象置空。

当协程执行到 `co_await` 时，当前调用方会挂起并将自己登记为子任务的后续（continuation），同时把自身的调度属性与停止令牌向下传递给子任务；子任务完成后，返回值 `T`（或未捕获异常）会直接交付给恢复后的调用方。若任务返回 `Task<void>`，`co_await` 表达式的值为 `void`，仅表示等待任务执行完毕。

## 惰性

接着上面的 `fetch`，再看一段常见的写法：

```cpp
faio::Task<void> use_task() {
  auto work = fetch(21);              // 只创建协程帧
  const int value = co_await std::move(work);
  faio::log::logger().info("value={}", value);
}
```

执行到 `auto work = fetch(21)` 时，参数 `21` 会被复制或移动到协程帧里，协程随即停在初始挂起点，函数体里的 `sleep` 并不会立刻开始。只有走到下一行 `co_await std::move(work)`，`fetch` 才真正启动，并在 10 毫秒后交回 `42`。

这种惰性设计在工程上很实用。一方面，任务可以像普通值一样先构造、存进容器或跨函数传递，把「描述工作」和「决定何时启动」拆开，创建任务的地方不会偷偷发起 I/O；另一方面，在启动之前你还可以继续给它附加调度属性或生命周期钩子。

未启动的 `Task` 始终由对象本身独占。移动它只会转移内部句柄，协程帧地址不变；如果一个未启动的 `Task` 直接离开作用域被销毁，协程帧也会被安全回收，函数体和清理逻辑都不会执行。

推动任务离开未启动状态有三个入口：`co_await` 在当前协程内直接等待结果，`spawn()` 把任务提交给运行时并换回一个 `JoinHandle`，`block_on()` 在普通线程上驱动事件循环直到任务完成。无论走哪条路，一个 `Task` 都只能被消费一次；再次等待同一个空任务会在编译期或运行期失败。如果确实需要多个地方同时观察同一份异步结果，应该使用 `SharedTask`。

## 协程帧生命周期与移动语义

围绕协程帧，`Task` 的生命周期可以清晰地分成四个阶段：

| 阶段 | 帧的所有者 | 可执行的操作 |
| --- | --- | --- |
| 创建、未启动 | `Task` 对象 | 移动、销毁、交给 `co_await` 或 `spawn()` |
| 已提交、运行中 | 运行时或 `JoinHandle` | 等待结果、请求停止 |
| 已完成、未领取 | 结果槽 | 领取一次值，或读取异常 |
| 已领取 | 无 | 任务对象为空，不再可等待 |

之所以禁止复制 `Task`、强制用移动转移所有权，是因为一个协程帧只能有一个所有者。未启动时销毁 `Task` 很安全；一旦任务交给了运行时或 `spawn()`，底层的 I/O 后端和等待队列可能正持有帧内地址，此时原 `Task` 对象会置空，所有权转由运行时和 `JoinHandle` 共同维护，外部绝不能绕开正常退出流程去销毁帧。

协程帧内部保存了参数副本、局部变量、挂起点、结果槽和停止状态。任务执行完毕后，结果槽会把返回值或异常稳稳存住，直到等待方领取结果或 `JoinHandle` 析构。需要留意的是，让 `JoinHandle` 直接析构只会释放结果槽，并不会取消仍在后台运行的任务。

另外，跨线程移动一个尚未启动的 `Task` 本身是安全的，但它无法替你延长借用数据的寿命。如果协程参数里带了指向栈上局部变量的引用、指针或迭代器，一定要确保这些对象存活到任务彻底结束。

## 调度属性与生命周期钩子

在任务提交之前，可以通过链式调用右值成员函数，为它附加调度策略或生命周期观察回调：

```cpp
auto unpinned = fetch(1).with_no_stealing();
auto pinned = fetch(2).with_bind_core();
auto observed = fetch(3).with_lifecycle(
    [] { /* 首次恢复前 */ },
    [](const faio::task_exit_t& exit) noexcept {
      if (exit.status_ == faio::task_exit_t::Kind::FAILED) {
        // 只观察失败，不改变结果传播
      }
    });
```

常用属性的作用如下：

| 属性 | 作用 |
| --- | --- |
| `with_no_stealing()` | 禁止当前任务及后代被其他 worker 窃取，固定在提交它的 worker 上运行 |
| `with_stealing()` | 显式请求允许跨 worker 窃取；若祖先已禁止，启动时告警并保留祖先限制 |
| `with_bind_core()` | 首次执行时绑定当前 worker 与已验证的 CPU，同时隐含禁止窃取 |
| `with_no_bind_core()` | 请求不绑核；若祖先已经绑核，该请求不生效 |
| `with_lifecycle(before, after)` | 首次恢复前调用 `before`，任务退出后调用 `after(task_exit_t)` |

这些属性都附着在任务对象上，只在首次启动时解析为一份生效策略，后续挂起恢复不会重新计算；任务一旦提交，就无法再修改。属性只影响调度行为和生命周期观察，不会改变任务的返回值、异常类型或取消语义。

使用绑核和生命周期钩子时有几点约束需要注意：

- `with_bind_core()` 依赖运行时事先通过 `set_worker_cpus()` 完成 CPU 亲和性配置并验证通过；如果当前 worker 没有绑定 CPU，启动时会直接抛出 `std::logic_error`。
- `with_lifecycle` 的 `before` 在首次恢复前同步执行，如果 `before` 抛异常，任务会直接以失败状态结束，而 `after` 依然会被调用一次以观察这次失败。
- `after` 必须是 `noexcept` 的同步回调，既不能 `co_await`，也不应做长时间阻塞操作；`exit.status_` 对应 `faio::task_exit_t::Kind` 的三种终态：`SUCCEEDED`（正常返回）、`FAILED`（未捕获异常，可通过 `exit.exception_` 读取）、`CANCELLED`（因协作取消退出）。由于任务执行期间可能发生 worker 迁移，`before` 和 `after` 不保证运行在同一个 OS 线程上。

## 属性继承：只允许收紧，禁止放宽

在一个嵌套很深的调用链里，如果每个子任务都要手工重复一遍调度约束，既容易漏掉也容易前后矛盾。faio 采用「默认继承、只允许收紧」的规则来保持语义一致：

1. 子任务默认继承父任务的调度属性，包括是否允许窃取和是否绑核。
2. 子任务可以在父任务的基础上继续收紧限制；如果尝试放宽限制，运行时会拒绝该请求、记录一次告警，并继续沿用父任务生效的限制。
3. 收紧只影响当前子任务及其后代，不会反过来影响父任务或同级的兄弟任务。
4. 组合器、`scope` 和 `task_group` 接纳的分支都遵守同一套继承规则；跨运行时投递需要先经 `on()`，带绑核或不可窃取约束的任务不能直接迁移。

### 规则 1：子任务默认继承父任务属性

父任务允许窃取，子任务默认就允许窃取；父任务禁止窃取或已经绑核，子任务默认也就保持同样的限制。

```cpp
faio::Task<void> parent() {
  co_await faio::spawn(child());           // child 继承 parent 的调度属性
  co_await faio::spawn(child().with_no_stealing());
}
```

继承发生在子任务**启动**的那一刻，而在 `child()` 被构造出来时还没有发生。构造出来的只是一个惰性任务对象，等到 `spawn()`、`co_await` 或 `block_on()` 真正启动它时，父任务的有效策略已经确定，子任务才会读取父上下文并与自己的配置合并。

### 规则 2：可以收紧，放宽会被拒绝

父任务的策略相当于给整棵子任务树画出了边界。子任务可以把边界收得更窄（例如把允许窃取收紧为禁止窃取，或把未绑核收紧为绑核），但不能突破父任务的限制：

- 父任务已经禁止窃取时，子任务调用 `with_stealing()` 不会生效，最终仍禁止窃取。
- 父任务已经绑核时，子任务调用 `with_no_bind_core()` 不会生效，最终仍保持绑核。

遇到放宽请求时，运行时只记录一次告警并继续按父策略执行，不会中断程序。如果某段工作确实需要更宽松的调度策略，应该在更高层的父任务上放宽，或者放到独立的不受限任务上下文里执行。

### 规则 3：收紧只向下传递

子任务额外加上的 `with_no_stealing()` 或 `with_bind_core()` 只会继续传给它自己派生的后代，同级的其他任务不受牵连：

```cpp
co_await faio::spawn(worker().with_no_stealing());
co_await faio::spawn(other_worker());   // 仍然沿用父任务的策略
```

这样局部热点代码可以放心地收紧自己的调度范围，不必改动整条调用链，也不用担心意外改变兄弟任务的负载均衡行为。

### 规则 4：组合器与跨运行时

`join`、`select`、`scope` 和 `task_group` 启动的各个分支，同样按启动时的父任务上下文继承调度属性。

除了运行时策略，静态调度器类型也会一并参与约束。平时写的 `Task<T>` 其实是 `Task<T, DefaultScheduler>` 的简写；父子任务、组合器和结果句柄必须使用相同的 `Scheduler` 类型，类型不匹配会在编译期被拦下来。

如果要把任务投递到另一个独立的运行时实例，需要先用 `on()` 包装，目标必须是已绑定的 `AnchoredRuntime`，且两侧的静态调度器类型一致。如果来源任务本身带有绑核或不可窃取约束，`on()` 会拒绝这次迁移，因为绑核任务依赖原 CPU 对应的 worker，不可窃取任务依赖当前运行时的本地队列，换一个运行时后这些前提就不再成立。遇到这种情况，应在目标运行时侧重新构造任务，把需要共享的数据按参数传过去，运行时不会在背后悄悄放宽约束。

## 对称转移

当一个协程 `co_await` 另一个 `Task` 时，faio 默认走对称转移路径。父协程在 `await_suspend` 里直接把子协程的句柄返回给编译器，由编译器就地切过去恢复子协程，中间不需要先绕回调度队列：

```cpp
faio::Task<int> inner() {
  co_await faio::time::sleep(1ms);
  co_return 42;
}

faio::Task<int> outer() {
  const int value = co_await inner();  // 父挂起，子直接在当前位置恢复
  co_return value + 1;
}
```

子协程运行到 `final_suspend` 时，再通过保存好的 continuation 直接把控制权交回父协程。这样一来，即使业务代码把协程拆成了很多层小函数，层层 `co_await` 既不会不断加深调用栈，也不会为每一层多付出一次入队调度开销。

这条路径要求父子任务处于同一个 worker、同一个调度器且允许直接恢复；是否真的发生挂起则由等待器的 ready 路径决定，业务代码无需关心。对称转移同样不改变所有权：父协程拥有子任务帧，等到表达式求值完毕后取走结果并销毁子帧。也正因为所有权要唯一转移，`co_await` 只接受右值 `Task`，直接等待左值会在编译期报错。

相比之下，`spawn()` 走的是提交路径：它把任务放进运行时队列并立刻返回一个 `JoinHandle`，后续等待通过结果槽完成，不会直接做对称转移。

## 协作取消

faio 不提供强行杀死协程的接口，所有取消都是协作式的。外部通过 `JoinHandle::request_stop()` 或作用域的 `request_stop()` 发出停止信号，正在运行的任务在等待点或循环检查点观察到这个信号，主动收尾或以 `OperationCancelled` 退出：

```cpp
faio::Task<void> worker() {
  auto token = co_await faio::this_coro::stop_token();
  while (!token.stop_requested()) {
    co_await faio::time::sleep(10ms);
  }
}

faio::Task<void> stop_worker() {
  auto handle = faio::spawn(worker());
  handle.request_stop();
  co_await handle;  // 等任务退出
}
```

理解协作取消的关键，在于分清「发出请求」和「任务已经退出」是两件事。`request_stop()` 只是把停止状态置位，可以安全地重复调用，它不会打断正在跑的线程，也不会立刻销毁协程帧。调用方发出请求后，仍要通过 `co_await handle` 或作用域排空等任务真正退出，才能安全释放它借用的资源。

停止令牌跟随任务上下文向下传播。通过 `co_await faio::this_coro::stop_token()` 可以拿到当前任务的令牌；父任务收到停止请求时，子任务通过继承上下文也能看到同一份请求。很多异步等待点（例如定时器和同步原语）在观察到停止时会抛出 `OperationCancelled`，这个异常可以像普通异常一样捕获，用来执行清理后再继续向上传递。

取消的响应速度取决于代码本身。如果任务里有长时间计算的循环，记得在每轮检查 `stop_requested()`；需要做阻塞调用时尽量使用支持取消的异步版本；退出清理则交给 `with_cleanup` 或 `scope`。另外，`join()` 默认不会因为一个分支失败就取消其他分支（需要快速失败时请用 `task_group` 的 `FAIL_FAST`），而 `spawn_detached()` 因为没有外部句柄，只能依赖父上下文或自定义令牌来停止。

## 异常处理

协程体里抛出的异常会被 promise 捕获并存进结果槽，直到有人通过 `co_await`、`JoinHandle::get()` 或 `block_on()` 领取结果时，再按原来的动态类型重新抛出：

```cpp
faio::Task<int> parse(bool valid) {
  if (!valid)
    throw std::invalid_argument("invalid input");
  co_return 42;
}

faio::Task<void> recover() {
  try {
    const int value = co_await parse(false);
    faio::log::logger().info("value={}", value);
  } catch (const std::invalid_argument& error) {
    faio::log::logger().error("parse failed: {}", error.what());
  }
}
```

因为任务是惰性的，调用 `parse(false)` 本身并不会立刻抛异常，异常只会在 `co_await` 处浮现，所以 `try` 块需要包住等待点。

一份异常默认只交付给一个等待者；需要多个地方共享同一份成功值或异常时，改用 `SharedTask`。在组合器里，`join()` 和 `join_all()` 都会先等全部分支退出，再按输入顺序重抛第一个异常；如果希望把成功、异常和停止统一作为值来检查，可以使用 `settle()` 或 `join_settled()`，把结果收进 `TaskOutcome`。

还要注意区分异常和 `Expected` 返回值：当任务签名是 `Task<Expected<U>>` 时，返回 `std::unexpected` 对任务本身来说属于正常完成，不会触发异常传播。拿到结果后，既可以用条件判断，也可以用 `faio::match(result, faio::ok(fn), faio::err(fn))` 同步分支处理（完整示例见[用模式匹配处理结果](errors.md#用模式匹配处理结果)）。至于 `spawn_detached()`，由于没有等待者去接结果槽里的异常，任务内部必须自行 `try/catch` 处理，避免异常逃出任务体。

## 清理函数

当任务退出时需要执行异步收尾操作（比如刷新缓冲、关闭连接或归还异步租约），RAII 析构函数无法 `co_await`，这时就该用 `with_cleanup(body, cleanup)`：

```cpp
auto job = faio::with_cleanup(
    [] { return fetch(1); },
    [](const faio::task_exit_t& exit) -> faio::Task<void> {
      co_await flush_log();
      if (exit.status_ == faio::task_exit_t::Kind::FAILED)
        co_await report(exit.exception_);
    });
const int value = co_await std::move(job);
```

`with_cleanup` 接收两个按值移入的工厂：`body` 创建主任务，`cleanup` 接收 `const faio::task_exit_t&` 并返回同一调度器的 `Task<void, S>`。组合帧会先运行 `body` 并等待它彻底结束，再启动 `cleanup`。无论主任务是正常完成（`SUCCEEDED`）、抛出异常（`FAILED`，包括 `body` 工厂在启动前就抛异常的情况），还是被协作取消（`CANCELLED`），`cleanup` 都恰好执行一次，而且里面可以自由 `co_await`。

`task_exit_t` 只在清理任务运行期间有效，如果清理任务内部又派生了后代任务，务必在清理返回前全部排空，避免留下悬空引用。最终结果的交付规则如下：

- 主任务成功且清理成功：交付主任务返回值；主任务成功但清理失败：抛出清理异常。
- 主任务失败且清理成功：重抛主任务原异常；主任务和清理双双失败：抛出 `CleanupError`，其中 `primary()` 保存主任务异常，`secondary()` 保存清理异常。
- 主任务被取消：清理完成后以 `OperationCancelled` 退出。

把 `with_lifecycle` 和 `with_cleanup` 分开看会更清楚：前者用于轻量的同步观测，后者专门负责可以挂起的异步收尾。

## 常见错误

- 在运行时 worker 线程里调用 `JoinHandle::get()` 或 `wait()`。这两个接口会阻塞当前线程，只适合在普通同步线程里用；协程内部应该用 `co_await handle`。
- 对左值 `Task` 直接写 `co_await`。等待一个任务会转交它的所有权，必须写成 `co_await std::move(task)`。
- 让 `JoinHandle` 离开作用域析构，误以为后台任务会跟着取消。析构句柄只会放弃领取结果，不会停止任务。
- 在 `spawn_detached()` 的任务体里没有捕获异常。后台分离任务没有等待者，异常逃出后无人接收。
- 在子任务上调用 `with_stealing()` 或 `with_no_bind_core()` 试图放宽父任务限制。启动时只会触发告警，实际仍沿用父策略。
- 把 `with_lifecycle` 的 `after` 回调当成异步清理来写，甚至试图在里面 `co_await`。`after` 是 `noexcept` 的同步回调，异步收尾应改用 `with_cleanup`。
- 把同一个 `Task` 反复 `co_await`。每个 `Task` 只能消费一次，多方观察同一结果应改用 `SharedTask`。
- 让协程帧捕获栈上临时对象的引用，导致任务真正启动时原对象早已销毁。

完整的任务接口与生命周期细则见[协程与并发](../api/tasks.md)。理解了单个任务之后，下一章我们来看多个任务如何通过组合器协同工作，见[协程并发组合](concurrency.md)。

[专题首页](index.md) · [下一章：协程并发组合 →](concurrency.md)
