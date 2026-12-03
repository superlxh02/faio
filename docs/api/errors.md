# 错误、诊断、取消与日志

[查看此模块的 Doxygen 逐项接口：签名、形参、返回值与重载 →](../../api/group__errors.html)

网络、文件等返回 `Expected<T>` 的接口通过 `Error` 值报告操作失败，任务体抛出的异常沿等待链传播。错误类型在 [`<faio/common/error.hpp>`](../../include/faio/common/error.hpp)，日志接口在 `<faio/log/logger.hpp>`。处理两种错误通道的示例见[错误处理](../topics/errors.md)。

## 接口

| 类别 | 接口 | 行为 |
| --- | --- | --- |
| 结果类型 | `Expected<T>` | `std::expected<T, Error>` 的别名，`T` 可以为 `void` |
| | `make_error(int)` | 用 POSIX 域和零进度构造 `Error` |
| | `Error` | `value()`/`domain()`/`native_code()`/`message()`/`transferred()`/`progress()` |
| | `with_progress(bytes)` | 把进度设为绝对累计值，旧值不参与累加 |
| | `with_context(details)` | 附加诊断上下文，复制时共享同一份数据 |
| | `OperationCancelled` | 等待型操作被停止时抛出的普通异常 |
| 错误域与进度 | `ErrorDomain` | 决定 `value()` 交给谁解释，跨域比较错误码没有意义 |
| | `progress()` / `transferred()` | 失败前已生效的进度：传输按字节，目录删除按条目 |
| | faio 自定义码 | 从 1000 开始，0 到 999 留给系统错误 |
| 诊断上下文 | `error_context_t` | `message_`、`native_reasons_`、`verify_code_`、`captured_*`、`process_*`、truncated 标志 |
| | `context()` | 返回 `const shared_ptr<const error_context_t>&`；借用期间保留 `Error`，复制指针可独立持有上下文 |
| 取消 | 等待型操作 | sleep、信号量、闩、屏障、条件变量、MPSC 接收、生成器、串行域和 `for_each` 抛 `OperationCancelled` |
| | 网络与文件 I/O | 取消作为 `ECANCELED` 错误值返回，精确读写带已传输字节数 |

## 结果分支

`co_await` 交付 `Expected<T>` 后，可以用 `faio::match(result, faio::ok(fn), faio::err(fn))` 分别处理成功值和错误。`Expected<void>` 的成功回调不接收参数。模式匹配入口是 `<faio/common/match.hpp>`，模块入口是 `import faio.common;`。

分支覆盖、守卫、返回类型以及引用和移动规则由[模式匹配 API](match.md)说明。结合读取、刷新和取消错误的用法见[用模式匹配处理结果](../topics/errors.md#用模式匹配处理结果)。

## 错误域

| `ErrorDomain` 成员 | 错误码来源 |
| --- | --- |
| `FAIO` | faio 自定义错误码 |
| `POSIX` | `errno` 定义的系统调用错误；也是 `Error` 构造函数的默认域 |
| `RESOLVER` | `getaddrinfo()` 返回的地址解析错误 |
| `WIN32_API` | Windows 系统接口错误 |
| `WINSOCK` | Windows socket 接口错误 |
| `TLS` | TLS 配置、握手、证书验证或记录层错误 |
| `PROCESS` | 子进程启动、等待、管道或输出捕获错误 |

`PROCESS` 显式定为 7，枚举顺序不作为编号契约。TLS 与进程错误各自使用 `tls::Errc`、`process::Errc` 中的稳定分类，并携带各自的诊断上下文。`message()` 优先返回上下文消息；没有上下文时，按错误域、faio 内置错误码或系统错误码生成消息。

判断错误时同时检查 `domain()` 和 `value()`。faio 自定义码也可能由使用默认域的接口构造，不应仅凭错误码名称推断错误域。

## 日志

`<faio/log/logger.hpp>` 和 `import faio.log;` 提供同步的终端与文件日志。`faio::log::logger()` 返回 `LoggerType&`，对象由 common 的单例工具持有，采用函数内局部静态对象。需要独立配置时，可以直接构造 `LoggerType`。接口与默认值见 [logger.hpp](../../include/faio/log/logger.hpp)，行为用例见 [test_log.cpp](../../tests/test_log.cpp)。

以下接口均位于 `faio::log`；除 `logger()` 外，也可通过日志器对象调用。

| 接口 | 返回值 | 用法 |
| --- | --- | --- |
| `logger()` | `LoggerType&` | 取得默认日志器 |
| `configure(options)` | `void` | 完整替换终端、文件、级别与格式配置 |
| `set_level(value)` / `get_level()` | `void` / `Level` | 设置或读取日志器的最低记录级别 |
| `should_log(value)` | `bool` | 查询日志器级别是否允许记录，不检查各输出的过滤级别 |
| `set_pattern(pattern)` | `void` | 修改所有输出的行格式 |
| `flush_on(value)` / `get_flush_level()` | `void` / `Level` | 设置或读取自动刷新的最低消息级别 |
| `flush()` | `void` | 刷新全部输出的缓冲区 |
| `log(level, message)` / `log(level, format, args...)` | `void` | 按指定级别记录原始文本或格式化消息 |
| `trace`、`debug`、`info`、`warn`、`error`、`critical` | `void` | 使用对应级别，支持相同的文本与格式化重载 |

`LoggerType::name()` 返回日志器名称的 `std::string` 副本。日志器不可复制或移动。

```cpp
#include <faio/log/logger.hpp>

void configure_logging() {
  faio::log::logger_options_t options;
  options.min_level_ = faio::log::Level::DEBUG;
  options.pattern_ = "[%H:%M:%S] [%l] [%n] %v";
  options.console_.stream_ = faio::log::ConsoleStream::STANDARD_OUTPUT;
  options.console_.min_level_ = faio::log::Level::INFO;
  options.files_.push_back({.path_ = "logs/app.log", .max_size_ = 10 * 1024 * 1024,
                           .max_files_ = 3});
  faio::log::configure(options);

  faio::log::debug("request={:04x}", 42);  // 仅写入文件。
  faio::log::logger().info("服务端口 {}", 8080);  // 同时写入终端与文件。
  faio::log::set_level(faio::log::Level::WARN);
  faio::log::warn("重试次数 {}", 3);
  faio::log::flush();
}
```

`Level` 按严重程度提供 `TRACE`、`DEBUG`、`INFO`、`WARN`、`ERR`、`CRITICAL`；`OFF` 关闭记录或自动刷新。消息须同时达到日志器和目标输出的 `min_level_` 才会写入。消息级别为 `OFF` 时始终不写入。

`logger_options_t` 配置整个日志器：

| 字段 | 默认值 | 用法 |
| --- | --- | --- |
| `name_` | `"faio"` | 日志器名称，供行格式中的 `%n` 使用 |
| `min_level_` | `Level::INFO` | 所有输出共同使用的最低记录级别 |
| `pattern_` | 下方默认行格式 | 设置每条日志的布局 |
| `flush_level_` | `Level::WARN` | 此级别及以上消息写入后刷新全部输出；`OFF` 关闭自动刷新 |
| `console_` | 默认 `console_options_t` | 配置终端输出 |
| `files_` | 空列表 | 配置零个或多个文件输出，可与终端同时启用 |

默认行格式为 `[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] [%n] [thread %t] %v`。常用标记包括日期时间 `%Y-%m-%d %H:%M:%S`、毫秒 `%e`、级别 `%l`、名称 `%n`、线程编号 `%t` 和消息 `%v`；`%^` 与 `%$` 标记终端着色范围。日志器在行末追加换行。

`console_options_t` 配置终端输出：

| 字段 | 默认值 | 用法 |
| --- | --- | --- |
| `enabled_` | `true` | 是否启用终端输出 |
| `stream_` | `ConsoleStream::STANDARD_ERROR` | 选择标准错误，或用 `STANDARD_OUTPUT` 选择标准输出 |
| `color_` | `ColorMode::AUTOMATIC` | 自动检测终端颜色；`ALWAYS` 强制启用，`NEVER` 关闭 |
| `min_level_` | `Level::TRACE` | 终端自身的最低记录级别 |

`file_options_t` 配置一个文件输出：

| 字段 | 默认值 | 用法 |
| --- | --- | --- |
| `path_` | 空路径 | 指定文件路径；添加文件输出时必须填写 |
| `truncate_` | `false` | 普通文件默认追加，设为 `true` 时在打开时清空；轮转文件不支持此选项 |
| `max_size_` | `0` | 文件轮转阈值，单位为字节；零表示普通文件 |
| `max_files_` | `3` | 轮转时保留的历史文件数量，不包含当前文件 |
| `min_level_` | `Level::TRACE` | 此文件自身的最低记录级别 |

单参数文本重载接收 `std::string_view`，原样保留花括号，例如 `info("literal {}")`。带参数的重载接收 `std::format_string<Args...>`，在编译期检查格式串，并使用 `std::format` 和调用方的 `std::formatter` 特化。被日志器级别过滤的消息不执行格式化，参数表达式仍按普通 C++ 调用规则求值。

同一个日志器的记录、刷新与配置操作可以并发调用。`configure()` 先刷新旧输出，再创建并替换输出；创建失败时保留原日志器配置。新文件可能已经创建，启用 `truncate_` 的普通文件可能已经清空，这些文件系统改动不会回滚。日志配置校验、文件打开或日志输出失败通过 `LoggingError` 报告；格式化及内存分配异常直接传播。
