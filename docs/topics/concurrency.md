# 协程并发组合

单个 `faio::Task<T>` 解决了一项异步任务的表达，实际业务里往往需要同时推进多个任务，比如等一批请求全部返回、让主备接口竞速，或者在一次连接期间派生若干后台子任务。faio 提供了一组结构化并发组合器来编排多任务生命周期；在协程编程中，优先用组合器和消息通道组织并发，比直接引入共享锁更简洁安全。

## 组合器的共同规则

调用 `join(...)`、`select(...)` 或 `scope(...)` 时只构造组合对象，里面的分支要等外层真正 `co_await` 或 `block_on()` 时才开始运行。它们共享同一套结构化生命周期约定：

- **惰性启动**：创建组合器本身不会启动任何分支，真正驱动从等待它开始。
- **同调度器约束**：参与组合的分支必须使用同一个静态调度器 `S`；需要跨运行时时，先用 `on()` 转换再组合。
- **借用安全**：如果分支借用了调用方的局部变量，只要这些变量活到组合器返回就安全，因为组合器返回时不会还有分支留在后台读写它们。
- **退出前排空**：组合器绝不会把落选分支丢在后台不管。即使胜者已经产生，组合器也会先请求落选分支停止并等它们退出，然后才把控制权交回调用方。
- **协作取消传播**：父任务的停止请求会自动传给分支，组合器在需要时也会主动向分支发起停止；具体多快退出取决于分支是否在等待点和循环里检查停止令牌。

## 等待全部完成

### `join`：固定数量，等全部结束

当手头有几个编译期已知数量、彼此独立、返回值类型也不一定相同的任务，需要等全部结果再往下走时，用 `join`：

```cpp
auto [user, orders] = co_await faio::join(load_user(id), load_orders(id));
```

`join` 并发启动所有分支，全部完成后按参数顺序打包成 `std::tuple` 返回（`Task<void>` 分支在 tuple 中以 `std::monostate` 占位）。如果其中某个分支抛了异常，它不会主动取消其余分支，而是等全部分支自然退出后，按参数顺序重抛第一个异常。

### `join_all`：数量在运行时决定

如果任务数量在运行时才确定，且返回类型一致，放入 `std::vector<Task<T>>` 后交给 `join_all`：

```cpp
std::vector<faio::Task<int>> jobs;
for (int i = 0; i < 8; ++i)
  jobs.push_back(fetch(i));
const auto values = co_await faio::join_all(std::move(jobs));
```

`join_all` 按输入下标返回等长的 `std::vector<T>`（传入空 vector 直接返回空 vector），异常传播规则与 `join` 一致。

### `join_settled` / `settle`：失败也保留结局

做健康检查、批量抓取或聚合查询时，往往不希望某一项失败就掀翻整批结果。`join_settled(tasks...)`、`join_all_settled(vector)` 与单任务 `settle(task)` 把每个分支的结局包装成 `TaskOutcome<T>`，不会直接向外抛异常：

```cpp
auto outcomes = co_await faio::join_all_settled(std::move(queries));
for (auto& outcome : outcomes) {
  if (outcome.status() == faio::TaskOutcomeStatus::VALUE)
    prices.push_back(outcome.take_value());
}
```

`TaskOutcome` 区分三种状态：`VALUE`（通过 `take_value()` 领取一次）、`ERROR_VALUE`（通过 `exception()` 读取）和 `STOPPED`（通过 `stop_reason()` 读取）。若对其中的某项仍想按异常抛出，直接调用 `value_or_throw()`。

### `join_all_limited`：限制同时在途数量

批量任务数量很大时，为避免打爆下游连接池或文件描述符上限，用 `join_all_limited(limit, tasks)` 将同时在途的任务数限制在 `limit` 以内（`limit` 须为正），按输入顺序返回 `std::vector<TaskOutcome<T>>`；默认 `FAIL_FAST`，因停止而尚未启动的项记为 `STOPPED`。

## 竞速与截止

### `select`：第一个结束的胜出

同时发起主备请求或两个数据源竞速，谁先有结果就用谁时，用 `select`：

```cpp
auto result = co_await faio::select(primary(), fallback());
if (result.index_ == 0) {
  const int value = std::get<0>(result.value_);
  faio::log::logger().info("primary: {}", value);
} else {
  const int value = std::get<1>(result.value_);
  faio::log::logger().info("fallback: {}", value);
}
```

`select` 返回的 `select_result_t` 中，`index_` 为胜出分支下标，`value_` 为对应形状的 `std::variant`（`Task<void>` 分支对应 `std::monostate`）。这里的「先完成」指最先进入终态（含异常或停止）；若胜者以异常结束，`select` 同样会先请求落选分支停止并排空，再重抛胜者异常。

### `select_success`：等待第一个成功分支

`select_success(tasks...)` 忽略单分支失败与停止，一直等到第一个成功分支出现后再停止并排空其余分支；若全部失败，则返回的 `winner_index_` 为空，`failures_` 按输入顺序保留每项失败诊断。

### `race_in` 与 `complete_before`：组内竞速与截止边界

- `race_in(group, tasks...)`：在已有的 `task_group` 内发起竞速。胜者一到就立刻把结果交回调用方，落选分支留给任务组统一停止和排空，落选分支后续产生的异常可通过 `loser_error(index)` 查询。
- `complete_before(work, trigger)`：为一段工作加上由任意触发器任务定义的截止边界，`trigger` 正常完成代表到期；返回的 `DeadlineOutcome` 明确区分 `VALUE`、`WORK_ERROR`、`TRIGGER_ERROR`、`DEADLINE` 和 `STOPPED`。

## 结构化任务作用域

### `scope`：子任务跟随一段代码

在一次连接、请求或会话中派生若干后台子任务，并保证这段代码退出时子任务全部收尾，用 `scope`：

```cpp
co_await faio::scope([&](faio::ScopeContext& owner) -> faio::Task<void> {
  owner.spawn(handle_connection(stream_a));
  owner.spawn(handle_connection(stream_b));
  co_await shutdown_signal.recv();
});
// 到这里，两个连接任务都已经退出
```

body 返回时，`scope` 自动等待所有已派生的子任务退出；若中途有子任务抛异常，`scope` 会请求同组其他子任务停止，排空后再抛出异常。子任务可以借用覆盖整个 `scope` 的外层数据，但不能借用 body 内部的局部变量（body 返回时局部变量即销毁，而子任务可能仍在收尾）。

### `task_group`：运行中不断加入任务

`task_group` 在词法范围内动态接纳子任务，并通过 `group.spawn_observed(task)` 返回 `ScopedJoinHandle` 以便在 body 内按需等待单个子任务的 `TaskOutcome`：

```cpp
auto result = co_await faio::task_group([&](faio::TaskGroupContext& group) -> faio::Task<void> {
  auto first = group.spawn_observed(fetch(1));
  auto second = group.spawn_observed(fetch(2));
  const auto a = co_await first;
  const auto b = co_await second;
  // 按 TaskOutcome 处理 a、b
});
```

body 退出时，`task_group` 自动关闭接纳并等待所有子任务收尾，返回 `group_result_t<T>`（包含主体终态 `body_` 与按接纳顺序记录的 `children_`）。默认错误策略为 `FAIL_FAST`（首次失败即向整组发停止请求），传入 `COLLECT_ALL` 则让其余子任务继续跑完。组上下文还提供 `close()`、`request_stop()` 与 `stop_token()`。

使用 `ScopedJoinHandle` 时须注意：句柄仅在 body 的词法范围内有效，离开后再等待会抛 `std::logic_error`；直接丢弃句柄既不会停止对应子任务，也不会掩盖它的异常。

### `scope` 与 `task_group` 的区别与选择

两者都保证在作用域退出前排空所有子任务，区别在于对子任务的控制粒度与失败策略：

| 维度 | `scope` | `task_group` |
| --- | --- | --- |
| 子任务句柄 | `owner.spawn()` 不返回句柄，统一在退出时收尾 | `group.spawn_observed()` 返回 `ScopedJoinHandle`，可在 body 内逐个 `co_await` |
| 失败策略 | 固定为失败即停止：任一子任务异常即请求其余子任务停止并排空 | 支持 `FAIL_FAST`（默认）与 `COLLECT_ALL`（允许其余子任务继续跑完） |
| 接纳控制 | 随 body 结束自然停止接纳 | 支持显式 `close()` 提前拒绝新任务 |
| 返回结果 | 透传 body 自身的返回值或异常 | 返回 `group_result_t<T>`，保留 body 终态与每个子任务的结局列表 |

选型建议：只需要「把一批后台子任务放进作用域、离开时保证它们全部退出」时，用更轻量的 `scope`；如果需要在运行期间单独等待某个子任务的结果、区分各子任务的成功与失败，或切换为 `COLLECT_ALL` 策略，选择 `task_group`。

## 流控、共享与执行域

| 组合器 | 用途 | 关键语义 |
| --- | --- | --- |
| `with_stream(factory, body)` | 异步序列生产与消费 | 内部容量为 1，消费者跟不上时生产者阻塞在 `emit()`，提供背压 |
| `for_each_concurrent(limit, ...)` | 固定窗口并发遍历异步序列 | 进行中的 `next()` 计入窗口；任一项失败会停止其余处理并排空 |
| `SharedTask` | 多个观察者共享一次加载 | 工作只启动一次；`SharedResult::value()` 返回借用引用 |
| `SerialDomain` | 跨多个 `co_await` 保持串行互斥 | 域内任务不可等待同一域里的其他任务，否则自锁 |
| `on(anchor, task)` | 切换任务到另一运行时 | 目标须为已绑定的 `AnchoredRuntime`，两侧静态调度器类型一致 |
| `with_stop_token(token, work)` | 叠加外部 `std::stop_token` | 子任务同时响应父任务与外部令牌的停止请求 |
| `with_cleanup(body, cleanup)` | 无论成败或取消都执行异步清理 | 清理协程接收 `task_exit_t`；双方均失败时抛出 `CleanupError` |

## 失败与取消语义对照

| 组合器 | 某分支失败/抛异常时 | 落选/其余分支如何处理 | 最终返回 |
| --- | --- | --- | --- |
| `join` / `join_all` | 不主动取消其余分支，等全部分支退出后重抛第一个异常 | 自然运行至结束 | `std::tuple` / `std::vector` |
| `join_settled` / `join_all_settled` | 捕获各分支异常与取消状态，不对外重抛 | 自然运行至结束 | `TaskOutcome<T>` 集合 |
| `select` | 首个进入终态的分支胜出（含异常） | 立即请求停止并排空，再返回或重抛胜者异常 | 胜者下标与值 |
| `select_success` | 忽略单分支失败，继续等待其余分支 | 首个成功分支产生后停止并排空其余分支 | 首个成功结果（全失败时返回诊断列表） |
| `task_group`（`FAIL_FAST`） | 任一分支失败立即向组内其余分支发停止请求 | 等待组内所有任务退出 | `group_result_t` |

## 常见误区

- **以为 `join()` 在某个分支失败时会自动取消其余分支**：它不会；需要快速失败语义应改用 `task_group` 的 `FAIL_FAST`，或显式调用 `request_stop()`。
- **忽略 `select()` 中落选分支的取消响应**：组合器会等落选分支退出，如果落选分支不检查停止令牌、卡在不可取消的操作里，整个 `select()` 就会一直等下去。
- **把 `task_group` 里的 `ScopedJoinHandle` 传出 body 保存**：句柄绑定了 body 的词法作用域，离开后再等待会抛 `std::logic_error`。
- **不评估下游承受能力就盲目放开并发数**：先确认下游容量，再用 `join_all_limited()` 或 `with_stream()` 施加背压。
- **在 `SerialDomain` 正在执行的任务里再次等待同一域的其他工作**：串行域不可重入，这样写会直接自锁。

并发组合的完整接口与边界细则见[协程与并发](../api/tasks.md)。当多个协程确需保护共享可变状态或通过队列通信时，下一章来看[协程同步原语](sync.md)。

[上一章：faio::Task\<T\>](task.md) · [下一章：协程同步原语 →](sync.md)
