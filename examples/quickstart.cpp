/**
 * @file examples/quickstart.cpp
 * @brief 第一个异步程序：创建一个协程任务，通过标准异步输出流打印问候语。
 */
#include <faio/faio.hpp>

/** @brief 通过标准异步输出流打印 `Hello, world!`。 */
faio::Task<void> hello() {
  co_await faio::stdio::println("Hello, world!");
  co_return;
}

/** @brief 在同步入口驱动任务直到完成。 */
int main() {
  faio::block_on(hello());
}
