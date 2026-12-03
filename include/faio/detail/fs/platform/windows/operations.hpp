#pragma once
/**
 * @file faio/detail/fs/platform/windows/operations.hpp
 * @brief Windows 路径 API、递归目录操作和文件组合接口。
 */
#include "faio/detail/fs/platform/windows/directory_cursor.hpp"
#include "faio/detail/io/stream/algorithms.hpp"
#include "faio/detail/fs/platform/windows/file.hpp"
#include "faio/detail/fs/core/remove_options.hpp"
#include <stop_token>

namespace faio::fs {
namespace detail {
/**
 *  @brief 路径控制操作共用的句柄；BACKUP_SEMANTICS 同时支持文件与目录。
 * @param follow false 表示操作重解析点本身，防止删除越过链接边界。
 */
inline Expected<io::windows::OwnedFileHandle> open_path_handle(const Path& filename,
                                                               DWORD access = FILE_READ_ATTRIBUTES,
                                                               bool follow = true) {
  auto name = native_path(filename);
  if (!name)
    return std::unexpected{name.error()};
  io::windows::OwnedFileHandle handle{
      ::CreateFileW(name->c_str(),
                    access,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr,
                    OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT),
                    nullptr)};
  if (!handle)
    return std::unexpected{io::windows::make_windows_error(::GetLastError())};
  return handle;
}

/**  @brief 查询已有路径的元数据；不跟随链接时，检查符号链接或挂载点本身。 */
inline auto metadata_path(io::IoContext context, Path filename, bool follow) {
  return blocking::call(std::move(context),
                        [filename = std::move(filename), follow]() -> Expected<FileMetadata> {
                          auto handle = open_path_handle(filename, FILE_READ_ATTRIBUTES, follow);
                          if (!handle)
                            return std::unexpected{handle.error()};
                          return metadata_handle(handle->get());
                        });
}

/** @brief 判断文件系统错误是否表示目标不存在。 */
inline bool missing(const Error& error) noexcept {
  return error.domain() == ErrorDomain::WIN32_API
         && (error.value() == ERROR_FILE_NOT_FOUND || error.value() == ERROR_PATH_NOT_FOUND);
}
}  // namespace detail

/** @brief 取得文件或目录项的元数据快照。 */
inline auto metadata(io::IoContext context, Path filename) {
  return detail::metadata_path(std::move(context), std::move(filename), true);
}

/** @brief 取得链接自身的元数据，不跟随最终符号链接。 */
inline auto symlink_metadata(io::IoContext context, Path filename) {
  return detail::metadata_path(std::move(context), std::move(filename), false);
}

/**  @brief 仅设置 FILE_ATTRIBUTE_READONLY，保留 ACL、其它属性和时间戳。 */
inline auto set_permissions(io::IoContext context,
                            Path filename,
                            ::faio::fs::Permissions permissions) {
  return blocking::call(
      std::move(context), [filename = std::move(filename), permissions]() -> Expected<void> {
        auto handle =
            detail::open_path_handle(filename, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES);
        if (!handle)
          return std::unexpected{handle.error()};
        return detail::set_handle_permissions(handle->get(), permissions);
      });
}

/**  @brief 返回句柄解析后的最终绝对路径，保留 UTF-16 与长路径支持。 */
inline auto canonicalize(io::IoContext context, Path filename) {
  return blocking::call(std::move(context), [filename = std::move(filename)]() -> Expected<Path> {
    auto handle = detail::open_path_handle(filename);
    if (!handle)
      return std::unexpected{handle.error()};
    DWORD required = ::GetFinalPathNameByHandleW(
        handle->get(), nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!required)
      return std::unexpected{io::windows::make_windows_error(::GetLastError())};
    std::wstring final_path(static_cast<std::size_t>(required) + 1, L'\0');
    for (;;) {
      const DWORD count = ::GetFinalPathNameByHandleW(handle->get(),
                                                      final_path.data(),
                                                      static_cast<DWORD>(final_path.size()),
                                                      FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
      if (!count)
        return std::unexpected{io::windows::make_windows_error(::GetLastError())};
      if (count < final_path.size()) {
        final_path.resize(count);
        return Path{std::move(final_path)};
      }
      final_path.resize(static_cast<std::size_t>(count) + 1);
    }
  });
}

/**  @brief 在同一卷内重命名并替换已有文件；跨卷时返回操作系统错误，不隐式复制。 */
inline auto rename(io::IoContext context, Path source, Path destination) {
  return blocking::call(
      std::move(context),
      [source = std::move(source), destination = std::move(destination)]() -> Expected<void> {
        auto from = detail::native_path(source), to = detail::native_path(destination);
        if (!from)
          return std::unexpected{from.error()};
        if (!to)
          return std::unexpected{to.error()};
        if (!::MoveFileExW(from->c_str(), to->c_str(), MOVEFILE_REPLACE_EXISTING))
          return std::unexpected{io::windows::make_windows_error(::GetLastError())};
        return {};
      });
}

/**  @brief 删除文件或目录链接自身；普通目录由 remove_dir 专门处理。 */
inline Task<Expected<void>> remove_file(io::IoContext context, Path filename) {
  auto result = co_await blocking::call(
      std::move(context), [filename = std::move(filename)]() -> Expected<std::int64_t> {
        auto name = detail::native_path(filename);
        if (!name)
          return std::unexpected{name.error()};
        const DWORD attributes = ::GetFileAttributesW(name->c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES)
          return std::unexpected{io::windows::make_windows_error(::GetLastError())};
        const bool directory_link =
            (attributes & FILE_ATTRIBUTE_DIRECTORY) && (attributes & FILE_ATTRIBUTE_REPARSE_POINT);
        if ((attributes & FILE_ATTRIBUTE_DIRECTORY) && !directory_link)
          return std::unexpected{make_error(EISDIR)};
        if (!(directory_link ? ::RemoveDirectoryW(name->c_str()) : ::DeleteFileW(name->c_str())))
          return std::unexpected{io::windows::make_windows_error(::GetLastError())};
        return std::int64_t{1};
      });
  if (!result)
    co_return std::unexpected{result.error()};
  co_return Expected<void>{};
}

/**  @brief 创建硬链接；原生错误包括跨卷、目标已存在和文件系统不支持。 */
inline auto hard_link(io::IoContext context, Path source, Path destination) {
  return blocking::call(
      std::move(context),
      [source = std::move(source), destination = std::move(destination)]() -> Expected<void> {
        auto from = detail::native_path(source), to = detail::native_path(destination);
        if (!from)
          return std::unexpected{from.error()};
        if (!to)
          return std::unexpected{to.error()};
        if (!::CreateHardLinkW(to->c_str(), from->c_str(), nullptr))
          return std::unexpected{io::windows::make_windows_error(::GetLastError())};
        return {};
      });
}

/**
 *  @brief 创建文件或目录符号链接，保留相对 target 的原始表示。
 * @details 支持 Developer Mode 的免提权标志；旧系统仅在不支持标志时重试。
 *          本 API 根据现存目标类型选择目录标志，悬空目标按文件链接处理。
 */
inline auto symlink(io::IoContext context, Path source, Path destination) {
  return blocking::call(
      std::move(context),
      [source = std::move(source), destination = std::move(destination)]() -> Expected<void> {
        auto to = detail::native_path(destination);
        if (!to)
          return std::unexpected{to.error()};
        if (source.empty() || source.native().find(L'\0') != std::wstring::npos)
          return std::unexpected{make_error(EINVAL)};
        const auto resolved_target =
            source.is_absolute() ? source : destination.parent_path() / source;
        auto from = detail::native_path(resolved_target);
        if (!from)
          return std::unexpected{from.error()};
        const DWORD attributes = ::GetFileAttributesW(from->c_str());
        const DWORD type =
            attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)
                ? SYMBOLIC_LINK_FLAG_DIRECTORY
                : 0;
        const auto target = source.is_absolute() ? *from : source.native();
        if (!::CreateSymbolicLinkW(to->c_str(), target.c_str(), type | 0x2)) {
          const DWORD error = ::GetLastError();
          if (error != ERROR_INVALID_PARAMETER
              || !::CreateSymbolicLinkW(to->c_str(), target.c_str(), type))
            return std::unexpected{io::windows::make_windows_error(
                error == ERROR_INVALID_PARAMETER ? ::GetLastError() : error)};
        }
        return {};
      });
}

/**  @brief 创建单层目录；权限参数只影响本次新建对象的只读位。 */
inline auto create_dir(io::IoContext context,
                       Path filename,
                       ::faio::fs::Permissions permissions = ::faio::fs::Permissions{
                           std::filesystem::perms::all}) {
  return blocking::call(
      std::move(context), [filename = std::move(filename), permissions]() -> Expected<void> {
        auto name = detail::native_path(filename);
        if (!name)
          return std::unexpected{name.error()};
        if (!::CreateDirectoryW(name->c_str(), nullptr))
          return std::unexpected{io::windows::make_windows_error(::GetLastError())};
        if (permissions.readonly()
            && !::SetFileAttributesW(name->c_str(),
                                     FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY))
          return std::unexpected{io::windows::make_windows_error(::GetLastError(), 1)};
        return {};
      });
}

/**  @brief 逐层建立，已有目录仅验证类型，不改写其权限或 ACL。 */
inline Task<Expected<void>> create_dir_all(
    io::IoContext context,
    Path filename,
    ::faio::fs::Permissions permissions = ::faio::fs::Permissions{std::filesystem::perms::all}) {
  if (filename.empty())
    co_return std::unexpected{make_error(ENOENT)};
  Path prefix;
  std::size_t depth = 0;
  for (const auto& component : filename) {
    prefix /= component;
    if (prefix == filename.root_path() || prefix == filename.root_name())
      continue;
    if (++depth > 256 || prefix.native().size() > 32767)
      co_return std::unexpected{make_error(ENAMETOOLONG)};
    auto result = co_await create_dir(context, prefix, permissions);
    if (!result) {
      if (result.error().domain() != ErrorDomain::WIN32_API
          || result.error().value() != ERROR_ALREADY_EXISTS)
        co_return std::unexpected{result.error()};
      auto attributes = co_await metadata(context, prefix);
      if (!attributes)
        co_return std::unexpected{attributes.error()};
      if (!attributes->is_dir())
        co_return std::unexpected{make_error(ENOTDIR)};
    }
    co_await this_coro::yield_if_needed();
  }
  co_return Expected<void>{};
}

/**  @brief 删除空目录或目录链接自身，非空目录保留并返回原生错误。 */
inline auto remove_dir(io::IoContext context, Path filename) {
  return blocking::call(std::move(context), [filename = std::move(filename)]() -> Expected<void> {
    auto name = detail::native_path(filename);
    if (!name)
      return std::unexpected{name.error()};
    if (!::RemoveDirectoryW(name->c_str()))
      return std::unexpected{io::windows::make_windows_error(::GetLastError())};
    return {};
  });
}

namespace detail {
/**  @brief 相对于句柄进行后序深度优先遍历；所有重解析点均只删除自身，不进入其目标。 */
class RemoveTreeState {
 public:
  /** @brief 递归目录遍历中持有单级目录及处理进度的栈帧。 */
  struct frame_t {
    std::shared_ptr<NativeDirectoryCursor>
        cursor_;        /**< 共享文件位置或目录枚举游标，由对应的平台实现推进。 */
    std::size_t bytes_; /**< 当前批次或帧占用的字节数。 */
  };

  io::IoContext context_; /**< 持有所属 I/O 上下文租约，用于确定资源归属、选择服务并安全排空。 */
  Path root_;             /**< 递归文件操作的根路径副本。 */
  recursive_remove_options_t options_; /**< 当前文件操作的选项副本。 */
  std::vector<frame_t> stack_;         /**< 递归删除的显式遍历栈，避免递归调用栈随目录深度增长。 */
  std::size_t state_bytes_{};          /**< 当前遍历状态占用的字节数，用于检查内存预算。 */
  bool initialized_{}, done_{};        /**< 操作是否已结束，后续推进据此直接返回。 */

  /** @brief 保存递归删除的路径、资源预算和 I/O 上下文。 */
  RemoveTreeState(io::IoContext owner, Path name, recursive_remove_options_t limits)
      : context_(std::move(owner)),
        root_(std::move(name)),
        options_(limits),
        state_bytes_(root_.native().size() * sizeof(wchar_t)) {}

  /**  @brief 单个服务任务最多处理 batch_size 步；出错时附带本批实际删除的条目数。 */
  Expected<std::uint64_t> advance(std::stop_token stop) {
    std::uint64_t removed = 0;
    auto failure = [&](const Error& error) -> Expected<std::uint64_t> {
      return std::unexpected{error.with_progress(removed + error.progress())};
    };
    for (std::size_t step = 0; step < options_.batch_size_ && !done_; ++step) {
      if (stop.stop_requested() || context_.stopped())
        return failure(make_error(ECANCELED));
      if (!initialized_) {
        initialized_ = true;
        auto handle =
            open_path_handle(root_, DELETE | FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, false);
        if (!handle) {
          if (missing(handle.error())) {
            done_ = true;
            break;
          }
          return failure(handle.error());
        }
        auto attributes = metadata_handle(handle->get());
        if (!attributes)
          return failure(attributes.error());
        FILE_ATTRIBUTE_TAG_INFO root_tag{};
        if (!::GetFileInformationByHandleEx(
                handle->get(), FileAttributeTagInfo, &root_tag, sizeof(root_tag)))
          return failure(io::windows::make_windows_error(::GetLastError()));
        if (!attributes->is_dir() || (root_tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
          auto result = delete_handle(handle->get());
          if (!result)
            return failure(result.error());
          ++removed;
          done_ = true;
          break;
        }
        if (sizeof(NativeDirectoryCursor) + sizeof(frame_t)
            > options_.max_state_bytes_ - state_bytes_)
          return failure(make_error(ENAMETOOLONG));
        auto cursor = std::make_shared<NativeDirectoryCursor>(context_, INVALID_HANDLE_VALUE);
        cursor->close_record_ =
            io::detail::reserve_file_close(context_, io::detail::NativeHandleKind::WINDOWS_HANDLE);
        cursor->handle_ = std::move(*handle);
        const auto bytes = sizeof(NativeDirectoryCursor) + sizeof(frame_t);
        stack_.push_back({std::move(cursor), bytes});
        state_bytes_ += bytes;
        continue;
      }
      auto current = stack_.back().cursor_;
      auto entry = current->take();
      if (!entry)
        return failure(entry.error());
      if (!*entry && !current->eof_) {
        auto filled = current->fill();
        if (!filled)
          return failure(filled.error());
        continue;
      }
      if (!*entry) {
        auto result = delete_handle(current->handle_.get());
        if (!result)
          return failure(result.error());
        state_bytes_ -= stack_.back().bytes_;
        stack_.pop_back();
        ::CloseHandle(current->release());
        ++removed;
        if (stack_.empty())
          done_ = true;
        continue;
      }
      const auto& item = **entry;
      auto child = open_relative(
          current->handle_.get(), item.name_, DELETE | FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES);
      if (!child) {
        if (missing(child.error()))
          continue;
        return failure(child.error());
      }
      const auto attributes = metadata_handle(child->get());
      if (!attributes)
        return failure(attributes.error());
      FILE_ATTRIBUTE_TAG_INFO tag{};
      if (!::GetFileInformationByHandleEx(child->get(), FileAttributeTagInfo, &tag, sizeof(tag)))
        return failure(io::windows::make_windows_error(::GetLastError()));
      if (!attributes->is_dir() || (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        auto result = delete_handle(child->get());
        if (!result)
          return failure(result.error());
        ++removed;
        continue;
      }
      if (stack_.size() >= options_.max_depth_)
        return failure(make_error(ELOOP));
      constexpr std::size_t bytes = sizeof(NativeDirectoryCursor) + sizeof(frame_t);
      if (bytes > options_.max_state_bytes_ - state_bytes_)
        return failure(make_error(ENAMETOOLONG));
      auto cursor = std::make_shared<NativeDirectoryCursor>(context_, INVALID_HANDLE_VALUE);
      cursor->close_record_ =
          io::detail::reserve_file_close(context_, io::detail::NativeHandleKind::WINDOWS_HANDLE);
      cursor->handle_ = std::move(*child);
      stack_.push_back({std::move(cursor), bytes});
      state_bytes_ += bytes;
    }
    return removed;
  }
};
}  // namespace detail

/**  @brief 按资源上限递归删除；取消或异常退出时，通过各游标保留的清理通道关闭剩余 HANDLE。 */
inline Task<Expected<std::uint64_t>> remove_dir_all(io::IoContext context,
                                                    Path filename,
                                                    recursive_remove_options_t options = {}) {
  if (!options.max_depth_ || !options.batch_size_ || options.batch_size_ > 4096
      || filename.native().size() > options.max_state_bytes_ / sizeof(wchar_t))
    co_return std::unexpected{make_error(EINVAL)};
  detail::CleanupScope cleanup{context};
  if (!cleanup)
    co_return std::unexpected{make_error(ECANCELED)};
  auto state = std::make_shared<detail::RemoveTreeState>(context, std::move(filename), options);
  const auto stop = co_await this_coro::stop_token();
  std::uint64_t total = 0;
  try {
    while (!state->done_) {
      auto count = co_await blocking::call(context, [state, stop] { return state->advance(stop); });
      if (!count)
        co_return std::unexpected{count.error().with_progress(total + count.error().progress())};
      total += *count;
      co_await this_coro::yield_if_needed();
    }
  } catch (const OperationCancelled&) {
    co_return std::unexpected{::faio::Error{ECANCELED, total}};
  }
  co_return total;
}

/**  @brief 按有界数据块复制，每块交还协作预算；失败时保留已写入的字节数。 */
inline Task<Expected<std::uint64_t>> copy(io::IoContext context, Path source, Path destination) {
  auto input = co_await File::open(context, std::move(source));
  if (!input)
    co_return std::unexpected{input.error()};
  auto source_metadata = co_await input->metadata();
  if (!source_metadata)
    co_return std::unexpected{source_metadata.error()};
  if (!source_metadata->is_file())
    co_return std::unexpected{make_error(EINVAL)};
  auto output =
      co_await File::open(context, std::move(destination), OpenOptions{}.write().create());
  if (!output)
    co_return std::unexpected{output.error()};
  auto destination_metadata = co_await output->metadata();
  if (!destination_metadata)
    co_return std::unexpected{destination_metadata.error()};
  if (source_metadata->same_file(*destination_metadata))
    co_return std::unexpected{make_error(EINVAL)};
  auto truncated = co_await output->set_len(0);
  if (!truncated)
    co_return std::unexpected{truncated.error()};
  auto transferred = co_await io::copy(*input, *output);
  if (!transferred)
    co_return std::unexpected{transferred.error()};
  auto permissions = co_await output->set_permissions(source_metadata->permissions());
  if (!permissions)
    co_return std::unexpected{permissions.error().with_progress(*transferred)};
  auto closed = co_await output->close();
  if (!closed)
    co_return std::unexpected{closed.error().with_progress(*transferred)};
  auto input_closed = co_await input->close();
  if (!input_closed)
    co_return std::unexpected{input_closed.error().with_progress(*transferred)};
  co_return transferred;
}

/** @brief 将完整文件读入自有缓冲区，并检查字节上限。 */
inline Task<Expected<std::vector<char>>> read(io::IoContext context,
                                              Path filename,
                                              std::size_t max_bytes = 256 * 1024 * 1024) {
  auto input = co_await File::open(std::move(context), std::move(filename));
  if (!input)
    co_return std::unexpected{input.error()};
  std::vector<char> result;
  auto count = co_await io::read_to_end(*input, result, max_bytes);
  if (!count)
    co_return std::unexpected{count.error()};
  if (*count == max_bytes) {
    std::array<char, 1> probe;
    auto tail = co_await input->read(probe);
    if (!tail)
      co_return std::unexpected{tail.error()};
    if (*tail)
      co_return std::unexpected{::faio::Error{EFBIG, *count}};
  }
  co_return result;
}

/** @brief 读取字节并追加到字符串，按已完成的字节进度传播错误。 */
inline Task<Expected<std::string>> read_to_string(io::IoContext context,
                                                  Path filename,
                                                  std::size_t max_bytes = 256 * 1024 * 1024) {
  auto contents = co_await read(std::move(context), std::move(filename), max_bytes);
  if (!contents)
    co_return std::unexpected{contents.error()};
  co_return std::string(contents->begin(), contents->end());
}

/** @brief 创建或截断文件后写入全部内容。 */
inline Task<Expected<void>> write(io::IoContext context,
                                  Path filename,
                                  std::span<const char> contents) {
  auto output = co_await File::create(std::move(context), std::move(filename));
  if (!output)
    co_return std::unexpected{output.error()};
  auto written = co_await output->write_all(contents);
  if (!written)
    co_return std::unexpected{written.error()};
  co_return co_await output->close();
}

/** @brief 创建或截断文件后写入全部内容。 */
inline Task<Expected<void>> write(io::IoContext context, Path filename, io::IoBuffer contents) {
  co_return co_await write(std::move(context), std::move(filename), contents.bytes());
}

/** @brief 只在创建请求时读取默认 context；后续操作、路径访问和析构均不依赖执行线程的 TLS。 */
inline auto metadata(Path name) {
  return metadata(io::IoContext::current(), std::move(name));
}

/** @brief 取得链接自身的元数据，不跟随最终符号链接。 */
inline auto symlink_metadata(Path name) {
  return symlink_metadata(io::IoContext::current(), std::move(name));
}

/** @brief 设置目标文件的权限。 */
inline auto set_permissions(Path name, ::faio::fs::Permissions value) {
  return set_permissions(io::IoContext::current(), std::move(name), value);
}

/** @brief 解析符号链接并返回规范化绝对路径。 */
inline auto canonicalize(Path name) {
  return canonicalize(io::IoContext::current(), std::move(name));
}

/** @brief 将路径重命名或移动到目标位置。 */
inline auto rename(Path from, Path to) {
  return rename(io::IoContext::current(), std::move(from), std::move(to));
}

/** @brief 删除一个文件或符号链接路径。 */
inline auto remove_file(Path name) {
  return remove_file(io::IoContext::current(), std::move(name));
}

/** @brief 为已有文件创建硬链接。 */
inline auto hard_link(Path from, Path to) {
  return hard_link(io::IoContext::current(), std::move(from), std::move(to));
}

/** @brief 创建指向指定目标的符号链接。 */
inline auto symlink(Path from, Path to) {
  return symlink(io::IoContext::current(), std::move(from), std::move(to));
}

/** @brief 创建单个目录。 */
inline auto create_dir(Path name,
                       ::faio::fs::Permissions value = ::faio::fs::Permissions{
                           std::filesystem::perms::all}) {
  return create_dir(io::IoContext::current(), std::move(name), value);
}

/** @brief 创建路径中缺少的各级目录。 */
inline auto create_dir_all(Path name) {
  return create_dir_all(io::IoContext::current(), std::move(name));
}

/** @brief 删除一个空目录。 */
inline auto remove_dir(Path name) {
  return remove_dir(io::IoContext::current(), std::move(name));
}

/** @brief 递归删除目录树，遵循删除选项及链接边界。 */
inline auto remove_dir_all(Path name, recursive_remove_options_t options = {}) {
  return remove_dir_all(io::IoContext::current(), std::move(name), options);
}

/** @brief 复制文件内容并返回复制的字节数。 */
inline auto copy(Path from, Path to) {
  return copy(io::IoContext::current(), std::move(from), std::move(to));
}

/** @brief 将完整文件读入自有缓冲区，并检查字节上限。 */
inline auto read(Path name, std::size_t limit = 256 * 1024 * 1024) {
  return read(io::IoContext::current(), std::move(name), limit);
}

/** @brief 读取字节并追加到字符串，按已完成的字节进度传播错误。 */
inline auto read_to_string(Path name, std::size_t limit = 256 * 1024 * 1024) {
  return read_to_string(io::IoContext::current(), std::move(name), limit);
}

/** @brief 创建或截断文件后写入全部内容。 */
inline auto write(Path name, std::span<const char> contents) {
  return write(io::IoContext::current(), std::move(name), contents);
}

/** @brief 创建或截断文件后写入全部内容。 */
inline auto write(Path name, io::IoBuffer contents) {
  return write(io::IoContext::current(), std::move(name), std::move(contents));
}

/** @brief 创建或截断文件后写入全部内容。 */
inline auto write(Path name, std::string_view contents) {
  return write(io::IoContext::current(),
               std::move(name),
               std::span<const char>{contents.data(), contents.size()});
}

/**  @brief 可复用的目录创建配置，权限只影响本次新建目录。 */
class DirBuilder {
 public:
  /** @brief 设置目录构建器是否递归创建父目录。 */
  DirBuilder& recursive(bool enabled = true) noexcept {
    recursive_ = enabled;
    return *this;
  }

  /** @brief 设置新目录的权限选项。 */
  DirBuilder& permissions(::faio::fs::Permissions value) noexcept {
    permissions_ = value;
    return *this;
  }

  /** @brief 按构建器选项创建目录。 */
  auto create(io::IoContext context, Path name) const {
    return create_owned(std::move(context), std::move(name), recursive_, permissions_);
  }

  /** @brief 按构建器选项创建目录。 */
  auto create(Path name) const { return create(io::IoContext::current(), std::move(name)); }

 private:
  /**  @brief 通过一个 task 为两种等待器提供相同的返回类型；所有配置按值复制，不借用 this。 */
  static Task<Expected<void>> create_owned(io::IoContext context,
                                           Path name,
                                           bool recursive,
                                           ::faio::fs::Permissions permissions) {
    if (recursive)
      co_return co_await create_dir_all(std::move(context), std::move(name), permissions);
    co_return co_await create_dir(std::move(context), std::move(name), permissions);
  }

  bool recursive_{}; /**< 是否递归处理目标目录及其子目录。 */
  ::faio::fs::Permissions permissions_{
      std::filesystem::perms::all}; /**< 创建文件或目录时使用的权限配置。 */
};
}  // namespace faio::fs
