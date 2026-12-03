/**
 * @file faio/detail/fs/platform/linux/remove_tree.hpp
 * @brief 递归删除遍历。
 */
#pragma once
#include "faio/detail/coroutine/context/this_coro.hpp"
#include "faio/detail/fs/core/remove_options.hpp"
#include "faio/detail/fs/platform/linux/directory_cursor.hpp"
#include "faio/detail/fs/provider/unix_file_service.hpp"
#include "faio/detail/fs/provider/file_request.hpp"
#include <vector>

namespace faio::fs::detail {
/**
 *  @brief 相对于 fd 的删除请求；使用原生 UNLINKAT 提交，仅在操作码不可用时选择服务。
 * @param context 拥有本次请求和取消、关闭责任的 IO 域。
 * @param parent 解析 filename 的父目录 fd；AT_FDCWD 表示进程工作目录。
 * @param filename 由请求持有的名称，在最终 CQE 到达前不借用枚举缓存。
 * @param flags AT_REMOVEDIR 删除目录；零删除非目录或符号链接本身。
 * @return 成功完成一项删除的直接 awaitable；错误进度保留已发生的副作用。
 */
inline auto unlink_relative(io::IoContext context, int parent, std::string filename, int flags) {
  class UnlinkOperation {
   public:
    int parent_;           /**< 保持打开的父目录描述符，删除子项时采用相对路径操作。 */
    std::string filename_; /**< 相对于父目录的名称副本，避免借用可变枚举缓冲区。 */
    int flags_;            /**< 本次原生操作的标志位，按对应系统调用语义解释。 */

    /** @brief 生成相对父目录的删除参数并接管名称。 */
    auto native_parameters() && {
      io::detail::TypedRequest<io::detail::OperationKind::UNLINKAT> request;
      request.fd_ = parent_;
      request.path_ = std::move(filename_);
      request.flags_ = flags_;
      return request;
    }

    /** @brief 执行当前文件请求的同步回退调用。 */
    Expected<std::int64_t> operator()() const noexcept {
      if (::unlinkat(parent_, filename_.c_str(), flags_))
        return std::unexpected{make_error(errno)};
      return 1;
    }
  };

  return void_file_request(std::move(context), UnlinkOperation{parent, std::move(filename), flags});
}

/**
 *  @brief 通过原生请求按深度优先顺序遍历目录；仅用辅助服务执行没有操作码的 getdents64，以填充缓存。
 * @param context 承担原生请求、回退枚举和停机排空的 IO 上下文。
 * @param root 要删除的根路径；根是符号链接时只删除链接本身。
 * @param options 深度、内存和协作批次的上限，已由公开入口验证。
 * @return 已成功删除的条目数；失败时，error.progress 保留累计删除数量。
 * @details 父目录 fd 保留到子项删除完成；STATX 不跟随链接，OPENAT 使用 O_NOFOLLOW。
 *          无论正常结束、出错还是取消，目录描述符都通过原生 CLOSE/CQE 流程关闭。
 */
inline Task<Expected<std::uint64_t>> remove_native_tree(io::IoContext context,
                                                        Path root,
                                                        recursive_remove_options_t options) {
  struct frame_t {
    std::shared_ptr<NativeDirectoryCursor>
        cursor_; /**< 当前目录 fd 及有界枚举缓存，由显式栈持有，无需递归协程帧，可统一限制深度和状态内存。 */
    int parent_;       /**< 下层帧关闭和删除时，上层帧仍持有这个父目录 fd。 */
    std::string name_; /**< 拥有相对名称；缓存下一次填充不会覆盖它。 */
  };

  std::vector<frame_t> stack;
  std::uint64_t removed = 0;
  std::size_t steps = 0;
  std::size_t bytes = root.native().size();
  auto failure = [&](const Error& error) -> Expected<std::uint64_t> {
    return std::unexpected{
        error.with_progress(static_cast<std::size_t>(removed) + error.progress())};
  };
  auto stop = co_await this_coro::stop_token();
  auto attributes = co_await FileMetadataService{context, AT_FDCWD, root, false};
  if (!attributes) {
    if (attributes.error().value() == ENOENT)
      co_return std::uint64_t{0};
    co_return failure(attributes.error());
  }
  if (!attributes->is_dir()) {
    auto result = co_await unlink_relative(context, AT_FDCWD, root.native(), 0);
    if (!result)
      co_return failure(result.error());
    co_return std::uint64_t{1};
  }
  constexpr std::size_t frame_bytes = sizeof(NativeDirectoryCursor) + sizeof(frame_t);
  if (frame_bytes > options.max_state_bytes_ - bytes)
    co_return failure(make_error(ENAMETOOLONG));
  auto opened = co_await open_native_directory(context, AT_FDCWD, root.native(), true);
  if (!opened)
    co_return failure(opened.error());
  stack.push_back({std::move(*opened), AT_FDCWD, root.native()});
  bytes += frame_bytes;
  while (!stack.empty()) {
    if (stop.stop_requested() || context.stopped())
      co_return failure(make_error(ECANCELED));
    auto& current = stack.back();
    auto entry = current.cursor_->take();
    if (!entry)
      co_return failure(entry.error());
    if (!*entry && !current.cursor_->eof_) {
      auto cursor = current.cursor_;
      auto filled = co_await blocking::call(context, [cursor] { return cursor->fill(); });
      if (!filled)
        co_return failure(filled.error());
      continue;
    }
    if (!*entry) {
      auto completed = std::move(current);
      stack.pop_back();
      bytes -= frame_bytes + (stack.empty() ? 0 : completed.name_.size());
      auto closed = co_await close_native_directory(completed.cursor_);
      if (!closed)
        co_return failure(closed.error());
      auto result =
          co_await unlink_relative(context, completed.parent_, completed.name_, AT_REMOVEDIR);
      if (!result)
        co_return failure(result.error());
      ++removed;
      if (++steps >= options.batch_size_) {
        steps = 0;
        co_await this_coro::yield();
      } else
        co_await this_coro::yield_if_needed();
      continue;
    }
    const int parent = current.cursor_->descriptor_;
    auto& name = (*entry)->name_;
    auto child = co_await FileMetadataService{context, parent, name, false};
    if (!child)
      co_return failure(child.error());
    if (!child->is_dir()) {
      auto result = co_await unlink_relative(context, parent, name, 0);
      if (!result)
        co_return failure(result.error());
      ++removed;
    } else {
      if (stack.size() >= options.max_depth_)
        co_return failure(make_error(ELOOP));
      if (frame_bytes > options.max_state_bytes_ - bytes
          || name.size() > options.max_state_bytes_ - bytes - frame_bytes)
        co_return failure(make_error(ENAMETOOLONG));
      auto directory = co_await open_native_directory(context, parent, name, true);
      if (!directory)
        co_return failure(directory.error());
      bytes += frame_bytes + name.size();
      stack.push_back({std::move(*directory), parent, std::move(name)});
    }
    if (++steps >= options.batch_size_) {
      steps = 0;
      co_await this_coro::yield();
    } else
      co_await this_coro::yield_if_needed();
  }
  co_return removed;
}
}  // namespace faio::fs::detail
