/**
 * @file test_support.hpp
 * @brief 仅依赖标准库的测试临时目录与文件读取工具。
 */
#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>

namespace faio_test {
/** @brief 独占一个临时目录，离开作用域时删除；Unix socket 可指定较短的根路径。 */
class temporary_directory {
 public:
  explicit temporary_directory(
      std::filesystem::path root = std::filesystem::temp_directory_path()) {
    static std::atomic<unsigned> sequence{};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (unsigned attempt = 0; attempt != 16; ++attempt) {
      path_ =
          root
          / ("faio-test-" + std::to_string(stamp) + "-" + std::to_string(sequence.fetch_add(1)));
      if (std::filesystem::create_directory(path_))
        return;
    }
    throw std::runtime_error("cannot create test directory");
  }

  temporary_directory(const temporary_directory&) = delete;
  temporary_directory& operator=(const temporary_directory&) = delete;
  temporary_directory(temporary_directory&&) = delete;
  temporary_directory& operator=(temporary_directory&&) = delete;

  ~temporary_directory() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }

  auto path() const noexcept -> const std::filesystem::path& { return path_; }

  auto path(std::string_view name) const -> std::string { return (path_ / name).string(); }

 private:
  std::filesystem::path path_;
};

inline auto read_file(const std::filesystem::path& path) -> std::string {
  std::ifstream input{path, std::ios::binary};
  return {std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
}
}  // namespace faio_test
