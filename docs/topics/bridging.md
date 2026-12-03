# 同步与异步桥接

faio 的设计理念是统一用 `faio::Task<T>` 协程异步任务来组织代码，让业务流程在协程世界里通过 `co_await` 自然流转。但在真实 C++ 工程中，除了 `main()` 入口本身无法直接写成协程之外，项目里也难免会碰到只提供同步阻塞接口或回调式异步接口的第三方库。

为此，faio 的桥接能力始终围绕一个目标：**让同步入口干净地驱动 `faio::Task<T>`，并尽可能将这些外部同步或回调接口异步化接入 `co_await` 体系**，让核心业务逻辑始终保持统一的协程风格。

## 桥接工具总览

- `block_on(task)`：用于程序最外层的同步入口（如 `main()`），启动事件循环并驱动根 `faio::Task<T>` 运行至完成。
- `spawn_blocking(function)`：将耗时阻塞的同步函数转交独立阻塞池执行，返回可 `co_await` 的等待句柄，避免卡死协程 worker。
- `faio::AwaiterFacade<Derived>`：通过 `on_suspend` 与 `on_resume` 接口，将第三方回调式异步 SDK 或自定义外部操作适配为可直接 `co_await` 的对象。

## `block_on()`：从同步入口驱动主异步任务

基于统一用 `faio::Task<T>` 组织代码的理念，faio 推荐让 `main()` 只承担运行时配置与启动职责，由用户自己定义一个根 `faio::Task<T>`（例如 `my_async_main()`）来承载原本由 `main()` 负责的核心主流程，再通过 `block_on()` 驱动它运行：

```cpp
int main() {
  // 如有需要，可在此先配置运行时参数
  const auto result = faio::block_on(my_async_main());
  // result 已经是同步的值
  return 0;
}
```

调用 `block_on()` 时，运行时会在当前线程上进入驱动循环，推进传入的根任务及其派生的异步工作，直到根任务彻底结束才把返回值交给调用方；如果协程体抛出了未捕获的异常，异常也会在这里按原类型重新抛出。

这里有一条硬性约束：**不能在运行时 worker 线程内部调用 `block_on()`**。在协程里想等另一个任务，应该用 `co_await` 或 `spawn()`，不要在 worker 上做同步阻塞等待；如果在 worker 里误调了 `block_on()`，实现会直接抛出 `std::logic_error`。

## `spawn_blocking()`：将阻塞同步函数异步化

假设项目里有一个只提供同步接口的库存查询函数，内部还会阻塞睡眠：

```cpp
int query_stock() {
  std::this_thread::sleep_for(50ms);
  return 6;
}
```

如果直接在协程里调用它，`sleep_for` 会把当前 worker 线程整个卡死 50 毫秒，排在这个 worker 上的其他几十上百个协程全都动弹不得。通过 `spawn_blocking()` 可以把它异步化为可等待对象：

```cpp
faio::Task<int> inventory_value() {
  auto stock = faio::spawn_blocking(query_stock);
  const int price = co_await query_price();   // 异步查询，和上面并发
  const int units = co_await stock;           // 这时再去领同步查询的结果
  co_return units * price;
}
```

提交到阻塞池后，后台线程执行 `query_stock` 的同时，当前协程可以继续推进异步的 `query_price()`，两者并发重叠；等到执行 `co_await stock` 时再汇总结果。

### 适用边界

判断是否需要放进阻塞池，主要看一件事：**这段同步代码会不会长时间霸占当前线程**。

- **适合交给阻塞池**：文件压缩或编解码、耗时较长的加密计算、只提供阻塞 API 的第三方 SDK，以及无法改造成异步的同步解析逻辑。
- **直接留在协程里**：几行纯内存计算无需跨线程提交，避免额外的调度和队列开销。
- **函数体限制**：交给 `spawn_blocking()` 的是普通同步函数，内部不能写 `co_await`。

完整可运行的示例见 [`examples/runtime/execution.cpp`](../../examples/runtime/execution.cpp)（目标名 `blocking_work`）。

## 阻塞池配置

用户阻塞池和协程 worker 使用两套相互独立的线程。默认采用弹性策略（`ELASTIC`）：启动时不预建线程，有任务提交时按需拉起，空闲超过保活时间后自动回收。如果服务有稳定的同步负载、希望避免冷启动建线程的抖动，可以改成固定池并设置线程上限：

```cpp
faio::runtime::configure(faio::ConfigBuilder{}
                             .set_blocking_pool_policy(
                                 faio::runtime::BlockingPoolPolicy::FIXED)
                             .set_max_blocking_threads(8)
                             .build());
```

此外还可以用 `set_blocking_keep_alive()` 调整弹性池的空闲保活时长，用 `set_blocking_queue_limit()` 限制排队上限。和所有默认运行时配置一样，这些设置必须在第一次调用 `block_on()` 或 `spawn()` 之前完成。

## `faio::AwaiterFacade`：将外部异步/回调接口接入 `co_await`

遇到自带异步回调机制的第三方 SDK（而非单纯阻塞函数）时，不需要把它丢进阻塞池干等，也不必把协程代码拆成回调函数。继承 `faio::AwaiterFacade<Derived>` 并实现 `on_suspend` 和 `on_resume`，就能直接为该操作提供 `operator co_await`：

```cpp
class DoublingOperation : public faio::AwaiterFacade<DoublingOperation> {
 public:
  explicit DoublingOperation(int input) noexcept : input_(input) {}

  template <class Completion>
  void on_suspend(Completion done) noexcept {
    result_ = input_ * 2;
    std::move(done).complete();  // 写好结果后消耗完成令牌，通知协程恢复
  }

  int on_resume() && noexcept { return result_; }

 private:
  int input_;
  int result_{};
};

faio::Task<int> compute() {
  co_return co_await DoublingOperation{21};
}
```

整个适配过程分为以下两步：

1. **`on_suspend(Completion done)`**：协程挂起时触发，负责发起外部异步操作或登记回调，并将可移动的完成令牌 `done` 交给回调方；外部回调写入结果（或异常）后，调用一次 `std::move(done).complete()` 唤醒等待的协程。
2. **`on_resume() &&`**：协程恢复后调用，用于向 `co_await` 表达式交付最终结果（或重抛保存的异常）。

`AwaiterFacade` 默认只消费右值操作对象，保证每一次 `co_await` 对应一次完整的所有权转移。包含外部线程模拟回调的完整示例见 [`examples/coroutine/custom_awaiter.cpp`](../../examples/coroutine/custom_awaiter.cpp)。

## 常见误区

- **在 worker 线程内部调用 `block_on()`**：会直接抛出 `std::logic_error`；协程内等待任务应始终使用 `co_await`。
- **在协程中直接调用同步阻塞库**：会卡死当前 worker 上的所有就绪协程，耗时阻塞操作必须通过 `spawn_blocking()` 转交阻塞池。
- **高并发同步负载使用弹性池默认值**：`ELASTIC` 策略按需创建并回收线程，突发负载时可能产生冷启动建线程抖动；稳定同步负载建议显式配置为 `FIXED`。
- **发出 `complete()` 后继续访问操作对象**：调用 `std::move(done).complete()` 后，等待方随时可能恢复并销毁操作对象，回调方在发出完成通知后不得再读写操作成员或借用数据。

[上一章：协程同步原语](sync.md) · [下一章：优雅停机 →](shutdown.md)
