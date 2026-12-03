/**
 * @file faio/detail/fs/platform/linux/directory_cursor.hpp
 * @brief 原生目录游标。
 */
#pragma once
#include "faio/detail/coroutine/task.hpp"
#include "faio/detail/fs/provider/file_request.hpp"
#include "faio/detail/fs/provider/unix_file_service.hpp"
#include "faio/detail/io/core/services.hpp"
#include "faio/detail/coroutine/wait/completion_event.hpp"
#include <array>
#include <cstring>
#include <dirent.h>
#include <sys/syscall.h>

namespace faio::fs::detail {
/**
 *  @brief Linux 目录 fd 及有界枚举缓存；OPEN/CLOSE 使用原生请求，getdents64 单独走回退路径。
 * @details 当前内核没有 GETDENTS 操作码。fill 仅在独立的文件服务中调用；take 只解析
 *          已有缓存，不发起系统调用。其余目录操作不借用该服务。
 */
class NativeDirectoryCursor {
 public:
  /** @brief 原生目录枚举返回的名称和文件类型记录。 */
  struct entry_t {
    std::string name_;     /**< 文件名副本，不借用下一次 fill 将覆盖的缓存。 */
    unsigned char type_{}; /**< d_type 仅作为提示，安全检查使用相对于 fd 的 STATX。 */
  };

  static constexpr std::size_t buffer_size = 4096; /**< 单次枚举内存/系统调用预算。 */
  io::IoContext context_; /**< 保存目录原生关闭操作的归属，不读取恢复线程的 TLS。 */
  int descriptor_{-1};    /**< release 后设为 -1，确保只有一个调用方接管关闭责任。 */
  std::array<char, buffer_size> buffer_{};  /**< 游标持有 getdents64 的输出。 */
  std::size_t position_{}, size_{};         /**< 当前有效数据的数量。 */
  bool eof_{};                              /**< 枚举返回零字节后不再重复调用系统接口。 */
  io::detail::OperationOwner close_record_; /**< 原生 OPEN 交付后保留的关闭额度。 */
  std::optional<::faio::Error> close_error_;
  ::faio::detail::CompletionEvent close_completion_;

  /** @brief 初始化原生目录枚举游标。 */
  NativeDirectoryCursor(io::IoContext owner, int fd)
      : context_(std::move(owner)), descriptor_(fd) {}

  /** @brief 禁止复制此对象。 */
  NativeDirectoryCursor(const NativeDirectoryCursor&) = delete;

  /**  @brief 因异常或取消退出时，接管唯一的 fd，优先提交原生 CLOSE 并等待关闭操作排空。 */
  ~NativeDirectoryCursor() {
    const int fd = release();
    if (fd >= 0)
      io::detail::submit_reserved_file_close(context_, std::move(close_record_), fd);
  }

  /**  @brief 只移交一次句柄，后续析构和显式 close 均读取到 -1。 */
  int release() noexcept { return std::exchange(descriptor_, -1); }

  /**  @brief 缓存耗尽时使用的唯一目录枚举回退调用，每次最多读取 4 KiB。 */
  Expected<void> fill() {
    if (position_ != size_ || eof_)
      return {};
    long count;
    do {
      count = ::syscall(SYS_getdents64, descriptor_, buffer_.data(), buffer_.size());
    } while (count < 0 && errno == EINTR);
    if (count < 0)
      return std::unexpected{make_error(errno)};
    position_ = 0;
    size_ = static_cast<std::size_t>(count);
    eof_ = !size_;
    return {};
  }

  /** @brief 解析已有记录；结果为空且尚未到末尾时需要调用 fill。 */
  Expected<std::optional<entry_t>> take() {
    for (;;) {
      if (position_ == size_)
        return std::optional<entry_t>{};
      constexpr std::size_t name_offset = 19;
      if (size_ - position_ <= name_offset)
        return std::unexpected{make_error(EIO)};
      const char* record = buffer_.data() + position_;
      std::uint16_t length;
      std::memcpy(&length, record + 16, sizeof(length));
      if (length <= name_offset || length > size_ - position_)
        return std::unexpected{make_error(EIO)};
      const char* name = record + name_offset;
      const char* end = static_cast<const char*>(std::memchr(name, 0, length - name_offset));
      if (!end)
        return std::unexpected{make_error(EIO)};
      position_ += length;
      std::string owned{name, end};
      if (owned == "." || owned == "..")
        continue;
      return std::optional<entry_t>{
          entry_t{std::move(owned), static_cast<unsigned char>(record[18])}};
    }
  }
};

/**  @brief 通过原生请求打开目录；操作失败或分配抛出异常时，仍将已取得的 fd 交回原生关闭流程。 */
inline Task<Expected<std::shared_ptr<NativeDirectoryCursor>>> open_native_directory(
    io::IoContext context, int parent, std::string filename, bool no_follow) {
  auto cursor = std::make_shared<NativeDirectoryCursor>(context, -1);
  auto opening =
      open_file_descriptor(context,
                           cursor,
                           parent,
                           std::move(filename),
                           O_RDONLY | O_DIRECTORY | O_CLOEXEC | (no_follow ? O_NOFOLLOW : 0),
                           mode_t{});
  auto opened = co_await opening;
  if (!opened)
    co_return std::unexpected{opened.error()};
  if (auto close_record = opening.take_result_cleanup())
    cursor->close_record_ = std::move(close_record);
  cursor->descriptor_ = static_cast<int>(*opened);
  co_return cursor;
}

/**  @brief 不可取消的原生目录 CLOSE，接管 fd 后等待唯一的最终 CQE。 */
inline Task<Expected<void>> close_native_directory(std::shared_ptr<NativeDirectoryCursor> cursor) {
  const int fd = cursor->release();
  if (fd < 0)
    co_return Expected<void>{};
  io::detail::submit_reserved_file_close(
      cursor->context_, std::move(cursor->close_record_), fd, [cursor](int error) {
        if (error)
          cursor->close_error_ = io::detail::decode_io_error(error);
        cursor->close_completion_.notify();
      });
  co_await cursor->close_completion_.wait();
  if (cursor->close_error_)
    co_return std::unexpected{*cursor->close_error_};
  co_return Expected<void>{};
}
}  // namespace faio::fs::detail
