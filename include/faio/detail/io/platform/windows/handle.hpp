/**
 * @file faio/detail/io/platform/windows/handle.hpp
 * @brief Windows 句柄 RAII。
 */
#pragma once
#include <cstdint>
#include <utility>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#endif
namespace faio::io::windows {
#if defined(_WIN32)
using SocketHandle = SOCKET;
using FileHandle = HANDLE;
inline constexpr SocketHandle invalid_socket_handle = INVALID_SOCKET;

/** @brief 取得平台无效文件句柄值。 */
inline FileHandle invalid_file_handle() noexcept {
  return INVALID_HANDLE_VALUE;
}
#else
/** @brief 平台无关的原生句柄表示。 */
using SocketHandle = std::uintptr_t;
using FileHandle = void*;
inline constexpr SocketHandle invalid_socket_handle = ~SocketHandle{};

/** @brief 取得平台无效文件句柄值。 */
inline FileHandle invalid_file_handle() noexcept {
  return reinterpret_cast<FileHandle>(~std::uintptr_t{});
}
#endif
/**  @brief 独占原生 socket；只支持显式 release 和恰好一次 closesocket。 */
class OwnedSocketHandle {
 public:
  /** @brief 构造独占原生套接字句柄。 */
  OwnedSocketHandle() noexcept = default;

  /** @brief 构造独占原生套接字句柄。 */
  explicit OwnedSocketHandle(SocketHandle handle) noexcept : handle_(handle) {}

  /** @brief 禁止复制构造独占原生套接字句柄。 */
  OwnedSocketHandle(const OwnedSocketHandle&) = delete;

  /** @brief 禁止复制赋值。 */
  OwnedSocketHandle& operator=(const OwnedSocketHandle&) = delete;

  /** @brief 移动构造独占原生套接字句柄。 */
  OwnedSocketHandle(OwnedSocketHandle&& other) noexcept : handle_(other.release()) {}

  /** @brief 移动赋值。 */
  OwnedSocketHandle& operator=(OwnedSocketHandle&& other) noexcept {
    if (this != &other) {
      reset();
      handle_ = other.release();
    }
    return *this;
  }

  /** @brief 销毁独占原生套接字句柄。 */
  ~OwnedSocketHandle() { reset(); }

  /** @brief 借用原生句柄，不转交关闭责任。 */
  SocketHandle get() const noexcept { return handle_; }

  /** @brief 转出原生句柄及关闭责任，并置空源对象。 */
  SocketHandle release() noexcept { return std::exchange(handle_, invalid_socket_handle); }

  /** @brief 判断是否持有有效状态。 */
  explicit operator bool() const noexcept { return handle_ != invalid_socket_handle; }

  /** @brief 关闭当前句柄并接管替换句柄。 */
  void reset(SocketHandle replacement = invalid_socket_handle) noexcept {
    const auto previous = std::exchange(handle_, replacement);
#if defined(_WIN32)
    if (previous != invalid_socket_handle)
      (void)::closesocket(previous);
#else
    (void)previous;
#endif
  }

 private:
  SocketHandle handle_{
      invalid_socket_handle}; /**< 独占拥有的原生句柄，移动或释放后置为平台无效值。 */
};

/**  @brief 独占文件 HANDLE；CloseHandle 与 closesocket 的所有权绝不互换。 */
class OwnedFileHandle {
 public:
  /** @brief 构造独占原生文件句柄。 */
  OwnedFileHandle() noexcept = default;

  /** @brief 构造独占原生文件句柄。 */
  explicit OwnedFileHandle(FileHandle handle) noexcept : handle_(handle) {}

  /** @brief 禁止复制构造独占原生文件句柄。 */
  OwnedFileHandle(const OwnedFileHandle&) = delete;

  /** @brief 禁止复制赋值。 */
  OwnedFileHandle& operator=(const OwnedFileHandle&) = delete;

  /** @brief 移动构造独占原生文件句柄。 */
  OwnedFileHandle(OwnedFileHandle&& other) noexcept : handle_(other.release()) {}

  /** @brief 移动赋值。 */
  OwnedFileHandle& operator=(OwnedFileHandle&& other) noexcept {
    if (this != &other) {
      reset();
      handle_ = other.release();
    }
    return *this;
  }

  /** @brief 销毁独占原生文件句柄。 */
  ~OwnedFileHandle() { reset(); }

  /** @brief 借用原生句柄，不转交关闭责任。 */
  FileHandle get() const noexcept { return handle_; }

  /** @brief 转出原生句柄及关闭责任，并置空源对象。 */
  FileHandle release() noexcept { return std::exchange(handle_, invalid_file_handle()); }

  /** @brief 判断是否持有有效状态。 */
  explicit operator bool() const noexcept { return handle_ && handle_ != invalid_file_handle(); }

  /** @brief 关闭当前句柄并接管替换句柄。 */
  void reset(FileHandle replacement = invalid_file_handle()) noexcept {
    const auto previous = std::exchange(handle_, replacement);
#if defined(_WIN32)
    if (previous && previous != invalid_file_handle())
      (void)::CloseHandle(previous);
#else
    (void)previous;
#endif
  }

 private:
  FileHandle handle_{
      invalid_file_handle()}; /**< 独占拥有的原生句柄，移动或释放后置为平台无效值。 */
};
}  // namespace faio::io::windows
