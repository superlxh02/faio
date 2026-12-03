/**
 * @file test_fs.cpp
 * @brief 验证具体文件操作的定位、向量参数和路径副作用。
 */
#include "test_helpers.hpp"
#include <gtest/gtest.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <exception>
#include <memory>
#include <optional>
#include <semaphore>
#include <span>
#include <string_view>
#include <thread>

namespace {
/** @brief 并发位置写入在包装对象移动后完成，且不修改共享游标。 */
faio::Task<bool> positional_operations(const std::filesystem::path& path) {
  auto original = faio_test::take(
      co_await faio::fs::File::open(path, faio::fs::OpenOptions{}.read().write().create_new()));
  constexpr std::string_view first{"left"}, second{"right"};
  auto left = faio::spawn(original.write_at(first, 0));
  auto right = faio::spawn(original.write_at(second, first.size()));
  auto moved = std::move(original);
  if (faio_test::take(co_await left) != first.size()
      || faio_test::take(co_await right) != second.size())
    co_return false;
  if (faio_test::take(co_await moved.seek(faio::fs::SeekFrom::current(0))) != 0)
    co_return false;
  faio_test::take(co_await moved.flush());
  faio_test::take(co_await moved.sync_data());
  faio_test::take(co_await moved.sync_all());
  std::array<char, 9> output{};
  if (faio_test::take(co_await moved.read_at(output, 0)) != output.size()
      || std::string_view(output.data(), output.size()) != "leftright")
    co_return false;
  faio_test::take(co_await moved.set_len(4));
  if (faio_test::take(co_await moved.metadata()).len() != 4)
    co_return false;
  auto first_close = faio::spawn(moved.close());
  auto second_close = faio::spawn(moved.close());
  faio_test::take(co_await first_close);
  faio_test::take(co_await second_close);
  const auto invalid = co_await moved.read_at(output, 0);
  co_return !invalid && invalid.error().value() == EBADF;
}

TEST(FileOperations, PositionCursorPersistenceAndConcurrentClose) {
  faio_test::TemporaryDirectory directory;
  faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
  EXPECT_TRUE(runtime.block_on(positional_operations(directory.path() / "position")));
}

struct idle_filesystem_objects_t {
  faio::fs::File file_;
  faio::fs::File clone_;
  faio::fs::DirectoryReader directory_;
};

/** @brief 使用独立引擎打开对象，返回时不保留在途文件操作。 */
faio::Task<idle_filesystem_objects_t> open_idle_objects(faio::io::IoContext context,
                                                        std::filesystem::path root) {
  auto file = faio_test::take(co_await faio::fs::File::open(
      context, root / "idle", faio::fs::OpenOptions{}.read().write().create_new()));
  auto clone = faio_test::take(co_await file.try_clone());
  auto directory = faio_test::take(co_await faio::fs::read_dir(context, root));
  co_return idle_filesystem_objects_t{std::move(file), std::move(clone), std::move(directory)};
}

/** @brief 停机后的包装对象拒绝操作，重复 close 仍可领取同一关闭结果。 */
faio::Task<bool> inspect_stopped_objects(idle_filesystem_objects_t& objects) {
  std::array<char, 1> bytes{};
  const auto read = co_await objects.file_.read_at(bytes, 0);
  const auto cloned_read = co_await objects.clone_.read_at(bytes, 0);
  const auto entry = co_await objects.directory_.next_entry();
  const auto file_close = co_await objects.file_.close();
  const auto clone_close = co_await objects.clone_.close();
  const auto directory_close = co_await objects.directory_.close();
  co_return !read && read.error().value() == EBADF && !cloned_read
      && cloned_read.error().value() == EBADF && !entry && entry.error().value() == EBADF
      && file_close && clone_close && directory_close;
}

TEST(FileOperations, IdleObjectsRemainSafeAfterOwningEngineShutdown) {
  faio_test::TemporaryDirectory directory;
  faio::runtime::CurrentThreadRuntime runtime;
  std::optional<idle_filesystem_objects_t> objects;
  {
    faio::io::IoEngine engine;
    std::jthread driver([&](std::stop_token stop) {
      while (!stop.stop_requested())
        (void)engine.driver().wait_and_drive(1);
    });
    objects.emplace(runtime.block_on(open_idle_objects(engine.context(), directory.path())));
    const auto original = objects->file_.native_handle();
    const auto clone = objects->clone_.native_handle();
    driver.request_stop();
    engine.driver().wake();
    driver.join();
    engine.shutdown();
#if defined(_WIN32)
    DWORD flags{};
    EXPECT_FALSE(::GetHandleInformation(original, &flags));
    EXPECT_EQ(::GetLastError(), ERROR_INVALID_HANDLE);
    EXPECT_FALSE(::GetHandleInformation(clone, &flags));
    EXPECT_EQ(::GetLastError(), ERROR_INVALID_HANDLE);
#else
    EXPECT_EQ(::fcntl(original, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
    EXPECT_EQ(::fcntl(clone, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
#endif
  }
  EXPECT_TRUE(runtime.block_on(inspect_stopped_objects(*objects)));
  objects.reset();
}

struct cleanup_return_state_t {
  std::binary_semaphore destroying_{0};
  std::binary_semaphore allow_destruction_{0};
  std::binary_semaphore owner_finished_{0};
  std::atomic<bool> closed_{};
  std::exception_ptr error_;
};

/** @brief 在清理动作返回后暂停捕获析构，检验引擎等待范围。 */
class CloseThenPause {
 public:
  CloseThenPause(std::shared_ptr<cleanup_return_state_t> state, std::FILE* file) noexcept
      : state_(std::move(state)), file_(file) {}

  CloseThenPause(CloseThenPause&& other) noexcept
      : state_(std::move(other.state_)), file_(std::exchange(other.file_, nullptr)) {}

  CloseThenPause(const CloseThenPause&) = delete;

  ~CloseThenPause() {
    if (state_) {
      state_->destroying_.release();
      state_->allow_destruction_.acquire();
    }
  }

  void operator()() noexcept {
    state_->closed_.store(std::fclose(std::exchange(file_, nullptr)) == 0,
                          std::memory_order_release);
  }

 private:
  std::shared_ptr<cleanup_return_state_t> state_;
  std::FILE* file_;
};

TEST(FileOperations, OwningEngineWaitsForCleanupCaptureDestruction) {
  faio_test::TemporaryDirectory directory;
  const auto filename = directory.path() / "cleanup";
  auto state = std::make_shared<cleanup_return_state_t>();
  std::thread owner([state, filename] {
    try {
      faio::io::IoEngine engine;
      auto record = faio::io::detail::reserve_cleanup_work(engine.context());
      auto* file = std::fopen(filename.string().c_str(), "w+b");
      if (!file)
        throw std::runtime_error("cannot create cleanup test file");
      faio::io::detail::submit_reserved_cleanup(
          engine.context(), std::move(record), CloseThenPause{state, file});
      engine.shutdown();
    } catch (...) {
      state->error_ = std::current_exception();
    }
    state->owner_finished_.release();
  });
  const bool destroying = state->destroying_.try_acquire_for(std::chrono::seconds{5});
  const bool exited_before_release = state->owner_finished_.try_acquire();
  state->allow_destruction_.release();
  owner.join();
  ASSERT_FALSE(state->error_);
  EXPECT_TRUE(destroying);
  EXPECT_TRUE(state->closed_.load(std::memory_order_acquire));
  EXPECT_FALSE(exited_before_release);
}

/** @brief 早期完成通知被消费后，清理线程归还最后票据仍须唤醒无限等待。 */
TEST(FileOperations, CleanupReturnWakesAfterExecuteNotificationWasConsumed) {
  faio_test::TemporaryDirectory directory;
  const auto filename = directory.path() / "return-wake";
  auto state = std::make_shared<cleanup_return_state_t>();
  std::binary_semaphore allow_execution{0};
  faio::io::IoEngine engine;
  auto record = faio::io::detail::reserve_cleanup_work(engine.context());
  auto* file = std::fopen(filename.string().c_str(), "w+b");
  ASSERT_NE(file, nullptr);
  /** @brief 提交方退出后才允许动作完成，最后一个执行 pin 由清理线程归还。 */
  faio::io::detail::submit_reserved_cleanup(
      engine.context(),
      std::move(record),
      [close = CloseThenPause{state, file}, &allow_execution]() mutable {
        allow_execution.acquire();
        close();
      });
  allow_execution.release();

  const bool destroying = state->destroying_.try_acquire_for(std::chrono::seconds{5});
  if (!destroying) {
    state->allow_destruction_.release();
    engine.shutdown();
    FAIL() << "cleanup capture did not reach destruction";
  }
  EXPECT_TRUE(state->closed_.load(std::memory_order_acquire));
  EXPECT_FALSE(engine.driver().quiescent());
  const auto early = engine.driver().drive({});
  EXPECT_EQ(early.fatal_error_, 0);
  EXPECT_FALSE(engine.driver().quiescent());

  std::binary_semaphore wait_started{0}, wait_finished{0};
  faio::io::drive_result_t result{};
  bool quiescent_after_wait = false;
  std::thread drainer([&] {
    wait_started.release();
    result = engine.driver().wait_and_drive(std::nullopt);
    quiescent_after_wait = engine.driver().quiescent();
    wait_finished.release();
  });
  wait_started.acquire();
  state->allow_destruction_.release();
  const bool woke_without_help = wait_finished.try_acquire_for(std::chrono::seconds{1});
  if (!woke_without_help)
    engine.driver().wake();
  drainer.join();
  EXPECT_TRUE(woke_without_help);
  EXPECT_EQ(result.fatal_error_, 0);
  EXPECT_TRUE(quiescent_after_wait);
  EXPECT_TRUE(engine.driver().quiescent());
}

#if !defined(_WIN32)
/** @brief 向量读写保留分段长度和指定偏移，不借用临时描述数组。 */
faio::Task<bool> vectored_operations(const std::filesystem::path& path) {
  auto file = faio_test::take(
      co_await faio::fs::File::open(path, faio::fs::OpenOptions{}.read().write().create_new()));
  std::array<char, 3> first{'o', 'n', 'e'};
  std::array<char, 3> second{'t', 'w', 'o'};
  auto write = [&] {
    const std::array<iovec, 2> vectors{
        {{first.data(), first.size()}, {second.data(), second.size()}}};
    return file.write_vectored_at(vectors, 2);
  }();
  if (faio_test::take(co_await std::move(write)) != first.size() + second.size())
    co_return false;
  std::array<char, 2> prefix{};
  std::array<char, 3> first_out{}, second_out{};
  const std::array<iovec, 3> vectors{{{prefix.data(), prefix.size()},
                                      {first_out.data(), first_out.size()},
                                      {second_out.data(), second_out.size()}}};
  if (faio_test::take(co_await file.read_vectored_at(vectors, 0)) != 8)
    co_return false;
  faio_test::take(co_await file.close());
  co_return prefix == std::array<char, 2>{} && first_out == first&& second_out == second;
}

/** @brief 路径操作完成后立即复查各自副作用，覆盖链接与删除的参数归属。 */
faio::Task<bool> path_operations(const std::filesystem::path& root) {
  const auto directory = root / "directory";
  const auto source = directory / "source";
  const auto renamed = directory / "renamed";
  const auto hard = directory / "hard";
  const auto symbolic = directory / "symbolic";
  faio_test::take(co_await faio::fs::create_dir(directory));
  auto file = faio_test::take(co_await faio::fs::File::create(source));
  faio_test::take(co_await file.write_all(std::string_view{"data"}));
  faio_test::take(co_await file.close());
  faio_test::take(co_await faio::fs::rename(source, renamed));
  faio_test::take(co_await faio::fs::hard_link(renamed, hard));
  faio_test::take(co_await faio::fs::symlink(renamed, symbolic));
  const auto metadata = faio_test::take(co_await faio::fs::metadata(hard));
  const auto link = faio_test::take(co_await faio::fs::symlink_metadata(symbolic));
  if (metadata.len() != 4 || !link.is_symlink())
    co_return false;
  faio_test::take(co_await faio::fs::remove_file(symbolic));
  faio_test::take(co_await faio::fs::remove_file(hard));
  faio_test::take(co_await faio::fs::remove_file(renamed));
  faio_test::take(co_await faio::fs::remove_dir(directory));
  co_return !std::filesystem::exists(directory);
}

TEST(FileOperations, VectoredDescriptorsAndOffsets) {
  faio_test::TemporaryDirectory directory;
  faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
  EXPECT_TRUE(runtime.block_on(vectored_operations(directory.path() / "vectors")));
}

TEST(FileOperations, PathOperationsUseTheirOwnArguments) {
  faio_test::TemporaryDirectory directory;
  faio::runtime::detail::RuntimeContext runtime{faio_test::config()};
  EXPECT_TRUE(runtime.block_on(path_operations(directory.path())));
}
#endif
}  // namespace

namespace {
/** @brief 验证普通文件的完整读写、定位与元数据。 */
faio::Task<bool> file_roundtrip(const std::filesystem::path& path) {
  auto file = faio_test::take(
      co_await faio::fs::File::open(path, faio::fs::OpenOptions{}.read().write().create_new()));
  constexpr std::string_view payload{"faio-file"};
  faio_test::take(co_await file.write_all(std::span<const char>{payload}));
  faio_test::take(co_await file.flush());
  const auto metadata = faio_test::take(co_await file.metadata());
  if (!metadata.is_file() || metadata.len() != payload.size())
    co_return false;
  faio_test::take(co_await file.seek(0));
  std::array<char, 9> bytes{};
  faio_test::take(co_await file.read_exact(bytes));
  faio_test::take(co_await file.close());
  co_return std::string_view(bytes.data(), bytes.size()) == payload;
}

/** @brief 打开不存在的文件时返回错误。 */
faio::Task<bool> missing_file(const std::filesystem::path& path) {
  const auto file = co_await faio::fs::File::open(path, faio::fs::OpenOptions{}.read());
  co_return !file;
}
}  // namespace

/** @brief 文件 API 通过当前平台后端读写字节。 */
TEST(Io, Filesystem) {
  faio_test::TemporaryDirectory directory;
  faio::runtime::detail::RuntimeContext context{faio_test::config()};
  EXPECT_TRUE(context.block_on(file_roundtrip(directory.path() / "content")));
  EXPECT_TRUE(context.block_on(missing_file(directory.path() / "missing")));
}
