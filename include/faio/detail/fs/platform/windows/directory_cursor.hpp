#pragma once
/**
 * @file faio/detail/fs/platform/windows/directory_cursor.hpp
 * @brief Windows 固定目录 HANDLE 的有界批量枚举。
 */
#include "faio/detail/fs/platform/windows/metadata.hpp"
#include "faio/detail/io/core/services.hpp"
#include <array>
#include <cstring>
#include <optional>

namespace faio::fs::detail {
/**  @brief 一次原生枚举最多 16 KiB，take 只解析缓存，不调用系统枚举。 */
class NativeDirectoryCursor {
 public:
  /** @brief 原生目录枚举返回的名称和文件类型记录。 */
  struct entry_t {
    std::wstring name_;  /**< 持有目录项名称，避免借用会被下一批枚举覆盖的存储。 */
    DWORD attributes_{}; /**< Windows 原生文件属性，用于分类与权限映射。 */
  };

  static constexpr std::size_t buffer_size = 16 * 1024; /**< 原生目录枚举缓冲区的固定字节容量。 */
  io::IoContext context_;                               /**< 析构固定交给创建时的清理通道。 */
  io::windows::OwnedFileHandle handle_; /**< 指向目录对象的句柄，重命名不改变枚举锚点。 */
  alignas(FILE_ID_BOTH_DIR_INFO) std::array<
      std::byte,
      buffer_size> buffer_{}; /**< 对象持有的字节缓冲区，在异步挂起期间保持内容并满足地址要求。 */
  std::size_t position_{buffer_size};       /**< 缓存耗尽时使用固定哨兵，避免解析旧批次。 */
  bool eof_{};                              /**< 目录或输入是否已到末尾，后续读取据此立即返回。 */
  io::detail::OperationOwner close_record_; /**< 目录句柄创建前预留的关闭记录。 */

  /** @brief 初始化原生目录枚举游标。 */
  NativeDirectoryCursor(io::IoContext owner, HANDLE directory)
      : context_(std::move(owner)), handle_(directory) {}

  /** @brief 禁止复制此对象。 */
  NativeDirectoryCursor(const NativeDirectoryCursor&) = delete;

  /** @brief 关闭原生目录搜索句柄。 */
  ~NativeDirectoryCursor() {
    const HANDLE directory = handle_.release();
    if (valid_handle(directory))
      io::detail::submit_reserved_file_close(
          context_,
          std::move(close_record_),
          reinterpret_cast<io::detail::NativeDescriptor>(directory));
  }

  /** @brief 移交目录句柄的关闭责任，并将原句柄置空。 */
  HANDLE release() noexcept { return handle_.release(); }

  /**  @brief 仅在独立的文件服务中填充缓存；Windows 没有用于目录枚举的 IOCP 操作码。 */
  Expected<void> fill() noexcept {
    if (position_ != buffer_size || eof_)
      return {};
    if (!::GetFileInformationByHandleEx(handle_.get(),
                                        FileIdBothDirectoryInfo,
                                        buffer_.data(),
                                        static_cast<DWORD>(buffer_.size()))) {
      const DWORD error = ::GetLastError();
      if (error == ERROR_NO_MORE_FILES) {
        eof_ = true;
        return {};
      }
      return std::unexpected{io::windows::make_windows_error(error)};
    }
    position_ = 0;
    return {};
  }

  /**  @brief 返回独立持有的名称和属性，校验变长结构的边界，并避免违反别名规则。 */
  Expected<std::optional<entry_t>> take() {
    constexpr std::size_t header = offsetof(FILE_ID_BOTH_DIR_INFO, FileName);
    while (position_ != buffer_size) {
      if (position_ > buffer_size - header)
        return std::unexpected{make_error(EIO)};
      DWORD next{}, attributes{}, name_bytes{};
      const std::byte* record = buffer_.data() + position_;
      std::memcpy(&next, record + offsetof(FILE_ID_BOTH_DIR_INFO, NextEntryOffset), sizeof(next));
      std::memcpy(&attributes,
                  record + offsetof(FILE_ID_BOTH_DIR_INFO, FileAttributes),
                  sizeof(attributes));
      std::memcpy(&name_bytes,
                  record + offsetof(FILE_ID_BOTH_DIR_INFO, FileNameLength),
                  sizeof(name_bytes));
      const std::size_t available = buffer_size - position_;
      if (name_bytes % sizeof(wchar_t) || name_bytes > available - header
          || (next && (next < header + name_bytes || next > available || next % 8)))
        return std::unexpected{make_error(EIO)};
      std::wstring name(name_bytes / sizeof(wchar_t), L'\0');
      std::memcpy(name.data(), record + header, name_bytes);
      position_ = next ? position_ + next : buffer_size;
      if (name == L"." || name == L"..")
        continue;
      if (name.empty() || name.find(L'\0') != std::wstring::npos)
        return std::unexpected{make_error(EIO)};
      return std::optional<entry_t>{entry_t{std::move(name), attributes}};
    }
    return std::optional<entry_t>{};
  }
};
}  // namespace faio::fs::detail
