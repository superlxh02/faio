/**
 * @file experimental/test_runtime.cpp
 * @brief 实验性运行时选项转换与验证的单元测试。
 */
#include <faio/experimental/runtime_options.h>
#include <gtest/gtest.h>

/** @brief 选项转换保留运行时模式、worker 数量与调度间隔。 */
TEST(ExperimentalRuntime, Options) {
  const faio::experimental::runtime_options_t options{.mode_ = faio::runtime::Mode::CURRENT_THREAD,
                                                      .workers_ = 1,
                                                      .io_interval_ = 13,
                                                      .global_queue_interval_ = 17,
                                                      .idle_spin_count_ = 0};
  const auto config = faio::experimental::to_runtime_config(options);
  EXPECT_EQ(config.mode_, faio::runtime::Mode::CURRENT_THREAD);
  EXPECT_EQ(config.num_workers_, 1u);
  EXPECT_EQ(config.io_interval_, 13u);
  EXPECT_EQ(config.global_queue_interval_, 17u);
  EXPECT_EQ(config.idle_spin_count_, 0u);
  EXPECT_THROW(faio::experimental::to_runtime_config(
                   faio::experimental::runtime_options_t{.io_interval_ = 0}),
               std::invalid_argument);
}
