# 专题

本组专题聚焦 faio 的核心设计语义、生命周期边界与工程取舍（具体函数签名与重载见 [API 介绍](../api/index.md)）。每章围绕一个核心机制展开底层原理、适用条件与常见陷阱：

| 专题 | 讨论的问题 |
| --- | --- |
| [faio::Task\<T\>](task.md) | 任务的惰性语义、帧所有权、调度属性继承、对称转移、协作取消与异步清理 |
| [协程并发组合](concurrency.md) | 结构化并发、`join`、`select`、`scope`、`task_group` 与流控组合器 |
| [协程同步原语](sync.md) | 互斥锁、条件变量、信号量、闩、屏障与有界 MPSC 通道 |
| [同步与异步桥接](bridging.md) | 同步代码和异步代码的边界，`block_on()` 与 `spawn_blocking()` 分别用在什么地方 |
| [优雅停机](shutdown.md) | 如何触发停机、通过停止令牌通知在途任务，以及按策略排空并关闭运行时 |
| [错误处理](errors.md) | `Expected<T>`、`faio::match` 模式匹配、部分进度、异常传播与组合子错误边界 |

阅读过程中遇到不熟悉的名词，可以随时翻一下[术语表](../glossary.md)；需要查具体函数签名和重载，可以去[API 介绍](../api/index.md)或[API 查询](../api-reference.md)。
