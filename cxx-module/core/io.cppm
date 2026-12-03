module;

#include <faio/io/native.hpp>
#include <faio/io/stream.hpp>
#include <faio/detail/io.hpp>
#include <faio/detail/io/engine.hpp>

#if defined(_WIN32)
#include <faio/detail/io/platform/windows/operation_overloads.hpp>
#endif

export module faio.io;
export import faio.coroutine;

export namespace faio::io {
using ::faio::io::BufReader;
using ::faio::io::BufStream;
using ::faio::io::BufWriter;
using ::faio::io::ChainedReader;
using ::faio::io::DuplexStream;
using ::faio::io::EmptyReader;
using ::faio::io::Interest;
using ::faio::io::LineReader;
using ::faio::io::MemoryStream;
using ::faio::io::operation_options_t;
using ::faio::io::ReadHalf;
using ::faio::io::Readiness;
using ::faio::io::RepeatReader;
using ::faio::io::ShutdownBehavior;
using ::faio::io::SinkWriter;
using ::faio::io::DelimiterReader;
using ::faio::io::LimitedReader;
using ::faio::io::WriteHalf;
using ::faio::io::accept;
using ::faio::io::async_buf_reader;
using ::faio::io::async_reader;
using ::faio::io::async_seeker;
using ::faio::io::async_writer;
using ::faio::io::AwaitableResultT;
using ::faio::io::BasicIoDriverRef;
using ::faio::io::borrowed_async_reader;
using ::faio::io::borrowed_async_writer;
using ::faio::io::BorrowedBuffer;
using ::faio::io::BorrowedConstBuffer;
using ::faio::io::CancelReason;
using ::faio::io::cancel;
using ::faio::io::chain;
using ::faio::io::close;
using ::faio::io::connect;
using ::faio::io::copy;
using ::faio::io::copy_bidirectional;
using ::faio::io::current_context;
using ::faio::io::drive_budget_t;
using ::faio::io::drive_result_t;
using ::faio::io::duplex;
using ::faio::io::empty;
using ::faio::io::engine_config_t;
using ::faio::io::fsync;
using ::faio::io::getsockopt;
using ::faio::io::io_awaitable_of;
using ::faio::io::IoBuffer;
using ::faio::io::io_capabilities_t;
using ::faio::io::IoContext;
using ::faio::io::IoDriverApi;
using ::faio::io::IoDriverRef;
using ::faio::io::IoEngine;
using ::faio::io::io_transfer_t;
using ::faio::io::lines;
using ::faio::io::native_file_op;
using ::faio::io::open;
using ::faio::io::openat;
using ::faio::io::operation_token_t;
using ::faio::io::operator|;
using ::faio::io::read;
using ::faio::io::readv;
using ::faio::io::ReadBuf;
using ::faio::io::read_exact;
using ::faio::io::read_line;
using ::faio::io::read_to_end;
using ::faio::io::read_to_string;
using ::faio::io::read_until;
using ::faio::io::ready;
using ::faio::io::recv;
using ::faio::io::recvfrom;
using ::faio::io::recvmsg;
using ::faio::io::repeat;
using ::faio::io::send;
using ::faio::io::sendto;
using ::faio::io::send_zc;
using ::faio::io::sendmsg;
using ::faio::io::sendmsg_zc;
using ::faio::io::SharedConstBuffer;
using ::faio::io::setsockopt;
using ::faio::io::shutdown;
using ::faio::io::ShutdownPolicy;
using ::faio::io::sink;
using ::faio::io::socket;
using ::faio::io::split;
using ::faio::io::split_by_delimiter;
using ::faio::io::supports_native;
using ::faio::io::take;
using ::faio::io::write;
using ::faio::io::writev;
using ::faio::io::write_all;
using ::faio::io::write_all_buf;
}  // namespace faio::io

#if defined(__linux__)
export namespace faio::io {
using ::faio::io::open2;
using ::faio::io::openat2;
}  // namespace faio::io
#endif

#if !defined(_WIN32)
export namespace faio::io::unix {
using ::faio::io::unix::AsyncFd;
using ::faio::io::unix::AsyncFdReadyGuard;
using ::faio::io::unix::OwnedFd;
using ::faio::io::unix::native_fd_owner;
}  // namespace faio::io::unix
#endif

#if defined(_WIN32)
export namespace faio::io::windows {
using ::faio::io::windows::append_only_handle;
using ::faio::io::windows::as_socket;
using ::faio::io::windows::encode_windows_error;
using ::faio::io::windows::encode_winsock_error;
using ::faio::io::windows::FileHandle;
using ::faio::io::windows::file_transfer;
using ::faio::io::windows::format_windows_error;
using ::faio::io::windows::implicit_cursor_mutex;
using ::faio::io::windows::initialize_winsock;
using ::faio::io::windows::invalid_file_handle;
using ::faio::io::windows::invalid_socket_handle;
using ::faio::io::windows::make_io_error;
using ::faio::io::windows::make_windows_error;
using ::faio::io::windows::make_winsock_error;
using ::faio::io::windows::native_error_mask;
using ::faio::io::windows::open_file;
using ::faio::io::windows::OwnedFileHandle;
using ::faio::io::windows::OwnedSocketHandle;
using ::faio::io::windows::prepare_socket;
using ::faio::io::windows::query_file_position;
using ::faio::io::windows::recv_message;
using ::faio::io::windows::scalar_file;
using ::faio::io::windows::send_message;
using ::faio::io::windows::socket_extension;
using ::faio::io::windows::socket_failure;
using ::faio::io::windows::SocketHandle;
using ::faio::io::windows::SocketVectors;
using ::faio::io::windows::update_file_position;
using ::faio::io::windows::vectored_file;
using ::faio::io::windows::win32_error_tag;
using ::faio::io::windows::winsock_errno;
using ::faio::io::windows::winsock_error_tag;
}  // namespace faio::io::windows
#endif
