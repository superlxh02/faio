# 认识 faio

faio 是基于现代 C++ 的高性能跨平台异步 I/O 运行时，统一使用 `faio::Task<T>` 来组织异步任务。在协程函数内遇到需要等待的 I/O 操作时，加上 `co_await` 即可暂停当前任务并让出工作线程；等操作完成后，运行时再把任务从挂起点唤醒继续往下执行。

本教程通过仓库里的两个可运行示例，依次带你上手 faio 的基本用法（尚未编译仓库可先看[快速开始](getting-started.md)）：

1. **[Hello faio](tutorial/hello-faio.md)**（[`examples/quickstart.cpp`](../examples/quickstart.cpp)）：一个十来行的最小程序，介绍如何用 `faio::Task<T>` 声明异步任务、在 `main()` 中通过 `block_on()` 驱动运行，以及使用 `stdio::println` 完成异步输出。
2. **[TCP 回显服务器](tutorial/tcp-echo-server.md)**（[`examples/net/tcp/tcp_echo_server.cpp`](../examples/net/tcp/tcp_echo_server.cpp)）：一个完整的网络服务端程序，介绍端口监听、接收连接、多连接并发派生、`Expected<T>` 错误处理以及流式读写。

读完并跑通这两个示例后，可以继续前往[专题](topics/index.md)了解任务生命周期、并发组合器、同步原语与优雅停机等机制。

[下一章：Hello faio →](tutorial/hello-faio.md)
