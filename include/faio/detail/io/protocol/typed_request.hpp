/**
 * @file faio/detail/io/protocol/typed_request.hpp
 * @brief 按系统操作保存参数，并在后端边界恢复具体类型。
 */
#pragma once
#include "faio/detail/io/protocol/request.hpp"
#include <cassert>
#include <type_traits>
#include <string>
#include <vector>
#include <utility>

namespace faio::io::detail {
/** @brief 某一系统操作独有的输入和原生描述存储。 */
template <OperationKind Kind>
struct request_arguments_t;

template <>
struct request_arguments_t<OperationKind::RECV> {
  void* buffer_{};
  std::size_t length_{};
  int flags_{};
};

template <>
struct request_arguments_t<OperationKind::SEND> {
  const void* const_buffer_{};
  std::size_t length_{};
  int flags_{};
};

template <>
struct request_arguments_t<OperationKind::SEND_ZC> {
  const void* const_buffer_{};
  std::size_t length_{};
  int flags_{}, argument_{};
};

template <>
struct request_arguments_t<OperationKind::RECVFROM> {
  void* buffer_{};
  std::size_t length_{};
  int flags_{};
  sockaddr* output_address_{};
  socklen_t* output_address_length_{};
};

template <>
struct request_arguments_t<OperationKind::SENDTO> {
  const void* const_buffer_{};
  std::size_t length_{};
  int flags_{};
  sockaddr_storage address_{};
  socklen_t address_length_{};
};

template <>
struct request_arguments_t<OperationKind::RECVMSG> {
  msghdr* output_message_{};
  int flags_{};
};

template <>
struct request_arguments_t<OperationKind::SENDMSG> {
  msghdr message_{};
  std::vector<iovec> vectors_;
  int flags_{};
};

template <>
struct request_arguments_t<OperationKind::SENDMSG_ZC> {
  msghdr message_{};
  std::vector<iovec> vectors_;
  int flags_{};
};

template <>
struct request_arguments_t<OperationKind::CONNECT> {
  sockaddr_storage address_{};
  socklen_t address_length_{};
};

template <>
struct request_arguments_t<OperationKind::ACCEPT> {
  sockaddr* output_address_{};
  socklen_t* output_address_length_{};
  int flags_{};
  bool no_wait_{};
};

template <>
struct request_arguments_t<OperationKind::ACCEPT_NOWAIT> {
  sockaddr* output_address_{};
  socklen_t* output_address_length_{};
  int flags_{};
};

template <>
struct request_arguments_t<OperationKind::READ> {
  void* buffer_{};
  std::size_t length_{};
  std::uint64_t offset_{UINT64_MAX};
#if defined(_WIN32)
  bool windows_implicit_cursor_{};
#endif
};

template <>
struct request_arguments_t<OperationKind::WRITE> {
  const void* const_buffer_{};
  std::size_t length_{};
  std::uint64_t offset_{UINT64_MAX};
#if defined(_WIN32)
  bool windows_implicit_cursor_{};
#endif
};

template <>
struct request_arguments_t<OperationKind::READV> {
  std::vector<iovec> vectors_;
  std::uint64_t offset_{UINT64_MAX};
  int flags_{};
#if defined(_WIN32)
  bool windows_implicit_cursor_{};
#endif
};

template <>
struct request_arguments_t<OperationKind::WRITEV> {
  std::vector<iovec> vectors_;
  std::uint64_t offset_{UINT64_MAX};
  int flags_{};
#if defined(_WIN32)
  bool windows_implicit_cursor_{};
#endif
};

template <>
struct request_arguments_t<OperationKind::OPEN> {
  std::string path_;
  int flags_{}, argument_{};
};

template <>
struct request_arguments_t<OperationKind::OPEN2> {
  std::string path_;
  std::uint64_t extension_flags_{}, extension_mode_{}, extension_resolve_{};
};

template <>
struct request_arguments_t<OperationKind::FSYNC> {
  int flags_{};
};

template <>
struct request_arguments_t<OperationKind::CLOSE> {};

template <>
struct request_arguments_t<OperationKind::SHUTDOWN> {
  int argument_{};
};

template <>
struct request_arguments_t<OperationKind::SOCKET> {
  int argument_{}, argument2_{}, argument3_{}, flags_{};
};

template <>
struct request_arguments_t<OperationKind::READY> {
  int argument_{};
};

template <>
struct request_arguments_t<OperationKind::CANCEL> {
  int flags_{};
};

template <>
struct request_arguments_t<OperationKind::GETSOCKOPT> {
  void* buffer_{};
  std::size_t length_{};
  int argument_{}, argument2_{};
};

template <>
struct request_arguments_t<OperationKind::SETSOCKOPT> {
  const void* const_buffer_{};
  std::size_t length_{};
  int argument_{}, argument2_{};
};

template <>
struct request_arguments_t<OperationKind::SOCKET_INQ> {
  void* buffer_{};
  std::size_t length_{};
};

template <>
struct request_arguments_t<OperationKind::SOCKET_OUTQ> {
  void* buffer_{};
  std::size_t length_{};
};

template <>
struct request_arguments_t<OperationKind::STATX> {
  std::string path_;
  void* buffer_{};
  int flags_{}, argument_{};
};

template <>
struct request_arguments_t<OperationKind::MKDIRAT> {
  std::string path_;
  int argument_{};
};

template <>
struct request_arguments_t<OperationKind::UNLINKAT> {
  std::string path_;
  int flags_{};
};

template <>
struct request_arguments_t<OperationKind::RENAMEAT> {
  std::string path_, path2_;
  int argument2_{}, flags_{};
};

template <>
struct request_arguments_t<OperationKind::LINKAT> {
  std::string path_, path2_;
  int argument2_{}, flags_{};
};

template <>
struct request_arguments_t<OperationKind::SYMLINKAT> {
  std::string path_, path2_;
};

template <>
struct request_arguments_t<OperationKind::FTRUNCATE> {
  std::uint64_t offset_{};
};

template <>
struct request_arguments_t<OperationKind::UNSUPPORTED> {};

/** @brief 具有固定操作类别的参数对象，只有该操作需要的数据成员。 */
template <OperationKind Kind>
class TypedRequest : public request_base_t, public request_arguments_t<Kind> {
 public:
  static constexpr OperationKind kind = Kind;

  TypedRequest() noexcept { request_base_t::kind_ = Kind; }
};

/** @brief 在已校验的后端分派边界恢复具体请求。 */
template <OperationKind Kind>
TypedRequest<Kind>& request_cast(request_base_t& request) noexcept {
  assert(request.kind_ == Kind);
  return static_cast<TypedRequest<Kind>&>(request);
}

/** @brief 在已校验的后端分派边界恢复只读请求。 */
template <OperationKind Kind>
const TypedRequest<Kind>& request_cast(const request_base_t& request) noexcept {
  assert(request.kind_ == Kind);
  return static_cast<const TypedRequest<Kind>&>(request);
}

/** @brief 判断参数对象是否具有固定操作类别。 */
template <class T>
struct is_typed_request_t : std::false_type {};

template <OperationKind Kind>
struct is_typed_request_t<TypedRequest<Kind>> : std::true_type {};
template <class T>
inline constexpr bool is_typed_request_v = is_typed_request_t<T>::value;

}  // namespace faio::io::detail
