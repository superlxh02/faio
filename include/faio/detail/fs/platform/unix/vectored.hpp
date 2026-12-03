/**
 * @file faio/detail/fs/platform/unix/vectored.hpp
 * @brief 分散聚集文件 I/O。
 */
#pragma once
#include "faio/detail/fs/file.hpp"

namespace faio::fs::detail {
/**  @brief 校验分散读取或聚集写入的描述数组；请求复制数组，数据缓冲区仍从调用方借用。 */
inline Expected<std::vector<iovec>> copy_vectors(std::span<const iovec> input) {
  if (input.size() > IOV_MAX)
    return std::unexpected{make_error(EINVAL)};
  std::size_t total = 0;
  for (const auto& vector : input) {
    if (vector.iov_len && !vector.iov_base)
      return std::unexpected{make_error(EFAULT)};
    if (vector.iov_len > static_cast<std::size_t>(SSIZE_MAX) - total)
      return std::unexpected{make_error(EINVAL)};
    total += vector.iov_len;
  }
  return std::vector<iovec>{input.begin(), input.end()};
}

/**  @brief 持有一份 iovec 元数据；原生提交时移交数组，服务路径则直接读取同一个数组。 */
template <bool Writing>
class vectored_file_operation {
 public:
  std::shared_ptr<FileState>
      state_;                  /**< 共享持有操作状态，保证其在异步执行和领取结果期间地址不变。 */
  std::vector<iovec> vectors_; /**< 分散聚集 IO 的缓冲区描述，负载仍须由调用方保持有效。 */
  std::uint64_t position_;     /**< 当前逻辑游标的字节偏移；更新受所属游标锁保护。 */

  /** @brief 生成当前方向的向量参数并移交描述数组。 */
  auto native_parameters() && {
    io::detail::TypedRequest<Writing ? io::detail::OperationKind::WRITEV
                                     : io::detail::OperationKind::READV>
        request;
    request.fd_ = state_->descriptor_.load();
    request.offset_ = Writing && state_->append_ ? UINT64_MAX : position_;
    request.vectors_ = std::move(vectors_);
    return request;
  }

  /** @brief 执行当前文件请求的同步回退调用。 */
  Expected<std::size_t> operator()() const noexcept {
    ssize_t count;
    do {
      if (Writing && state_->append_)
        count = ::writev(state_->descriptor_, vectors_.data(), static_cast<int>(vectors_.size()));
      else if (Writing)
        count = ::pwritev(state_->descriptor_,
                          vectors_.data(),
                          static_cast<int>(vectors_.size()),
                          static_cast<off_t>(position_));
      else
        count = ::preadv(state_->descriptor_,
                         vectors_.data(),
                         static_cast<int>(vectors_.size()),
                         static_cast<off_t>(position_));
    } while (count < 0 && errno == EINTR);
    if (count < 0)
      return std::unexpected{make_error(errno)};
    return static_cast<std::size_t>(count);
  }
};

/**  @brief 每次分散聚集系统调用使用一个文件租约，普通模式下全程占用共享游标。 */
template <bool Writing>
inline Task<Expected<std::size_t>> vectored_file_impl(std::shared_ptr<FileState> state,
                                                      Expected<std::vector<iovec>> vectors,
                                                      std::optional<std::uint64_t> offset) {
  if (!vectors)
    co_return std::unexpected{vectors.error()};
  auto lease = FileLease::acquire(state, Writing);
  if (!lease)
    co_return std::unexpected{lease.error()};
  if (vectors->empty())
    co_return std::size_t{0};
  if (offset && !valid_offset(*offset))
    co_return std::unexpected{make_error(EOVERFLOW)};
  if (offset && Writing && state->append_)
    co_return std::unexpected{make_error(EINVAL)};
  if (offset)
    co_return file_byte_count(co_await execute_file_request(
        state->context_, vectored_file_operation<Writing>{state, std::move(*vectors), *offset}));
  try {
    auto guard = co_await state->cursor_->lane_.scoped_lock();
    auto count = file_byte_count(co_await execute_file_request(
        state->context_,
        vectored_file_operation<Writing>{state, std::move(*vectors), state->cursor_->position_}));
    state->cursor_->position_ += count ? *count : count.error().progress();
    co_return count;
  } catch (const OperationCancelled&) {
    co_return std::unexpected{make_error(ECANCELED)};
  }
}

/** @brief 在构造等待帧前选择读写方向，具体操作只保存该方向参数。 */
inline Task<Expected<std::size_t>> vectored_file(std::shared_ptr<FileState> state,
                                                 Expected<std::vector<iovec>> vectors,
                                                 std::optional<std::uint64_t> offset,
                                                 bool write) {
  return write ? vectored_file_impl<true>(std::move(state), std::move(vectors), offset)
               : vectored_file_impl<false>(std::move(state), std::move(vectors), offset);
}
}  // namespace faio::fs::detail
