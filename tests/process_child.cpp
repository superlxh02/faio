/**
 * @file process_child.cpp
 * @brief 进程单元测试使用的退出与输出程序。
 */
#include <algorithm>
#include <array>
#include <cstdio>
#include <string>
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#endif

/** @brief 按参数退出或向两个输出通道写入指定数量的字节。 */
int main(int argc, char** argv) {
  if (argc < 2)
    return 64;
  const std::string mode = argv[1];
  const auto value = argc > 2 ? std::stoull(argv[2]) : 0u;
  if (mode == "exit") {
#if defined(_WIN32)
    ::ExitProcess(static_cast<unsigned>(value));
#else
    return static_cast<int>(value);
#endif
  }
  if (mode == "write-both") {
    const std::string output(1024, 'o');
    const std::string errors(1024, 'e');
    for (std::size_t done = 0; done < value;) {
      const auto count = std::min(output.size(), static_cast<std::size_t>(value) - done);
      if (std::fwrite(output.data(), 1, count, stdout) != count
          || std::fwrite(errors.data(), 1, count, stderr) != count)
        return 74;
      done += count;
    }
    return 0;
  }
  if (mode == "echo") {
#if defined(_WIN32)
    if (::_setmode(::_fileno(stdin), _O_BINARY) == -1
        || ::_setmode(::_fileno(stdout), _O_BINARY) == -1)
      return 74;
#endif
    std::array<char, 1024> bytes{};
    for (std::size_t done = 0; done < value;) {
      const auto count = std::fread(
          bytes.data(), 1, std::min(bytes.size(), static_cast<std::size_t>(value) - done), stdin);
      if (!count || std::fwrite(bytes.data(), 1, count, stdout) != count)
        return 74;
      done += count;
    }
    return std::fflush(stdout) == 0 ? 0 : 74;
  }
  return 64;
}
