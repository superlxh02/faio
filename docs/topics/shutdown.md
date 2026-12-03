# 优雅停机

服务退出时，往往还有在途请求、未刷盘的缓冲或未关闭的连接，直接终止线程会留下残缺状态。faio 中的优雅停机按**触发停机信号 → 通知在途任务退出 → 等待任务排空后关闭运行时**三步推进。

## 1. 触发停机信号

命令行服务最常见的退出触发来自操作系统信号。faio 本身不内置信号监听，你可以结合 `std::signal` 或项目已有的信号处理机制，把外部事件转成一个协程可以等待的通知。

如果停机条件不止一个（比如收到 `Ctrl+C` 或控制连接断开任一发生就退出），可以把不同来源都汇集到同一个通道里：

```cpp
faio::Task<void> wait_for_shutdown(faio::sync::Mpsc<void>& signals) {
  co_await signals.recv();
}
```

也可以用 `select()` 同时等待多个触发任务，谁先到达就立刻进入停机流程（用法见[协程并发组合](concurrency.md#select第一个结束的胜出)）。在单元测试或内部任务里，停机条件往往就是一个直接的 `request_stop()` 调用。重点在于把停机条件统一抽象成一个任务能观察到的信号。

## 2. 协作通知任务退出

faio 的取消机制是**协作式**的。调用 `request_stop()` 只是发出停止信号，不会强行打断线程，也不会在半路直接销毁协程帧；任务自己决定在安全点退出，因此有机会刷出缓冲、关闭句柄并归还外部租约。

在协程里，通过 `this_coro::stop_token()` 获取当前任务的停止令牌，在循环或关键步骤中检查它：

```cpp
faio::Task<void> worker() {
  const auto token = co_await faio::this_coro::stop_token();
  while (!token.stop_requested()) {
    // 处理一项工作
    co_await faio::this_coro::yield_if_needed();
  }
  // 在这里做收尾
}
```

单个任务可以通过 `JoinHandle::request_stop()` 通知停止；一整组任务则可以通过 `ScopeContext::request_stop()` 或 `TaskGroupContext::request_stop()` 统一通知。

如果任务正挂在定时器或同步原语的等待点上，停止请求会让等待抛出 `OperationCancelled`。捕获该异常并完成异步清理后，继续向上传播即可：

```cpp
try {
  co_await latch.wait();
} catch (const faio::OperationCancelled&) {
  co_await cleanup();
  throw;
}
```

如果一段异步清理逻辑无论成功、失败还是被取消都必须执行，直接用 `with_cleanup(body, cleanup)` 会更稳妥，它会把 `task_exit_t` 传给清理协程，避免在多条退出路径上漏写收尾代码。

## 3. 等待任务排空

`request_stop()` 返回只表示通知已发出，并不代表任务已经退出，它可能仍在执行最后一次循环或异步清理。在任务全部退出前销毁共享资源，是停机逻辑中最常见的错误。

使用结构化并发可以省去手工收集句柄的麻烦。`scope` 和 `task_group` 会在主体返回前自动排空自己接纳的全部子任务：

```cpp
co_await faio::scope([&](faio::ScopeContext& owner) -> faio::Task<void> {
  owner.spawn(worker());
  owner.spawn(worker());
  owner.request_stop();             // 通知这一组
  co_return;                         // scope 返回前会等它们都退出
});
// 到这里可以安全释放它们借用的资源
```

如果除了等待退出，还需要知道每个子任务最终是正常结束、抛了异常还是因停止退出，使用 `task_group` 可以直接从返回的 `group_result_t` 里拿到完整摘要。

## 关闭运行时

等所有业务任务都收尾退出之后，最后一步才是关闭运行时。faio 提供两种关闭策略：

```cpp
faio::runtime::shutdown(faio::io::ShutdownPolicy::DRAIN);      // 排空
faio::runtime::shutdown(faio::io::ShutdownPolicy::CANCEL_ALL); // 取消全部
```

| 策略 | 行为 |
| --- | --- |
| `DRAIN` | 等待在途操作与已提交任务自然完成再关闭，要求常驻任务具备退出路径 |
| `CANCEL_ALL` | 取消在途操作并尽快结束运行时 |

调用时留意各入口的默认策略：默认运行时的 `faio::runtime::shutdown()` 默认用 `DRAIN`；独立运行时实例的 `shutdown()` 默认用 `CANCEL_ALL`，而 `stop()` 默认用 `DRAIN`。

使用 `DRAIN` 时要记住一个前提：**死循环里的监听任务不会自己退出**。如果写了 `for (;;) { co_await listener->accept(); }` 却没有在循环条件或停止令牌上留出口，直接调 `DRAIN` 只会一直等下去。应该先通过停止令牌让监听循环退出，再排空关闭。

此外还有两条使用约束：

- 不要在运行时 worker 线程里调用 `shutdown()` 或 `configure()`，否则会直接抛出 `std::logic_error`。
- 默认运行时一旦关闭就无法重新启动，因此要在普通同步线程上确认所有等待结束后再调用关闭。

## 完整服务骨架

把上面三步组合起来，一个具备完整停机路径的服务骨架如下：

```cpp
faio::Task<void> run_service(faio::sync::Mpsc<void>& shutdown_signal) {
  co_await faio::scope([&](faio::ScopeContext& owner) -> faio::Task<void> {
    owner.spawn(accept_loop());          // 内部检查 stop_token
    co_await shutdown_signal.recv();     // 等到停机信号
    owner.request_stop();                // 通知整组退出
  });                                    // scope 在这里排空
}

int main() {
  faio::block_on(run_service(signals));
  // 任务已全部退出，可以安全销毁外部资源
}
```

执行顺序如下：收到停机信号后调用 `owner.request_stop()` 让 `accept_loop()` 和连接任务退出，等待 `scope` 排空所有子任务，最后 `block_on()` 返回。独立运行时实例调用 `stop()` 的测试代码可参考 `tests/test_coroutine.cpp`。

## 常见误区

- **发完 `request_stop()` 就直接析构共享资源**：`request_stop()` 只是发出停止信号，任务可能仍在执行最后一次循环或异步清理，必须等 `scope`、`task_group` 或 `JoinHandle` 排空后再释放资源。
- **捕获 `OperationCancelled` 后吞掉不重抛**：如果只做部分清理却不继续 `throw;`，上层组合器会误判任务为正常结束，破坏取消传播链；必须执行的收尾逻辑建议直接用 `with_cleanup()`。
- **在循环中忽略 `stop_requested()` 与挂起让出**：CPU 密集型或纯内存循环若不检查 `this_coro::stop_token()`，任务将无法及时响应停机请求。

[上一章：同步与异步桥接](bridging.md) · [下一章：错误处理 →](errors.md)
