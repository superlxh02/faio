# 错误处理

faio 按错误性质划分两条处理通道：网络、文件等可预期的 I/O 失败通过 `Expected<T>` 返回值传递，协程体内的逻辑或业务异常则沿 C++ 异常链传播。拿到 `Expected<T>` 后，既可以用条件判断，也可以用 `faio::match` 做分支匹配；等待点抛出的异常照常使用 `try/catch`。相关类型定义在 [`<faio/common/error.hpp>`](../../include/faio/common/error.hpp)。

## 两条错误通道

先看一次最常见的异步读取：

```cpp
const auto count = co_await stream.read(buffer);
if (!count) {
  const auto& error = count.error();
  faio::log::logger().error("read: {} (code {})",
                             error.message(), error.value());
  co_return;
}
const std::size_t bytes_read = *count;
```

`stream.read(buffer)` 的失败直接装在返回值里，调用方检查 `!count` 后即可读取错误详情，不会触发栈展开。faio 按操作类型划分错误通道：

- 网络、文件、I/O 与通道操作返回 `faio::Expected<T>`。
- 协程体里的编程或业务异常（例如 `throw std::invalid_argument(...)`）沿异常通道传播。
- 协作取消在两条通道里都可能出现：I/O 操作通常通过 `Expected` 报告取消错误，而定时器、互斥锁等同步等待点则抛出 `OperationCancelled`。

## 处理 `Expected<T>`

### 条件判断与取值

`faio::Expected<T>` 本质上是 C++23 标准库 `std::expected` 的别名：

```cpp
template <typename T>
using Expected = std::expected<T, Error>;
```

检查成功状态可以用 `has_value()` 或直接放在 `if (result)` 里判断；成功时通过 `*result` 或 `result->...` 取值，失败时通过 `result.error()` 读取 `faio::Error`。在失败状态下调用 `result.value()` 会抛出 `std::bad_expected_access<faio::Error>`。模板参数为 `void`（即 `Expected<void>`）时，成功不包含业务值，只表示操作顺利完成。

`co_await stream.read(...)` 的求值结果直接就是 `Expected<std::size_t>`，`co_await` 不会自动解包，也不会把 I/O 错误转为异常，需要由调用方显式检查。

### 用模式匹配处理结果

如果一段逻辑需要同时处理成功和失败两个分支，或者想根据错误类型细分成几种情况，除了写 `if/else`，也可以用 `faio::match`（包含 `<faio/common/match.hpp>` 或总入口 `<faio/faio.hpp>`）：

```cpp
const auto result = co_await stream.read(buffer);
faio::match(
    result,
    faio::ok([](std::size_t count) {
      faio::log::logger().info("read {} bytes", count);
    }),
    faio::err([](const faio::Error& error) {
      faio::log::logger().error("read: {} (code {})",
                                 error.message(), error.value());
    }));
```

`faio::ok` 接管成功值，`faio::err` 接管 `faio::Error`。编译器会在编译期检查是否覆盖了成功和失败两种状态，并且要求所有分支的返回类型完全一致（更多引用与移动语义见[模式匹配](../api/match.md)）。

面对 `Expected<void>` 时，成功分支不接收参数，例如处理 `flush()` 的结果：

```cpp
const auto flushed = co_await stream.flush();
faio::match(
    flushed,
    faio::ok([] { faio::log::logger().info("flushed"); }),
    faio::err([](const faio::Error& error) {
      faio::log::logger().error("flush: {}", error.message());
    }));
```

如果需要把取消错误和其他 I/O 错误分开处理，可以给 `faio::err` 加上谓词守卫。判断系统错误码（来自 `<cerrno>`）之前，先核对错误域：

```cpp
const char* state = faio::match(
    result,
    faio::ok([](std::size_t count) { return count == 0 ? "eof" : "data"; }),
    faio::err(
        [](const faio::Error& error) {
          return error.domain() == faio::ErrorDomain::POSIX
                 && error.value() == ECANCELED;
        },
        [] { return "cancelled"; }),
    faio::err([](const faio::Error&) { return "failed"; }));
```

因为带守卫的分支在运行期可能不命中，后面仍需补一个不带守卫的兜底 `faio::err`，否则编译期会因为覆盖不完整而报错。

`match` 是纯同步的分支求值工具，只处理已经拿到的值：它不会自动 `co_await` 回调里返回的 `Task`，也不会把错误值变成异常，但回调自身抛出的异常会直接向外传播。各分支接口与守卫规则见[模式匹配 API](../api/match.md)。

## `Error` 与部分进度

`faio::Error` 除了可读的错误文本，还保留了错误来源、原生错误码和已经生效的部分进度：

| 方法 | 返回 | 用途 |
| --- | --- | --- |
| `message()` | `std::string_view` | 可读的错误描述 |
| `value()` | `int` | 错误域内的原始整数码 |
| `native_code()` | `std::int64_t` | 有符号的原生错误码 |
| `domain()` | `ErrorDomain` | 错误所属来源域 |
| `transferred()` / `progress()` | `std::uint64_t` | 失败前已生效的进度，单位由操作决定 |

比较具体错误码时，必须先看 `domain()`。同一个数字在 POSIX errno、DNS 解析器、Win32/Winsock、TLS 和子进程错误域里含义完全不同，不能把所有 `value()` 都当作 POSIX errno 来判断（完整错误域列表见[错误 API](../api/errors.md#错误域)）。

`message()` 返回的是借用的 `std::string_view`；当错误附带诊断上下文时，这个视图的寿命跟随上下文对象，如果需要长期留存日志文本，请显式复制成 `std::string`。`context()` 返回错误对象内部持有的 `std::shared_ptr<const error_context_t>` 引用，里面可能保存了 TLS 证书验证码、底层原因链或子进程捕获的标准输出；借用该引用期间需保持错误对象存活，若要独立保存，直接复制这份共享指针即可。

### 部分进度与断点续传

对于多次系统调用拼起来的组合操作（比如 `write_all`、`read_exact` 或递归删除目录），中途遇到错误或取消时，前面往往已经有一部分字节写出、读入或若干条目被删除了。底层副作用无法回滚，因此 `Error` 通过 `transferred()` 和 `progress()` 把已经生效的进度返回给调用方。

准备重试之前，先读出已经完成的进度，从断点接着做：

```cpp
if (!result) {
  const auto done = result.error().transferred();
  // 从 buffer + done 继续，避免重复处理前面已经完成的部分
}
```

例如 `read_exact` 提前遇到 EOF 会返回 `UNEXPECTED_EOF`，但此前已经读入的数据仍保存在缓冲区中，字节数可通过 `transferred()` 获取。在重试或恢复前先读取该值，就能从断点继续。

### 常见错误码

除了各平台原生错误码，`Error::ErrorCode` 中定义了几个 faio 自身的错误码（编号从 1000 起，对应 `ErrorDomain::FAIO`）：

- `UNEXPECTED_EOF`：还没读满要求的字节数就遇到了流末尾。
- `WRITE_ZERO`：还有待写入数据，底层却返回了 0 字节进度。
- `CLOSED_CHANNEL`：通道对端已关闭。
- `TOO_LONG_TIME` / `PASSED_TIME`：请求的等待时长越界，或指定的绝对时间点已经过去。

注意 `make_error()` 和 `Error` 构造函数的默认错误域是 `POSIX`，写分支判断时请始终以错误对象实际的 `domain()` 为准。

## 异常传播与组合子边界

### 协程异常的传播与捕获

协程体里主动抛出的异常会被存进任务的结果槽，等到调用方在下面三个位置领取结果时，按原来的动态类型重新抛出：

- `co_await` 一个 `Task` 时；
- `co_await` 一个 `JoinHandle` 或 `join` 组合时；
- 在普通线程调用 `block_on()` 时。

捕获写法和同步 C++ 完全一样：

```cpp
faio::Task<int> divide(int denominator) {
  if (denominator == 0) throw std::invalid_argument("除数不能为零");
  co_return 84 / denominator;
}

faio::Task<int> recover() {
  try {
    co_return co_await divide(0);
  } catch (const std::invalid_argument&) {
    co_return -1;
  }
}
```

因为异常在领取结果时才重抛，需要把 `co_await` 放进 `try` 块里。构造任务、提交任务或分配内存阶段如果发生异常，仍会在调用现场同步抛出。

### `Task<Expected<T>>` 与异常的区别

当任务返回类型是 `Task<Expected<T>>`，且协程体里 `co_return std::unexpected{error}` 时，对协程运行时来说，这个任务属于**正常完成**：

```cpp
faio::Task<faio::Expected<int>> fetch(faio::Error error) {
  co_return faio::Expected<int>{std::unexpected{error}};
}
```

因此 `join` 会把这个 `Expected` 放进返回的 tuple，`scope` 也不会因为这个返回值去取消同组其他任务，业务层拿到结果后再逐个检查或用 `match` 处理。如果希望某个 `Expected` 失败立刻触发整组停止，由业务代码显式调用 `request_stop()` 或抛出异常即可。

### 组合子的异常策略

多个任务组合在一起时，不同组合子对分支异常的处理策略不同：

| 组合子 | 遇到失败怎么办 |
| --- | --- |
| `join` | 等所有分支退出后，按参数顺序重抛第一个异常 |
| `select` | 第一个进入终态的分支胜出（包括异常分支），排空落选分支后重抛 |
| `select_success` | 忽略失败，等待第一个成功分支；全失败时按顺序收集所有失败诊断 |
| `join_settled` / `settle` | 不重抛，把每个任务的成功、异常和停止全部装进 `TaskOutcome` |

使用 `settled` 系列时，通过 `TaskOutcome::status()` 区分 `VALUE`、`ERROR_VALUE` 和 `STOPPED`，详细读取方式见[任务终态与结果类型](../api/tasks.md#任务终态与结果类型)。

### 常见故障处理决策

| 场景 | 表现形式 | 推荐处理方式 |
| --- | --- | --- |
| I/O 失败（断连、超时、权限不足） | `Expected<T>` 携带 `faio::Error` | 使用 `if (!res)` 或 `faio::match(res, ok(...), err(...))` 分支处理 |
| 逻辑/契约违规或业务主动 `throw` | 沿 `Task` 等待链传播的异常 | 在合适边界使用 `try / catch` 捕获，或通过 `settle()` 转为 `TaskOutcome` |
| 协作取消 | 同步原语/定时器抛 `OperationCancelled`，部分 I/O 返回取消错误 | 做完清理后继续重抛或上报，避免吞掉取消信号 |
| 批量任务需容忍单项失败 | 多个并发分支各自可能成功或失败 | 使用 `join_settled` / `join_all_settled`，按 `TaskOutcome::status()` 汇总 |

## 示例与接口

实际代码可参考 [`tcp_echo_server.cpp`](../../examples/net/tcp/tcp_echo_server.cpp)（条件判断处理网络错误）和 [`match.cpp`](../../examples/common/match.cpp)（`Expected` 与 `std::optional` 模式匹配）。完整错误类型与取消接口见[错误 API](../api/errors.md)，模式匹配规则见[模式匹配 API](../api/match.md)。

[上一章：优雅停机](shutdown.md) · [专题首页](index.md)
