/**
 * @file faio/detail/io/protocol/backend.hpp
 * @brief 后端封装与提交协议。
 */
#pragma once
#include <cstddef>
#include <cstdint>

namespace faio::io::detail {
struct request_base_t;
class ResourceState;
/**  @brief 原生注册值不截断 HANDLE/SOCKET；只有 POSIX adapter 转为 int。 */
enum class NativeHandleKind : std::uint8_t {
  POSIX_DESCRIPTOR,
  WINDOWS_HANDLE,
  WINDOWS_SOCKET,
  WINDOWS_PIPE
};

/** @brief 原生请求的登记凭证。 */
struct native_registration_t {
 public:
  std::uintptr_t value_{}; /**< 保存完整原生值；不得把 HANDLE 或 Win64 SOCKET 缩窄为 int。 */
  NativeHandleKind kind_{NativeHandleKind::POSIX_DESCRIPTOR}; /**< 拒绝平台种类不匹配的注册。 */
};

/**  @brief 全部后端共用的接受协议；would_queue 尚未保存内核引用。 */
enum class BackendSubmitStatus : std::uint8_t { ACCEPTED, WOULD_QUEUE, REJECTED };

/** @brief 原生后端的请求提交结果。 */
struct backend_submit_result_t {
 public:
  BackendSubmitStatus status_{
      BackendSubmitStatus::REJECTED}; /**< 后端提交结果：已接受、暂满或明确拒绝。 */
  int error_{};                       /**< 正 errno；仅 rejected 使用。 */
};

/**  @brief 原生完成、取消确认和缓冲区释放是不同事件，不能合并为一次协程恢复。 */
enum class BackendEventKind : std::uint8_t { READINESS, RESULT, CANCEL_ACK, BUFFER_RELEASE };

/**
 *  @details poll 只完整填写返回 count 内的记录；默认构造输出槽不清零。
 *          消费者不得读取 count 外的记录；需要空事件时显式使用
 * backend_event{}。
 */
struct backend_event_t {
 public:
  BackendEventKind kind_; /**< 本事件的种类标签。 */
  std::uint64_t key_;     /**< readiness 为资源代际，其余为操作代际；零为控制通道。 */
  std::int64_t result_;   /**< 结果为字节数/原生结果，失败为负错误码，ACK 不携带业务完成。 */
  std::uint32_t flags_;   /**< 中立 readiness 位或原生完成通知标记。 */
};

/** @brief 请求描述符引用帧内具体参数或独立控制节点，最终内核引用解除前保持地址稳定。 */
struct backend_operation_t {
 public:
  std::uint64_t token_{}; /**< 完整 slot/generation，控制 CQE 不可借用 token 高位做 tag。 */
  request_base_t*
      request_{}; /**< 指向具体操作持有的 typed 参数；accepted 后直到最后一个事件到达前，不得移动或销毁。 */
  std::uint64_t* native_key_{};     /**< 原生提交与取消必须提供有效登记槽；就绪后端不使用。 */
  const ResourceState* resource_{}; /**< 仅提交调用内读取的资源元数据，不授予跨调用借用。 */
};

/** @brief 原生后端的提交批处理结果。 */
struct backend_flush_result_t {
 public:
  std::size_t submitted_{}; /**< 本轮真正交给内核的 SQE 数，允许 partial flush。 */
  bool pending_{};          /**< SQ 或取消控制队列仍有待提交责任，驱动器必须继续推进。 */
  int error_{};             /**< 正错误码，永久失败不能被忽略；可恢复背压由后端保留并重试。 */
};

/**  @brief 可验证的后端工作量快照；原生 CQE 与取消确认分别计数。 */
struct backend_statistics_t {
 public:
  std::uint64_t native_submitted_{}, native_completed_{}, cancel_ack_{},
      buffer_notifications_{};     /**< 收到的零拷贝负载释放通知数量。 */
  std::uint64_t native_flushed_{}; /**< io_uring_submit 实际接受的 SQE 总数，包含控制取消。 */
};

}  // namespace faio::io::detail
