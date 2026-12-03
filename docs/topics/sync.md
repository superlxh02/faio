# 协程同步原语

当并发任务之间无法完全通过组合器解耦，必须保护同一份共享可变状态、限制共享资源配额或进行异步消息传递时，可以使用 `faio::sync` 提供的协程同步原语。

与标准库阻塞线程的同步原语不同，`faio::sync` 在等待时只挂起当前协程，把工作线程让给其他就绪任务；条件满足后协程回到原调度域继续执行。其中互斥锁和信号量按 FIFO 顺序交接等待者，其他原语的唤醒顺序不应作为公平性前提。

这些等待操作同样响应协作取消：若协程正挂在 `scoped_lock()`、`wait()`、`acquire()` 或 `recv()` 上收到停止请求，等待点会抛出 `faio::OperationCancelled`。业务代码需确保取消路径不会把锁、配额或缓冲区留在不一致的状态。

## 互斥锁与条件变量

多个协程需要读写同一份共享状态时，用 `faio::sync::Mutex` 保护临界区，优先使用 `scoped_lock()` 返回的 RAII 守卫，离开作用域自动解锁：

```cpp
struct Config {
  faio::sync::Mutex mutex_;
  faio::sync::ConditionVariable changed_;
  std::optional<std::string> value_;
};

faio::Task<void> publish(Config& config) {
  {
    auto guard = co_await config.mutex_.scoped_lock();
    config.value_.emplace("catalog");
  }
  config.changed_.notify_all();
}

faio::Task<void> wait_ready(Config& config) {
  auto guard = co_await config.mutex_.scoped_lock();
  co_await config.changed_.wait(config.mutex_, [&] { return config.value_.has_value(); });
  const std::string name = *config.value_;
}
```

`ConditionVariable::wait(mutex, predicate)` 进入等待前释放锁，被唤醒后重新拿锁再检查谓词，谓词仍为假就继续挂起。将条件检查写进谓词后，通知先于等待到达、虚假唤醒或多个等待者同时唤醒都不会出错。

把 `notify_one()` / `notify_all()` 放在解锁之后，可以避免被唤醒的任务立刻撞上尚未释放的锁而多绕一次调度。如果因特殊原因需要手写 `lock()` 和 `unlock()`，必须确保每条异常和取消路径都能配对解锁。当 `ConditionVariable::wait()` 在等待期间被取消时，它会先以不可取消的方式重新拿回用户锁，再抛出 `OperationCancelled`，保证清理代码仍在持锁状态下执行。

## 信号量

限制同一时刻最多有多少个任务访问某项资源（如数据库连接数或并发下载数）时，使用 `faio::sync::Semaphore`。构造时传入初始配额，`acquire_permit()` 返回 RAII 许可，析构时自动归还：

```cpp
faio::Task<void> handle_request(faio::sync::Semaphore& slots) {
  auto permit = co_await slots.acquire_permit();
  co_await faio::time::sleep(10ms);
}
```

仅探测当前是否有余量而不挂起时调用 `try_acquire()`；手动管理计数时使用 `acquire()` 和 `release(count)`。

信号量只管「限额」，不管「互斥保护」：若多个持有许可的任务还会读写同一份共享数据，数据本身仍需互斥锁或通道保护。将许可放进 RAII 对象，也能避免中途抛 `OperationCancelled` 导致配额泄漏。

## 闩与屏障

只需要「等一批前置工作一次性完成」时，用 `faio::sync::Latch`。每个前置任务完成后调一次 `count_down()`，等待方通过 `wait()` 挂起到计数归零：

```cpp
faio::sync::Latch ready{1};

faio::Task<void> initialize() {
  co_await load_config();
  ready.count_down();
}

faio::Task<void> use_config() {
  co_await ready.wait();
  // 配置已经就绪
}
```

`Latch` 是一次性的，计数归零后不能重置，适合「启动初始化完成前，多个业务协程先等一下」的场景。

如果是固定数量的参与者要分多轮推进、每轮结束时对齐进度，则用 `faio::sync::Barrier`。每个参与者在本轮结束时调用 `arrive_and_wait()`，最后一个到达的任务负责释放整轮并推进到下一轮：

```cpp
faio::sync::Barrier phase{worker_count};

faio::Task<void> worker(int index) {
  for (int round = 0; round < rounds; ++round) {
    compute_part(index, round);
    co_await phase.arrive_and_wait();
  }
}
```

屏障的参与者总数在构造时固定，运行期间不能更改。如果某个参与者提前退出而没有到达，其余参与者会一直停在当前这一轮，因此须确保退出路径不会漏掉同步点。

## MPSC 通道

比起共享内存加锁，把数据直接发给负责处理的协程往往更清晰。`faio::sync::Mpsc<T>` 提供有界的多生产者、单消费者通道，通过 `make(capacity)` 创建配对的发送端和接收端（容量必须大于零）：

```cpp
auto [sender, receiver] = faio::sync::Mpsc<int>::make(8);

const auto sent = co_await sender.send(1);  // 队列满时挂起
if (!sent) co_return;                       // 通道已关闭
auto value = co_await receiver.recv();      // 队列空时挂起
```

- **发送端**：可自由复制给多个生产者协程。`send()` 在队列满时挂起等待空间，返回 `Expected<void>`（对端关闭返回错误）；不希望挂起时用 `try_send()`，队列满返回 `false`。
- **接收端**：移动独占，同一时刻只允许存在一个未完成的 `recv()`。`recv()` 在队列空时挂起，所有发送端关闭且队列排空后返回 `CLOSED_CHANNEL`；`try_recv()` 在暂时无数据时返回 `std::nullopt`，与通道关闭区分开。

有界通道自带背压：容量小则内存占用可控，消费者处理慢时生产者会自动停在 `send()` 上；容量大可吸收短时突发，但积压数据也更多。最后一个发送端销毁后，已入队的消息不会丢失，消费者仍可继续读完再收到关闭错误。

## 同步原语速查

| 需求 | 接口 | 说明 |
| --- | --- | --- |
| 保护共享状态的读写 | `Mutex` + `scoped_lock()` | 临界区尽量短，避免持锁时做耗时等待 |
| 等待某个状态条件成立 | `ConditionVariable::wait()` | 谓词必须可重复检查 |
| 限制同时执行的任务数 | `Semaphore` | 只限制并发数量，不保护共享数据 |
| 等待一次初始化完成 | `Latch` | 一次性倒计数，不可重置 |
| 多轮并行任务步调对齐 | `Barrier` | 参与者数量在构造时固定 |
| 协程之间传递消息与背压 | `Mpsc<T>` | 有界多生产者单消费者队列 |

## 常见误区

- **同时使用多把锁时加锁顺序不一致**：务必为所有协程约定统一的加锁顺序，避免互相等待导致死锁。
- **跨运行时共享同一把 `faio::sync` 原语**：`faio::sync` 面向同一调度器下的协程使用；跨运行时通信应走 `on()` 或通道，不要直接跨运行时共享互斥锁。
- **把信号量当互斥锁用**：`Semaphore(N)` 仅限制同时进入的并发数，当 `N > 1` 时多个持有许可的协程仍会并发访问共享资源。
- **在 `Barrier` 参与者的异常退出路径上漏掉同步**：一旦某参与者提前退出不再调用 `arrive_and_wait()`，其余参与者将永久阻塞在当前轮次。

同步原语的完整签名与参数说明见[协程同步 API](../api/sync.md)。如果项目里还需要把同步阻塞库或外部回调接入协程世界，下一章来看[同步与异步桥接](bridging.md)。

[上一章：协程并发组合](concurrency.md) · [下一章：同步与异步桥接 →](bridging.md)
