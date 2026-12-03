# 标准输入输出

[查看此模块的 Doxygen 逐项接口：签名、形参、返回值与重载 →](../../api/group__stdio.html)

`faio::stdio` 提供可等待的标准流与格式化输出。格式化入口 `<faio/stdio/print.hpp>`，标准流入口 `<faio/stdio/stream.hpp>`，模块入口 `import faio.stdio;`。标准 I/O 在阻塞服务中执行，协程调度线程等待完成通知。

## 接口

| 类别 | 接口 | 行为 |
| --- | --- | --- |
| 格式化输出 | `print(format, args...)` / `println(...)` | `Task<Expected<void>>`；格式化写入标准输出，后者追加换行 |
| | `eprint(format, args...)` / `eprintln(...)` | `Task<Expected<void>>`；格式化写入标准错误，后者追加换行 |
| | `print_to(writer, ...)` / `println_to(writer, ...)` | `Task<Expected<void>>`；向已有异步 writer 输出，调用方须保持 writer 存活 |
| | `format(format, args...)` | `std::string`；同步生成采用相同适配规则的文本 |
| 标准流句柄 | `in()` / `standard_input()` | 返回借用进程标准输入的 `StdinStream` |
| | `out()` / `standard_output()` | 返回借用进程标准输出的 `StdoutStream` |
| | `err()` / `standard_error()` | 返回借用进程标准错误的 `StderrStream` |
| 读取 | `StdinStream::read(span<char> / IoBuffer, options)` | `Expected<size_t>` 或 `Expected<io_transfer_t>`；非空缓冲区读到 0 字节表示 EOF |
| | `StdinStream::read_line(max_bytes, options)` | `Expected<optional<string>>`；保留换行，默认上限 1 MiB（超限返回 `EMSGSIZE`） |
| 写入与刷新 | `write(span<const char> / IoBuffer, options)` | `Expected<size_t>` 或 `Expected<io_transfer_t>`；允许短写 |
| | `write_all(span / string_view / string, options)` | `Expected<void>`；写完全部字节 |
| | `flush(options)` | `Expected<void>`；刷新标准输出或标准错误缓冲 |

示例见 [console.cpp](../../examples/stdio/console.cpp)，边界用例见 [test_stdio.cpp](../../tests/test_stdio.cpp)。
