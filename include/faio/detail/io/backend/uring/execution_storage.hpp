/**
 * @file faio/detail/io/backend/uring/execution_storage.hpp
 * @brief 原生结果、缓冲区释放和取消确认的独立责任。
 */
#pragma once
#include <cstdint>

namespace faio::io::detail {
/** @brief 同一原生操作只交付一个结果和至多一个最终缓冲区释放。 */
enum class UringCompletionEvent : std::uint8_t { NONE, RESULT, BUFFER_RELEASE };

/**
 * @brief 真实 CQ 消费与取消提交共用的原生责任状态机。
 * @details 后端锁串行调用这些转换。QUEUED 责任必须先从有界 pending 链摘除，
 * 才能在原操作已经结束时撤销；SUBMITTED 责任必须等独立 ACK。
 */
class UringCompletionState {
 public:
  bool request_cancel() noexcept {
    if (payload_released() || cancellation_ != Cancellation::NONE)
      return false;
    cancellation_ = Cancellation::QUEUED;
    return true;
  }

  bool cancel_submitted() noexcept {
    if (payload_released() || cancellation_ != Cancellation::QUEUED)
      return false;
    cancellation_ = Cancellation::SUBMITTED;
    return true;
  }

  bool cancel_not_submitted() noexcept {
    if (!payload_released() || cancellation_ != Cancellation::QUEUED)
      return false;
    cancellation_ = Cancellation::NONE;
    return true;
  }

  bool acknowledge_cancel() noexcept {
    if (cancellation_ != Cancellation::SUBMITTED)
      return false;
    cancellation_ = Cancellation::ACKNOWLEDGED;
    return true;
  }

  UringCompletionEvent receive_result(bool more) noexcept {
    if (result_ != Result::WAITING)
      return UringCompletionEvent::NONE;
    result_ = more ? Result::BORROWED_BUFFER : Result::RELEASED;
    return UringCompletionEvent::RESULT;
  }

  UringCompletionEvent receive_notification() noexcept {
    if (result_ != Result::BORROWED_BUFFER)
      return UringCompletionEvent::NONE;
    result_ = Result::RELEASED;
    return UringCompletionEvent::BUFFER_RELEASE;
  }

  bool payload_released() const noexcept { return result_ == Result::RELEASED; }

  bool can_retire() const noexcept {
    return payload_released()
           && (cancellation_ == Cancellation::NONE || cancellation_ == Cancellation::ACKNOWLEDGED);
  }

 private:
  enum class Result : std::uint8_t { WAITING, BORROWED_BUFFER, RELEASED };
  enum class Cancellation : std::uint8_t { NONE, QUEUED, SUBMITTED, ACKNOWLEDGED };
  Result result_{Result::WAITING};
  Cancellation cancellation_{Cancellation::NONE};
};
}  // namespace faio::io::detail

#if defined(__linux__) && defined(FAIO_HAS_IO_URING) && FAIO_HAS_IO_URING
#include <linux/openat2.h>
#include <linux/time_types.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <vector>

namespace faio::io::detail {
/** @brief 只在 openat2 在途期间建立稳定的扩展参数。 */
struct uring_open_execution_t {
  open_how how_{};
};

/** @brief recvfrom/sendto 的消息头与单个 iovec 只在原生操作在途时存在。 */
struct uring_datagram_execution_t {
  msghdr message_{};
  iovec vector_{};
};

/** @brief recvmsg 的可变输出头和描述符副本不进入跨后端请求参数。 */
struct uring_recvmsg_execution_t {
  msghdr message_{};
  std::vector<iovec> vectors_;
};

/** @brief 唯一控制 TIMEOUT 的参数与额度持续到原结果及取消确认排空。 */
struct uring_timer_execution_t {
  __kernel_timespec timeout_{};
  std::uint64_t key_{};
  bool active_{};
};
}  // namespace faio::io::detail
#endif
