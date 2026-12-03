/**
 * @file faio/detail/io/core/submission.hpp
 * @brief 具体等待器拥有的提交策略，不属于系统调用参数。
 */
#pragma once
#include "faio/detail/io/protocol/request.hpp"
#include <chrono>
#include <optional>

namespace faio::io::detail {
/** @brief 异构执行边界只查询策略，不在公共节点保存业务开关。 */
class OperationSubmission {
 public:
  virtual ~OperationSubmission() = default;

  virtual const std::optional<std::chrono::steady_clock::time_point>& deadline() const noexcept {
    static const std::optional<std::chrono::steady_clock::time_point> absent;
    return absent;
  }

  virtual void* reservation() const noexcept { return nullptr; }

  virtual bool establishes_reservation() const noexcept { return false; }

  virtual void consume_reservation() noexcept {}

  virtual bool empty_success() const noexcept { return false; }

  virtual bool uncancellable() const noexcept { return false; }

  virtual void make_uncancellable() noexcept {}

  virtual bool bypass_resource_registration() const noexcept { return false; }

  virtual int cancellation_reason() const noexcept { return 0; }

  virtual void record_cancellation(int) noexcept {}

  virtual void reset_cancellation() noexcept {}
};

/** @brief 业务操作的首个取消原因，只由操作 gate 串行写入。 */
struct cancel_record_t {
  int reason_{};
};

/** @brief 仅消费数据方向的业务操作保存组合方向租约。 */
template <bool Enabled>
class DirectionSubmission {
 public:
  void* reservation_value() const noexcept { return nullptr; }

  bool establishes_value() const noexcept { return false; }

  void reserve_direction(void*, bool) noexcept {}

  void consume_direction() noexcept {}
};

template <>
class DirectionSubmission<true> {
 public:
  void* reservation_value() const noexcept { return reservation_; }

  bool establishes_value() const noexcept { return establishes_; }

  void reserve_direction(void* owner, bool establish) noexcept {
    reservation_ = owner;
    establishes_ = establish;
  }

  void consume_direction() noexcept { establishes_ = false; }

 private:
  void* reservation_{};
  bool establishes_{};
};

/** @brief 空流成功只在具有流负载的操作中保存。 */
template <bool Enabled>
class EmptySubmission {
 public:
  bool empty_value() const noexcept { return false; }

  void allow_empty(bool) noexcept {}
};

template <>
class EmptySubmission<true> {
 public:
  bool empty_value() const noexcept { return enabled_; }

  void allow_empty(bool enabled) noexcept { enabled_ = enabled; }

 private:
  bool enabled_{};
};

/** @brief 调用方 close 等待在物理关闭责任交接后不再取消。 */
template <bool Enabled>
class CloseWaitSubmission {
 public:
  bool close_committed() const noexcept { return false; }

  void commit_close() noexcept {}
};

template <>
class CloseWaitSubmission<true> {
 public:
  bool close_committed() const noexcept { return committed_; }

  void commit_close() noexcept { committed_ = true; }

 private:
  bool committed_{};
};

template <OperationKind Kind>
inline constexpr bool has_direction_submission =
    Kind == OperationKind::RECV || Kind == OperationKind::SEND || Kind == OperationKind::RECVFROM
    || Kind == OperationKind::SENDTO || Kind == OperationKind::RECVMSG
    || Kind == OperationKind::SENDMSG || Kind == OperationKind::SEND_ZC
    || Kind == OperationKind::SENDMSG_ZC || Kind == OperationKind::CONNECT
    || Kind == OperationKind::ACCEPT || Kind == OperationKind::ACCEPT_NOWAIT
    || Kind == OperationKind::READ || Kind == OperationKind::WRITE || Kind == OperationKind::READV
    || Kind == OperationKind::WRITEV;

template <OperationKind Kind>
inline constexpr bool has_empty_submission =
    Kind == OperationKind::RECV || Kind == OperationKind::SEND || Kind == OperationKind::RECVMSG
    || Kind == OperationKind::SENDMSG || Kind == OperationKind::SEND_ZC
    || Kind == OperationKind::SENDMSG_ZC || Kind == OperationKind::READ
    || Kind == OperationKind::WRITE || Kind == OperationKind::READV
    || Kind == OperationKind::WRITEV;

/** @brief 具名业务等待器保留 deadline；其它策略按操作类别省去存储。 */
template <OperationKind Kind>
class BusinessSubmission : public OperationSubmission,
                           public DirectionSubmission<has_direction_submission<Kind>>,
                           public EmptySubmission<has_empty_submission<Kind>>,
                           public CloseWaitSubmission<Kind == OperationKind::CLOSE> {
 public:
  const std::optional<std::chrono::steady_clock::time_point>& deadline() const noexcept override {
    return deadline_;
  }

  void set_deadline(std::chrono::steady_clock::time_point value) noexcept { deadline_ = value; }

  void* reservation() const noexcept override { return this->reservation_value(); }

  bool establishes_reservation() const noexcept override { return this->establishes_value(); }

  void consume_reservation() noexcept override { this->consume_direction(); }

  bool empty_success() const noexcept override { return this->empty_value(); }

  bool uncancellable() const noexcept override { return this->close_committed(); }

  void make_uncancellable() noexcept override { this->commit_close(); }

  int cancellation_reason() const noexcept override { return cancellation_.reason_; }

  void record_cancellation(int reason) noexcept override {
    if (!cancellation_.reason_)
      cancellation_.reason_ = reason;
  }

  void reset_cancellation() noexcept override { cancellation_.reason_ = 0; }

 private:
  std::optional<std::chrono::steady_clock::time_point> deadline_;
  cancel_record_t cancellation_;
};

/** @brief File 的外层活跃 lease 固定句柄，原生桥无需再登记资源。 */
template <OperationKind Kind>
class FileSubmission : public BusinessSubmission<Kind> {
 public:
  bool bypass_resource_registration() const noexcept override { return true; }

  bool uncancellable() const noexcept override { return !cancellable_; }

  void make_uncancellable() noexcept override { cancellable_ = false; }

  void set_cancellable(bool value) noexcept { cancellable_ = value; }

 private:
  bool cancellable_{true};
};

/** @brief 物理关闭没有 deadline、方向、空流或取消订阅存储。 */
class CloseSubmission final : public OperationSubmission {
 public:
  bool uncancellable() const noexcept override { return true; }

  bool bypass_resource_registration() const noexcept override { return true; }
};

inline OperationSubmission& close_submission() noexcept {
  static CloseSubmission submission;
  return submission;
}
}  // namespace faio::io::detail
