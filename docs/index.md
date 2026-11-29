# faio 文档

faio 是基于 C++ 协程的跨平台异步 I/O 头文件库，提供任务、运行时、网络、文件、定时器和同步原语。主线使用 C++23，TLS 与异步进程通过独立开关启用。除 CMake 外，Bazel 与 xmake 也能构建这个库，并提供 faio 模块支持（`import faio;`）。

| 入口 | 内容 |
| --- | --- |
| [快速开始](getting-started.md) | 工具链、依赖、CMake/Bazel/xmake 构建、faio 模块支持与工程集成 |
| [认识 faio · 教程](learn-faio.md) | 以 quickstart 和 tcp_echo_server 两个示例介绍入门 |
| [专题](topics/index.md) | 任务、协程并发、同步桥接、优雅停机、错误处理 |
| [术语表](glossary.md) | 协程、任务、运行时、协作取消等核心概念的解释 |
| [API 介绍](api/index.md) | 公共头文件、调用方式与生命周期约定 |
| [API 查询](api-reference.md) | 类型、函数、重载、参数和返回值检索 |

源码与问题反馈：[GitHub](https://github.com/superlxh02/faio)。
