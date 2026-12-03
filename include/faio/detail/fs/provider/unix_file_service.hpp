/**
 * @file faio/detail/fs/provider/unix_file_service.hpp
 * @brief POSIX 文件创建和属性查询的执行与结果归属。
 */
#pragma once
#include "faio/detail/fs/provider/file_service.hpp"
#include "faio/detail/fs/metadata.hpp"
#include "faio/detail/io/core/services.hpp"
#if defined(__linux__)
#include "faio/detail/fs/platform/linux/native_metadata.hpp"
#endif
#include <fcntl.h>
#include <sys/stat.h>
#include <string>
#include <utility>

namespace faio::fs::detail {
/** @brief 仅在选中的原生分支转换路径，不为回退分支复制字符串。 */
template <class Filename>
std::string native_filename(Filename&& filename) {
  if constexpr (requires { filename.native(); })
    return filename.native();
  else
    return std::forward<Filename>(filename);
}

/** @brief 两种执行器共用同一份打开参数，创建前保留关闭责任。 */
template <class State, class Filename>
class OpenDescriptorOperation {
 public:
  std::shared_ptr<State> state_;
  int parent_;
  Filename filename_;
  int flags_;
  mode_t mode_;

  auto native_parameters() && {
    io::detail::TypedRequest<io::detail::OperationKind::OPEN> request;
    request.fd_ = parent_;
    request.path_ = native_filename(std::move(filename_));
    request.flags_ = flags_;
    request.argument_ = static_cast<int>(mode_);
    return request;
  }

  Expected<std::int64_t> operator()() {
    state_->close_record_ = io::detail::reserve_file_close(
        state_->context_, io::detail::NativeHandleKind::POSIX_DESCRIPTOR);
    int descriptor;
    do {
      descriptor = ::openat(parent_, filename_.c_str(), flags_, mode_);
    } while (descriptor < 0 && errno == EINTR);
    if (descriptor < 0)
      return std::unexpected{make_error(errno)};
    state_->descriptor_ = descriptor;
    return descriptor;
  }
};

template <class State, class Filename>
auto open_file_descriptor(io::IoContext context,
                          std::shared_ptr<State> state,
                          int parent,
                          Filename filename,
                          int flags,
                          mode_t mode) {
  using Operation = OpenDescriptorOperation<State, Filename>;
  using Request = io::detail::TypedRequest<io::detail::OperationKind::OPEN>;
  return FileProviderService<Operation, Request>{
      std::move(context),
      [](Operation& operation) { return std::move(operation).native_parameters(); },
      Operation{std::move(state), parent, std::move(filename), flags, mode}};
}

/** @brief 属性回退只在独立文件 lane 中执行，fd 由调用方 lease 固定。 */
template <class Filename>
class MetadataOperation {
 public:
  int descriptor_;
  Filename filename_;
  bool follow_;
  bool descriptor_only_;

  Expected<FileMetadata> operator()() const noexcept {
    struct stat attributes{};
    const int result =
        descriptor_only_
            ? ::fstat(descriptor_, &attributes)
            : ::fstatat(
                  descriptor_, filename_.c_str(), &attributes, follow_ ? 0 : AT_SYMLINK_NOFOLLOW);
    if (result)
      return std::unexpected{make_error(errno)};
    return FileMetadata{attributes};
  }
};

/** @brief 属性服务拥有选中的稳定输出或回退任务，原生错误不触发二次查询。 */
template <class Filename>
class FileMetadataService {
#if defined(__linux__) && defined(FAIO_HAS_IO_URING) && FAIO_HAS_IO_URING
  using NativeType = NativeMetadataAwaiter;
#else
  using NativeType = std::monostate;
#endif
  using FallbackType = blocking::CallAwaiter<MetadataOperation<Filename>>;

 public:
  FileMetadataService(io::IoContext context,
                      int descriptor,
                      Filename filename,
                      bool follow,
                      bool descriptor_only = false) {
#if defined(__linux__) && defined(FAIO_HAS_IO_URING) && FAIO_HAS_IO_URING
    if (io::supports_native(context, io::detail::OperationKind::STATX)) {
      operation_.template emplace<1>(std::move(context),
                                     descriptor,
                                     native_filename(std::move(filename)),
                                     descriptor_only ? AT_EMPTY_PATH
                                     : follow        ? 0
                                                     : AT_SYMLINK_NOFOLLOW);
      return;
    }
#endif
    auto service = context.blocking();
    operation_.template emplace<2>(
        std::move(context),
        MetadataOperation<Filename>{descriptor, std::move(filename), follow, descriptor_only},
        std::move(service),
        true);
  }

  FileMetadataService(const FileMetadataService&) = delete;
  FileMetadataService(FileMetadataService&&) = default;

  bool await_ready() const noexcept { return false; }

  template <class Promise>
  bool await_suspend(std::coroutine_handle<Promise> continuation) {
    return std::visit(
        [continuation](auto& operation) -> bool {
          if constexpr (std::same_as<std::remove_cvref_t<decltype(operation)>, std::monostate>)
            return false;
          else
            return operation.await_suspend(continuation);
        },
        operation_);
  }

  Expected<FileMetadata> await_resume() {
    return std::visit(
        [](auto& operation) -> Expected<FileMetadata> {
          if constexpr (std::same_as<std::remove_cvref_t<decltype(operation)>, std::monostate>)
            return std::unexpected{make_error(EINVAL)};
          else
            return operation.await_resume();
        },
        operation_);
  }

  io::detail::StartDisposition start_disposition() const noexcept {
    return std::visit(
        [](const auto& operation) {
          if constexpr (std::same_as<std::remove_cvref_t<decltype(operation)>, std::monostate>)
            return io::detail::StartDisposition::NOT_STARTED;
          else
            return operation.start_disposition();
        },
        operation_);
  }

 private:
  std::variant<std::monostate, NativeType, FallbackType> operation_;
};
}  // namespace faio::fs::detail
