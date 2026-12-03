/**
 * @file faio/detail/io/backend/uring/backend.hpp
 * @brief io_uring 原生异步后端：后端封装与提交协议。
 */
#pragma once
#if defined(__linux__) && defined(FAIO_HAS_IO_URING) && FAIO_HAS_IO_URING
#include "faio/detail/io/protocol/backend.hpp"
#include "faio/detail/io/backend/uring/execution_storage.hpp"
#include "faio/detail/io/platform/linux/backend_selection.hpp"
#include "faio/detail/io/core/resource_state.hpp"
#include "faio/detail/io/protocol/typed_request.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <vector>
#include <liburing.h>
#include <limits>
#include <linux/openat2.h>
#include <linux/stat.h>
#include <memory_resource>
#include <mutex>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <system_error>
#include <unistd.h>
#include <unordered_map>

namespace faio::io::detail {
/**
 * @brief Linux 原生异步后端；SQ/CQ、取消确认与零拷贝释放共用稳定的代际协议。
 * @details UserData 是不复用的整数完成键，用于查找后端持有的记录，不保存协程地址。
 * 接受请求后即持有内核引用，最终 CQE/NOTIF 到达后才释放请求与缓冲区租约。
 * 跨线程 submit/cancel 通过短锁串行化；等待使用 ring fd 的原生 GETEVENTS，
 * eventfd 仅对应一个用于控制唤醒的 POLL_ADD SQE，等待时不持有锁。
 */
class UringBackend {
 public:
  static constexpr bool native_proactor = true; /**< 是否直接提交并接收原生异步操作完成。 */
  static constexpr bool poll_flushes_submissions =
      true; /**< poll 首先提交 SQ/取消责任，无需域重复 flush。 */
  static constexpr const char* backend_name = "uring"; /**< 后端名称常量，用于能力报告与诊断。 */

  /**
   *  @brief 建立私有 ring、控制 eventfd 和只读能力缓存；不注册业务 fd 的
   * readiness。
   * @param capacity 请求的 SQ 容量，最终容量由内核和 CLAMP 约束。
   * @param use_extended_wait 是否使用探测到的 EXT_ARG；false 保留原生 TIMEOUT
   * 兼容路径。
   * @throws std::system_error
   * 任一原生控制资源初始化失败；构造阶段不接受业务请求。
   */
  explicit UringBackend(unsigned capacity = 256, bool use_extended_wait = true) {
    const auto preheated_entries = static_cast<std::size_t>(capacity) * 2 + 2;
    entries_.reserve(preheated_entries);
    for (std::size_t index = 1; index <= preheated_entries; ++index)
      entries_.try_emplace(index);
    entries_.clear();
    io_uring_params params{};
    params.flags = IORING_SETUP_CLAMP;
    const int result = ::io_uring_queue_init_params(capacity, &ring_, &params);
    if (result < 0)
      throw std::system_error(-result,
                              std::generic_category(),
                              "io_uring_queue_init: 原生后端初始化失败；使用 epoll 请重新构建 "
                              "FAIO_ENABLE_IO_URING=OFF");
    initialized_ = true;
    extended_wait_ = use_extended_wait && (params.features & IORING_FEAT_EXT_ARG);
    wake_fd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wake_fd_ < 0) {
      const int error = errno;
      ::io_uring_queue_exit(&ring_);
      initialized_ = false;
      throw std::system_error(error, std::generic_category(), "uring eventfd");
    }
    auto* probe = ::io_uring_get_probe_ring(&ring_);
    if (!probe) {
      ::close(wake_fd_);
      ::io_uring_queue_exit(&ring_);
      initialized_ = false;
      throw std::system_error(ENOMEM, std::generic_category(), "io_uring opcode probe");
    }
    for (unsigned i = 0; i < supported_.size(); ++i)
      supported_[i] = ::io_uring_opcode_supported(probe, static_cast<int>(i));
    ::io_uring_free_probe(probe);
    utsname info{};
    if (::uname(&info) == 0) {
      try {
        const auto version = parse_kernel_version(info.release);
        socket_commands_ = version.major_ > 6 || (version.major_ == 6 && version.minor_ >= 7);
        accept_nowait_ = version.major_ > 6 || (version.major_ == 6 && version.minor_ >= 10);
      } catch (const std::invalid_argument&) {
        socket_commands_ = false;
      }
    }
  }

  /** @brief 销毁 Linux io_uring 原生完成后端。 */
  ~UringBackend() {
    if (initialized_)
      ::io_uring_queue_exit(&ring_);
    if (wake_fd_ >= 0)
      ::close(wake_fd_);
  }

  /** @brief 禁止复制构造 Linux io_uring 原生完成后端。 */
  UringBackend(const UringBackend&) = delete;

  /** @brief 返回实际后端用于诊断的静态名称。 */
  const char* name() const noexcept { return backend_name; }

  /** @brief 原生普通 fd 请求直接进入 SQE，无需额外的长期 readiness 注册。 */
  int register_resource(native_registration_t handle, std::uint64_t) noexcept {
    return handle.kind_ == NativeHandleKind::POSIX_DESCRIPTOR && handle.value_ <= 0x7fffffffU
               ? 0
               : -EINVAL;
  }

  /** @brief 本后端未安装 fd readiness；原生操作的引用通过最终 CQE 独立排空。 */
  void unregister_resource(native_registration_t) noexcept {}

  /**
   * @brief 查询构造时固定的 opcode/flag 能力，不调用业务 syscall
   * 或启动服务线程。
   */
  bool supports(std::uint32_t kind) const noexcept {
    const auto operation = static_cast<OperationKind>(kind);
    if (operation == OperationKind::ACCEPT_NOWAIT && !accept_nowait_)
      return false;
    if ((operation == OperationKind::GETSOCKOPT || operation == OperationKind::SETSOCKOPT
         || operation == OperationKind::SOCKET_INQ || operation == OperationKind::SOCKET_OUTQ)
        && !socket_commands_)
      return false;

    const int opcode = opcode_for(static_cast<OperationKind>(kind));
    return opcode >= 0 && static_cast<unsigned>(opcode) < supported_.size() && supported_[opcode];
  }

  /** @brief 读取后端累计的提交、完成和控制事件统计。 */
  backend_statistics_t statistics() const noexcept {
    std::lock_guard lock(mutex_);
    return statistics_;
  }

  /** @brief 永久驱动故障独立于本轮真实完成数量，首因在后端寿命内保持不变。 */
  int failure_error() const noexcept {
    std::lock_guard lock(mutex_);
    return failure_error_;
  }

  /** @brief 在提交前预热原操作与取消回执节点，关闭请求同样遵守登记容量。 */
  void configure_operation_limit(std::size_t limit) {
    std::lock_guard lock(mutex_);
    if (!entries_.empty() || !cancellation_controls_.empty() || !pending_cancels_.empty() || !limit
        || limit == SIZE_MAX)
      throw std::invalid_argument("原生取消额度必须在首次提交前配置");
    entries_.reserve(limit + 1);
    for (std::size_t index = 1; index <= limit + 1; ++index)
      entries_.try_emplace(index);
    entries_.clear();
    pending_cancels_.reset_capacity(limit + 1);
    cancellation_controls_.reserve(limit + 1);
    for (std::size_t index = 1; index <= limit + 1; ++index)
      cancellation_controls_.try_emplace(index);
    cancellation_controls_.clear();
    credit_limit_ = limit;
  }

  /** @brief 接纳前预留取消额度，SQ 暂满时不取得原生引用。
   * @pre request 和 native_key 均指向有效的操作存储。
   */
  backend_submit_result_t try_submit(backend_operation_t operation) noexcept {
    std::lock_guard lock(mutex_);
    auto& request = *operation.request_;
    if (failure_error_ && request.kind_ != OperationKind::CLOSE)
      return {BackendSubmitStatus::REJECTED, failure_error_};
    if (!supports(static_cast<std::uint32_t>(request.kind_)))
      return {BackendSubmitStatus::REJECTED, EOPNOTSUPP};
    if (!pending_cancels_.empty())
      issue_cancels();

    if (credits_used_ >= credit_limit_)
      return {BackendSubmitStatus::WOULD_QUEUE, 0};
    auto* sqe = ::io_uring_get_sqe(&ring_);
    if (!sqe)
      return {BackendSubmitStatus::WOULD_QUEUE, 0};
    const auto key = ++next_key_;
    if (!key || key >= wake_key)
      std::terminate();
    try {
      auto [it, inserted] = entries_.try_emplace(key);
      auto& entry = it->second;
      entry.token_ = operation.token_;
      entry.request_ = &request;
      entry.sigpipe_sensitive_ =
          operation.resource_ && !operation.resource_->regular_file_
          && (request.kind_ == OperationKind::WRITE || request.kind_ == OperationKind::WRITEV);
      prepare(*sqe, operation, key);
      *operation.native_key_ = key;
      entry.operation_credit_ = true;
      ++credits_used_;
      if (entry.sigpipe_sensitive_)
        sqe->flags |= IOSQE_ASYNC;

      if (entry.sigpipe_sensitive_)
        ++sigpipe_operations_;
    } catch (...) {
      ::io_uring_prep_nop(sqe);
      ::io_uring_sqe_set_data64(sqe, 0);
      release_execution_storage(key, request.kind_);
      entries_.erase(key);
      *operation.native_key_ = 0;
      return {BackendSubmitStatus::REJECTED, ENOMEM};
    }
    ::io_uring_sqe_set_data64(sqe, key);
    ++statistics_.native_submitted_;

    return {BackendSubmitStatus::ACCEPTED, 0};
  }

  /**
   *  @brief 短暂持有 SQ 锁并推进一次提交；返回的 submitted 是内核实际接受数量。
   * @details 信号保护只覆盖可能执行管道/流 WRITE 的 enter/task_work 窗口。
   */
  backend_flush_result_t flush() noexcept {
    std::lock_guard lock(mutex_);
    SigpipeScope protected_signals{sigpipe_operations_ != 0};
    return flush_locked();
  }

  /** @brief 取消确认不是业务完成；原请求 CQE 到达以前一直保留内核租约。
   * @pre native_key 指向该操作提交时登记的键。
   */
  void request_cancel(backend_operation_t operation) noexcept {
    std::lock_guard lock(mutex_);
    auto original = entries_.find(*operation.native_key_);
    if (original == entries_.end() || original->second.token_ != operation.token_
        || !original->second.completion_.request_cancel())
      return;
    try {
      pending_cancels_.push_back(original->first);
    } catch (...) {
      std::terminate();
    }
    issue_cancels();
    wake();
  }

  /**
   * @brief 作为唯一 CQ 消费者，直接通过原生 GETEVENTS 等待，不使用业务 fd 的就绪事件模拟。
   * @details eventfd 仅对应一个用于控制唤醒的原生 POLL_ADD SQE；远程 submit/cancel
   * 先准备请求，再写入 eventfd。等待时不持 SQ 锁；enter 的 to_submit 为 0，
   * 不读取远程写入的 SQ。新内核通过 EXT_ARG 传入栈上的 timeout；
   * 5.10 内核缺少 EXT_ARG 时，使用持有独立参数的 TIMEOUT SQE。
   */
  int poll(std::span<backend_event_t> output, std::optional<int> timeout) noexcept {
    bool protect_wait;
    int count;
    {
      std::lock_guard lock(mutex_);
      protect_wait = sigpipe_operations_ != 0;
      SigpipeScope signals{protect_wait};
      const bool pending_notice = wake_pending_.load(std::memory_order_seq_cst);
      const bool noticed =
          pending_notice && wake_pending_.exchange(false, std::memory_order_seq_cst);
      control_progress_ = false;
      count = harvest(output);
      const auto flushed = flush_locked();
      if (count)
        return count;
      count = harvest(output);
      if (count)
        return count;
      if (failure_error_)
        return -failure_error_;
      if (control_progress_ || noticed || flushed.pending_ || (timeout && !*timeout))
        return count;
      if (timeout && !extended_wait_) {
        const int prepared = arm_wait_timer(*timeout);
        if (prepared < 0)
          return 0;
        const auto timer_flushed = flush_locked();
        if (timer_flushed.error_) {
          count = harvest(output);
          return count ? count : -timer_flushed.error_;
        }
        if (timer_flushed.pending_)
          return harvest(output);
      }
    }
    SigpipeScope protected_wait{protect_wait};
    int waited;
    do {
      if (timeout && extended_wait_) {
        __kernel_timespec duration{*timeout / 1000,
                                   static_cast<long long>(*timeout % 1000) * 1000000};
        io_uring_getevents_arg argument{};
        argument.ts = reinterpret_cast<std::uintptr_t>(&duration);
        waited = ::io_uring_enter2(ring_.ring_fd,
                                   0,
                                   1,
                                   IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG,
                                   reinterpret_cast<sigset_t*>(&argument),
                                   sizeof(argument));
      } else {
        waited = ::io_uring_enter(ring_.ring_fd, 0, 1, IORING_ENTER_GETEVENTS, nullptr);
      }
    } while (waited == -EINTR);
    std::lock_guard lock(mutex_);
    SigpipeScope signals{sigpipe_operations_ != 0};
    count = harvest(output);
    cancel_wait_timer();
    if (waited < 0 && waited != -ETIME && waited != -EAGAIN && waited != -ENOMEM)
      remember_failure(-waited);
    (void)flush_locked();
    return count ? count : failure_error_ ? -failure_error_ : 0;
  }

  /**
   * @brief 合并同一入口 epoch 内的控制通知；业务请求与取消仍保存在稳定的 SQ 和记录中。
   * @details 首个将状态从 false 改为 true 的发布者负责写入 eventfd，后续通知由同一
   * latch 合并。poll 入口消费 latch 后必须立即返回宿主，即使旧 wake CQE 同时排空
   * 了新计数。完成和取消结果仍只来自原生 CQE，不使用业务就绪事件或辅助线程。
   */
  void wake() const noexcept {
    const bool already_pending = wake_pending_.exchange(true, std::memory_order_seq_cst);
    if (already_pending)
      return;
    const std::uint64_t one = 1;
    ssize_t written;
    do {
      written = ::write(wake_fd_, &one, sizeof(one));
    } while (written < 0 && errno == EINTR);
    (void)written;
  }

  /** @brief 停机只打断等待；已接受原生操作仍须由域取消并消费最后一个内核事件。 */
  void begin_shutdown() noexcept { wake(); }

  /**
   *  @brief 私有 ring 的永久 enter 故障不能以 close(fd) 伪装已解除内核引用。
   * @details 只记录首因并停止普通接纳；SQ、CQ、请求参数和取消责任均保持原状。
   * 后续 poll 继续推进真实内核结果，无法证明解除的引用可使排空无界等待。
   */
  bool begin_failure(int error) noexcept {
    {
      std::lock_guard lock(mutex_);
      remember_failure(error);
    }
    wake();
    return true;
  }

  /**
   *  @brief 查询原生业务/ACK/TIMEOUT 与待提交 SQ 是否都已排空。
   * @details 唯一常驻控制 wake 不持有业务 payload；ring
   * 析构仍由域停机纪律负责。
   */
  bool quiescent() const noexcept {
    std::lock_guard lock(mutex_);
    return entries_.empty() && cancellation_controls_.empty() && pending_cancels_.empty()
           && ::io_uring_sq_ready(&ring_) == 0;
  }

 private:
  /** @brief 持有后端锁时保存首次永久错误，不推断任何请求已经完成。 */
  void remember_failure(int error) noexcept {
    if (!failure_error_)
      failure_error_ = error > 0 ? error : EIO;
  }

  /**
   *  @brief io_uring 在提交线程内执行管道 WRITE 时仍可发 SIGPIPE。
   * @details 只修改当前线程掩码，在 enter/可触发 task_work 的 CQ
   * 读取窗口内屏蔽； 消费本窗口新产生的 pending SIGPIPE，保留调用前 pending
   * 信号和原掩码。 网络 SEND 使用 MSG_NOSIGNAL，不增加线程信号
   * syscall；文件同样无需此保护。
   */
  class SigpipeScope {
   public:
    /** @brief 构造 SIGPIPE 屏蔽作用域。 */
    explicit SigpipeScope(bool enabled) noexcept : enabled_(enabled) {
      if (!enabled_)
        return;
      ::sigemptyset(&signal_);
      ::sigaddset(&signal_, SIGPIPE);
      if (::pthread_sigmask(SIG_BLOCK, &signal_, &previous_) != 0)
        std::terminate();
      sigset_t pending{};
      (void)::sigpending(&pending);
      already_pending_ = ::sigismember(&pending, SIGPIPE) == 1;
    }

    /** @brief 销毁 SIGPIPE 屏蔽作用域。 */
    ~SigpipeScope() {
      if (!enabled_)
        return;
      if (!already_pending_) {
        sigset_t pending{};
        (void)::sigpending(&pending);
        if (::sigismember(&pending, SIGPIPE) == 1) {
          timespec immediately{};
          (void)::sigtimedwait(&signal_, nullptr, &immediately);
        }
      }
      (void)::pthread_sigmask(SIG_SETMASK, &previous_, nullptr);
    }

   private:
    sigset_t signal_{}, previous_{}; /**< 进入信号保护前的线程信号屏蔽集合，退出时完整恢复。 */
    bool enabled_{},
        already_pending_{}; /**< 进入保护前信号是否已经待处理，退出时避免误消费旧信号。 */
  };

  /** @brief 取消意图使用预先分配的环形存储，接纳后入队不再申请内存。 */
  class CancellationQueue {
   public:
    /** @brief 在后端构造时准备默认的控制容量。 */
    explicit CancellationQueue(std::size_t capacity) : storage_(capacity) {}

    /** @brief 仅在没有在途操作时重新配置容量。 */
    void reset_capacity(std::size_t capacity) {
      storage_.assign(capacity, 0);
      head_ = 0;
      size_ = 0;
    }

    /** @brief 检查是否仍有尚未准备到 SQ 的取消意图。 */
    bool empty() const noexcept { return size_ == 0; }

    /** @brief 借用队首完成键，调用方持有后端锁。 */
    std::uint64_t front() const noexcept { return storage_[head_]; }

    /** @brief 撤销已准备或已经失效的队首。 */
    void pop_front() noexcept {
      head_ = (head_ + 1) % storage_.size();
      --size_;
    }

    /** @brief 每份已预留控制额度最多登记一次取消意图。 */
    void push_back(std::uint64_t key) noexcept {
      if (size_ == storage_.size())
        std::terminate();
      storage_[(head_ + size_) % storage_.size()] = key;
      ++size_;
    }

   private:
    std::vector<std::uint64_t> storage_; /**< 随取消额度一次分配的原生键存储。 */
    std::size_t head_{}, size_{};        /**< 队首索引与已经登记的取消意图数量。 */
  };

  /** @brief 后端登记项。 */
  struct entry_t {
    std::uint64_t token_{};     /**< 域操作完整代际；ACK 同样保留它但不据此释放原请求。 */
    request_base_t* request_{}; /**< 借用已接纳的具体操作，最后原生访问结束前保持有效。 */
    UringCompletionState completion_;
    bool operation_credit_{}, sigpipe_sensitive_{},
        control_timeout_{}; /**< 条目是否属于控制超时，区别于业务操作的超时终态。 */
  };

  /** @brief 独立取消回执仅关联原生身份，原业务帧可以先完成。 */
  struct cancellation_control_t {
    std::uint64_t original_key_{};
    std::uint64_t token_{};
  };

  /** @brief 只作 operation 到真实内核 opcode 的映射；缺项在接受前明确拒绝。 */
  static int opcode_for(OperationKind kind) noexcept {
    switch (kind) {
      case OperationKind::RECV:
        return IORING_OP_RECV;
      case OperationKind::SEND:
        return IORING_OP_SEND;
      case OperationKind::RECVFROM:
      case OperationKind::RECVMSG:
        return IORING_OP_RECVMSG;
      case OperationKind::SENDTO:
      case OperationKind::SENDMSG:
        return IORING_OP_SENDMSG;
      case OperationKind::SEND_ZC:
        return IORING_OP_SEND_ZC;
      case OperationKind::SENDMSG_ZC:
        return IORING_OP_SENDMSG_ZC;
      case OperationKind::CONNECT:
        return IORING_OP_CONNECT;
      case OperationKind::ACCEPT:
      case OperationKind::ACCEPT_NOWAIT:
        return IORING_OP_ACCEPT;
      case OperationKind::READ:
        return IORING_OP_READ;
      case OperationKind::WRITE:
        return IORING_OP_WRITE;
      case OperationKind::READV:
        return IORING_OP_READV;
      case OperationKind::WRITEV:
        return IORING_OP_WRITEV;
      case OperationKind::OPEN:
        return IORING_OP_OPENAT;
      case OperationKind::OPEN2:
        return IORING_OP_OPENAT2;
      case OperationKind::FSYNC:
        return IORING_OP_FSYNC;
      case OperationKind::CLOSE:
        return IORING_OP_CLOSE;
      case OperationKind::SHUTDOWN:
        return IORING_OP_SHUTDOWN;
      case OperationKind::SOCKET:
        return IORING_OP_SOCKET;
      case OperationKind::READY:
        return IORING_OP_POLL_ADD;
      case OperationKind::GETSOCKOPT:
      case OperationKind::SETSOCKOPT:
      case OperationKind::SOCKET_INQ:
      case OperationKind::SOCKET_OUTQ:
        return IORING_OP_URING_CMD;
      case OperationKind::STATX:
        return IORING_OP_STATX;
      case OperationKind::MKDIRAT:
        return IORING_OP_MKDIRAT;
      case OperationKind::UNLINKAT:
        return IORING_OP_UNLINKAT;
      case OperationKind::RENAMEAT:
        return IORING_OP_RENAMEAT;
      case OperationKind::LINKAT:
        return IORING_OP_LINKAT;
      case OperationKind::SYMLINKAT:
        return IORING_OP_SYMLINKAT;
      case OperationKind::FTRUNCATE:
        return IORING_OP_FTRUNCATE;
      default:
        return -1;
    }
  }

  /**
   *  @brief 稳定 typed request 直接准备原生 SQE；此函数不
   * submit、不挂起或恢复协程。
   * @param sqe 已保留但尚未提交的 SQ 槽，调用方持有 SQ 锁。
   * @param operation 只在本次提交内借用资源元数据；具体参数和 payload 由外层租约固定。
   * @param key 本次提交独有的原生键，专属执行存储按此键保持地址稳定。
   * @details 数据 IO 使用对应原生 opcode；只有用户显式 ready 才准备 POLL_ADD。
   */
  void prepare(io_uring_sqe& sqe, backend_operation_t operation, std::uint64_t key) {
    auto& request = *operation.request_;
    switch (request.kind_) {
      case OperationKind::RECV: {
        auto& r = request_cast<OperationKind::RECV>(request);
        const auto length = static_cast<unsigned>(std::min<std::size_t>(r.length_, UINT_MAX));

        ::io_uring_prep_recv(&sqe, r.fd_, r.buffer_, length, r.flags_);
        break;
      }
      case OperationKind::SEND: {
        auto& r = request_cast<OperationKind::SEND>(request);
        const auto length = static_cast<unsigned>(std::min<std::size_t>(r.length_, UINT_MAX));

        ::io_uring_prep_send(&sqe, r.fd_, r.const_buffer_, length, r.flags_ | MSG_NOSIGNAL);
        break;
      }
      case OperationKind::SEND_ZC: {
        auto& r = request_cast<OperationKind::SEND_ZC>(request);
        const auto length = static_cast<unsigned>(std::min<std::size_t>(r.length_, UINT_MAX));

        ::io_uring_prep_send_zc(&sqe,
                                r.fd_,
                                r.const_buffer_,
                                length,
                                r.flags_ | MSG_NOSIGNAL,
                                static_cast<unsigned>(r.argument_));
        break;
      }
      case OperationKind::RECVFROM: {
        auto& r = request_cast<OperationKind::RECVFROM>(request);
        auto& execution = datagram_executions_.try_emplace(key).first->second;
        execution.vector_ = {r.buffer_, r.length_};
        execution.message_.msg_name = r.output_address_;
        execution.message_.msg_namelen = r.output_address_length_ ? *r.output_address_length_ : 0;
        execution.message_.msg_iov = &execution.vector_;
        execution.message_.msg_iovlen = 1;
        ::io_uring_prep_recvmsg(&sqe, r.fd_, &execution.message_, r.flags_);
        break;
      }
      case OperationKind::RECVMSG: {
        auto& r = request_cast<OperationKind::RECVMSG>(request);
        auto& execution = recvmsg_executions_.try_emplace(key).first->second;
        execution.message_ = *r.output_message_;
        if (execution.message_.msg_iovlen)
          execution.vectors_.assign(execution.message_.msg_iov,
                                    execution.message_.msg_iov + execution.message_.msg_iovlen);
        execution.message_.msg_iov = execution.vectors_.data();
        ::io_uring_prep_recvmsg(&sqe, r.fd_, &execution.message_, r.flags_);
        break;
      }
      case OperationKind::SENDTO: {
        auto& r = request_cast<OperationKind::SENDTO>(request);
        auto& execution = datagram_executions_.try_emplace(key).first->second;
        execution.vector_ = {const_cast<void*>(r.const_buffer_), r.length_};
        execution.message_.msg_name = &r.address_;
        execution.message_.msg_namelen = r.address_length_;
        execution.message_.msg_iov = &execution.vector_;
        execution.message_.msg_iovlen = 1;
        ::io_uring_prep_sendmsg(&sqe, r.fd_, &execution.message_, r.flags_ | MSG_NOSIGNAL);
        break;
      }
      case OperationKind::SENDMSG: {
        auto& r = request_cast<OperationKind::SENDMSG>(request);

        r.message_.msg_iov = r.vectors_.data();
        ::io_uring_prep_sendmsg(&sqe, r.fd_, &r.message_, r.flags_ | MSG_NOSIGNAL);
        break;
      }
      case OperationKind::SENDMSG_ZC: {
        auto& r = request_cast<OperationKind::SENDMSG_ZC>(request);

        r.message_.msg_iov = r.vectors_.data();
        ::io_uring_prep_sendmsg_zc(&sqe, r.fd_, &r.message_, r.flags_ | MSG_NOSIGNAL);
        break;
      }
      case OperationKind::CONNECT: {
        auto& r = request_cast<OperationKind::CONNECT>(request);

        ::io_uring_prep_connect(
            &sqe, r.fd_, reinterpret_cast<sockaddr*>(&r.address_), r.address_length_);
        break;
      }
      case OperationKind::ACCEPT: {
        auto& r = request_cast<OperationKind::ACCEPT>(request);

        ::io_uring_prep_accept(&sqe,
                               r.fd_,
                               r.output_address_,
                               r.output_address_length_,
                               r.flags_ | SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (r.no_wait_)
          sqe.ioprio |= IORING_ACCEPT_DONTWAIT;
        break;
      }
      case OperationKind::ACCEPT_NOWAIT: {
        auto& r = request_cast<OperationKind::ACCEPT_NOWAIT>(request);

        ::io_uring_prep_accept(&sqe,
                               r.fd_,
                               r.output_address_,
                               r.output_address_length_,
                               r.flags_ | SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (r.kind == OperationKind::ACCEPT_NOWAIT)
          sqe.ioprio |= IORING_ACCEPT_DONTWAIT;
        break;
      }
      case OperationKind::READ: {
        auto& r = request_cast<OperationKind::READ>(request);
        const auto length = static_cast<unsigned>(std::min<std::size_t>(r.length_, UINT_MAX));

        ::io_uring_prep_read(
            &sqe,
            r.fd_,
            r.buffer_,
            length,
            operation.resource_ && !operation.resource_->regular_file_ ? UINT64_MAX : r.offset_);
        break;
      }
      case OperationKind::WRITE: {
        auto& r = request_cast<OperationKind::WRITE>(request);
        const auto length = static_cast<unsigned>(std::min<std::size_t>(r.length_, UINT_MAX));

        ::io_uring_prep_write(
            &sqe,
            r.fd_,
            r.const_buffer_,
            length,
            operation.resource_ && !operation.resource_->regular_file_ ? UINT64_MAX : r.offset_);
        break;
      }
      case OperationKind::READV: {
        auto& r = request_cast<OperationKind::READV>(request);

        ::io_uring_prep_readv2(
            &sqe,
            r.fd_,
            r.vectors_.data(),
            static_cast<unsigned>(r.vectors_.size()),
            operation.resource_ && !operation.resource_->regular_file_ ? UINT64_MAX : r.offset_,
            r.flags_);
        break;
      }
      case OperationKind::WRITEV: {
        auto& r = request_cast<OperationKind::WRITEV>(request);

        ::io_uring_prep_writev2(
            &sqe,
            r.fd_,
            r.vectors_.data(),
            static_cast<unsigned>(r.vectors_.size()),
            operation.resource_ && !operation.resource_->regular_file_ ? UINT64_MAX : r.offset_,
            r.flags_);
        break;
      }
      case OperationKind::OPEN: {
        auto& r = request_cast<OperationKind::OPEN>(request);

        ::io_uring_prep_openat(
            &sqe, r.fd_, r.path_.c_str(), r.flags_ | O_CLOEXEC, static_cast<mode_t>(r.argument_));
        break;
      }
      case OperationKind::OPEN2: {
        auto& r = request_cast<OperationKind::OPEN2>(request);
        auto& execution = open_executions_.try_emplace(key).first->second;
        execution.how_ = {r.extension_flags_ | O_CLOEXEC, r.extension_mode_, r.extension_resolve_};
        ::io_uring_prep_openat2(&sqe, r.fd_, r.path_.c_str(), &execution.how_);
        break;
      }
      case OperationKind::FSYNC: {
        auto& r = request_cast<OperationKind::FSYNC>(request);

        ::io_uring_prep_fsync(&sqe, r.fd_, r.flags_);
        break;
      }
      case OperationKind::CLOSE: {
        auto& r = request_cast<OperationKind::CLOSE>(request);

        ::io_uring_prep_close(&sqe, r.fd_);
        break;
      }
      case OperationKind::SHUTDOWN: {
        auto& r = request_cast<OperationKind::SHUTDOWN>(request);

        ::io_uring_prep_shutdown(&sqe, r.fd_, r.argument_);
        break;
      }
      case OperationKind::SOCKET: {
        auto& r = request_cast<OperationKind::SOCKET>(request);

        ::io_uring_prep_socket(
            &sqe, r.argument_, r.argument2_ | SOCK_NONBLOCK | SOCK_CLOEXEC, r.argument3_, r.flags_);
        break;
      }
      case OperationKind::READY: {
        auto& r = request_cast<OperationKind::READY>(request);
        {
          unsigned flags = POLLERR | POLLHUP;
          if (r.argument_ & 1)
            flags |= POLLIN;
          if (r.argument_ & 2)
            flags |= POLLOUT;
          ::io_uring_prep_poll_add(&sqe, r.fd_, flags);
          break;
        }
      }
      case OperationKind::GETSOCKOPT: {
        auto& r = request_cast<OperationKind::GETSOCKOPT>(request);

        ::io_uring_prep_cmd_sock(&sqe,
                                 SOCKET_URING_OP_GETSOCKOPT,
                                 r.fd_,
                                 r.argument_,
                                 r.argument2_,
                                 r.buffer_,
                                 static_cast<int>(r.length_));
        break;
      }
      case OperationKind::SETSOCKOPT: {
        auto& r = request_cast<OperationKind::SETSOCKOPT>(request);

        ::io_uring_prep_cmd_sock(&sqe,
                                 SOCKET_URING_OP_SETSOCKOPT,
                                 r.fd_,
                                 r.argument_,
                                 r.argument2_,
                                 const_cast<void*>(r.const_buffer_),
                                 static_cast<int>(r.length_));
        break;
      }
      case OperationKind::SOCKET_INQ: {
        auto& r = request_cast<OperationKind::SOCKET_INQ>(request);

        ::io_uring_prep_cmd_sock(&sqe, SOCKET_URING_OP_SIOCINQ, r.fd_, 0, 0, nullptr, 0);
        break;
      }
      case OperationKind::SOCKET_OUTQ: {
        auto& r = request_cast<OperationKind::SOCKET_OUTQ>(request);

        ::io_uring_prep_cmd_sock(&sqe, SOCKET_URING_OP_SIOCOUTQ, r.fd_, 0, 0, nullptr, 0);
        break;
      }
      case OperationKind::STATX: {
        auto& r = request_cast<OperationKind::STATX>(request);

        ::io_uring_prep_statx(&sqe,
                              r.fd_,
                              r.path_.c_str(),
                              r.flags_,
                              static_cast<unsigned>(r.argument_),
                              static_cast<struct statx*>(r.buffer_));
        break;
      }
      case OperationKind::MKDIRAT: {
        auto& r = request_cast<OperationKind::MKDIRAT>(request);

        ::io_uring_prep_mkdirat(&sqe, r.fd_, r.path_.c_str(), static_cast<mode_t>(r.argument_));
        break;
      }
      case OperationKind::UNLINKAT: {
        auto& r = request_cast<OperationKind::UNLINKAT>(request);

        ::io_uring_prep_unlinkat(&sqe, r.fd_, r.path_.c_str(), r.flags_);
        break;
      }
      case OperationKind::RENAMEAT: {
        auto& r = request_cast<OperationKind::RENAMEAT>(request);

        ::io_uring_prep_renameat(&sqe,
                                 r.fd_,
                                 r.path_.c_str(),
                                 r.argument2_,
                                 r.path2_.c_str(),
                                 static_cast<unsigned>(r.flags_));
        break;
      }
      case OperationKind::LINKAT: {
        auto& r = request_cast<OperationKind::LINKAT>(request);

        ::io_uring_prep_linkat(
            &sqe, r.fd_, r.path_.c_str(), r.argument2_, r.path2_.c_str(), r.flags_);
        break;
      }
      case OperationKind::SYMLINKAT: {
        auto& r = request_cast<OperationKind::SYMLINKAT>(request);

        ::io_uring_prep_symlinkat(&sqe, r.path_.c_str(), r.fd_, r.path2_.c_str());
        break;
      }
      case OperationKind::FTRUNCATE: {
        auto& r = request_cast<OperationKind::FTRUNCATE>(request);

        ::io_uring_prep_ftruncate(&sqe, r.fd_, static_cast<loff_t>(r.offset_));
        break;
      }
      default:
        ::io_uring_prep_nop(&sqe);
        break;
    }
  }

  /**  @brief 在 SQ 锁内准备唯一的原生控制唤醒，不用于观察业务 socket 或文件就绪。 */
  bool arm_wake() noexcept {
    if (wake_armed_)
      return false;
    auto* sqe = ::io_uring_get_sqe(&ring_);
    if (!sqe)
      return false;
    ::io_uring_prep_poll_add(sqe, wake_fd_, POLLIN);
    ::io_uring_sqe_set_data64(sqe, wake_key);
    wake_armed_ = true;
    return true;
  }

  /**  @brief 执行一次普通 submit；若 SQ 曾满，再补交一个控制 wake，不阻塞协程 worker。 */
  backend_flush_result_t flush_locked() noexcept {
    if (!pending_cancels_.empty())
      issue_cancels();
    (void)arm_wake();
    const int first = ::io_uring_submit(&ring_);
    std::size_t submitted = first > 0 ? static_cast<std::size_t>(first) : 0;
    int error = first < 0 && first != -EINTR && first != -EAGAIN && first != -ENOMEM ? -first : 0;
    if (!error && arm_wake()) {
      const int second = ::io_uring_submit(&ring_);
      if (second > 0)
        submitted += static_cast<std::size_t>(second);
      else if (second < 0 && second != -EINTR && second != -EAGAIN && second != -ENOMEM)
        error = -second;
    }
    statistics_.native_flushed_ += submitted;
    if (error)
      remember_failure(error);
    return {
        submitted, ::io_uring_sq_ready(&ring_) != 0 || !pending_cancels_.empty(), failure_error_};
  }

  /**  @brief 缺少 EXT_ARG 的内核使用原生 TIMEOUT，最多保留一条地址稳定的超时记录。 */
  int arm_wait_timer(int milliseconds) noexcept {
    if (timer_.key_)
      return 0;
    if (timer_.active_)
      return -EAGAIN;
    auto* sqe = ::io_uring_get_sqe(&ring_);
    if (!sqe)
      return -EAGAIN;
    const auto key = ++next_key_;
    if (!key || key >= wake_key)
      std::terminate();
    try {
      auto& timer = entries_.try_emplace(key).first->second;
      timer.control_timeout_ = true;
      timer_.timeout_ = {milliseconds / 1000,
                         static_cast<long long>(milliseconds % 1000) * 1000000};
      ::io_uring_prep_timeout(sqe, &timer_.timeout_, 0, 0);
      ::io_uring_sqe_set_data64(sqe, key);
      timer_.key_ = key;
      timer_.active_ = true;
      return 0;
    } catch (...) {
      ::io_uring_prep_nop(sqe);
      ::io_uring_sqe_set_data64(sqe, 0);
      return -ENOMEM;
    }
  }

  /**  @brief 提前返回等待时请求原生 TIMEOUT 取消，原超时 CQE 与 ACK 仍各自排空。 */
  void cancel_wait_timer() noexcept {
    if (!timer_.key_)
      return;
    auto found = entries_.find(timer_.key_);
    if (found == entries_.end() || !found->second.completion_.request_cancel())
      return;
    try {
      pending_cancels_.push_back(timer_.key_);
    } catch (...) {
      std::terminate();
    }
  }

  /**
   *  @brief SQ 锁内把持久取消责任准备为 ASYNC_CANCEL；容量不足保持原队列。
   * @details ACK 的完成键与 original key 不同，避免取消确认误删原 payload
   * 记录。
   */
  void issue_cancels() noexcept {
    while (!pending_cancels_.empty()) {
      const auto original_key = pending_cancels_.front();
      const auto original = entries_.find(original_key);
      if (original == entries_.end()) {
        pending_cancels_.pop_front();
        continue;
      }
      if (original->second.completion_.payload_released()) {
        pending_cancels_.pop_front();
        if (!original->second.completion_.cancel_not_submitted())
          std::terminate();
        retire_native_record(original_key);
        continue;
      }
      auto* sqe = ::io_uring_get_sqe(&ring_);
      if (!sqe)
        break;
      const auto ack_key = ++next_key_;
      if (!ack_key || ack_key >= wake_key)
        std::terminate();
      const auto original_token = original->second.token_;
      try {
        auto [ack, inserted] = cancellation_controls_.try_emplace(ack_key);
        ack->second.token_ = original_token;
        ack->second.original_key_ = original_key;
      } catch (...) {
        std::terminate();
      }
      if (!original->second.completion_.cancel_submitted())
        std::terminate();
      ::io_uring_prep_cancel64(sqe, original_key, 0);
      ::io_uring_sqe_set_data64(sqe, ack_key);
      pending_cancels_.pop_front();
    }
  }

  /** @brief 原结果结束后销毁该操作专有的原生参数，取消回执不再访问这些参数。 */
  void release_execution_storage(std::uint64_t key, OperationKind kind) noexcept {
    switch (kind) {
      case OperationKind::OPEN2:
        open_executions_.erase(key);
        break;
      case OperationKind::RECVFROM:
      case OperationKind::SENDTO:
        datagram_executions_.erase(key);
        break;
      case OperationKind::RECVMSG:
        recvmsg_executions_.erase(key);
        break;
      default:
        break;
    }
  }

  /** @brief 归还已无原生结果或取消回执责任的登记额度。 */
  void retire_native_record(std::uint64_t key) noexcept {
    const auto found = entries_.find(key);
    if (found == entries_.end())
      return;
    if (!found->second.completion_.can_retire())
      std::terminate();
    if (found->second.operation_credit_)
      --credits_used_;
    if (found->second.control_timeout_)
      timer_.active_ = false;
    if (found->second.request_)
      release_execution_storage(key, found->second.request_->kind_);
    entries_.erase(found);
  }

  /** @brief 最终结果解除帧引用，独立取消回执继续持有原生控制额度。 */
  void finish_native_record(std::uint64_t key) noexcept {
    auto& record = entries_.find(key)->second;
    if (!record.completion_.payload_released())
      std::terminate();
    if (record.request_)
      release_execution_storage(key, record.request_->kind_);
    record.request_ = nullptr;
    if (record.completion_.can_retire())
      retire_native_record(key);
  }

  /**
   *  @brief 唯一 CQ 消费者在 SQ 锁内按预算解码真实 CQE，不直接调用协程消费者。
   * @param output 中立事件输出预算；尚未读取的普通 CQE 留在内核完成队列。
   * @return 本轮业务结果/ACK/释放事件数；控制 wake/TIMEOUT 不计入用户结果。
   */
  int harvest(std::span<backend_event_t> output) noexcept {
    std::size_t count = 0;
    std::array<io_uring_cqe*, 256> pending;
    const auto available = ::io_uring_peek_batch_cqe(
        &ring_, pending.data(), static_cast<unsigned>(std::min(output.size(), pending.size())));
    for (unsigned index = 0; index < available; ++index) {
      auto* cqe = pending[index];

      const auto key = ::io_uring_cqe_get_data64(cqe);
      if (key == wake_key) {
        wake_armed_ = false;
        control_progress_ = true;
        std::uint64_t ignored;
        while (::read(wake_fd_, &ignored, sizeof(ignored)) > 0) {
        }
      }
      if (const auto ack = cancellation_controls_.find(key); ack != cancellation_controls_.end()) {
        const auto original = entries_.find(ack->second.original_key_);
        if (original != entries_.end()) {
          original->second.completion_.acknowledge_cancel();
          if (original->second.completion_.can_retire())
            retire_native_record(original->first);
        }
        if (ack->second.token_) {
          ++statistics_.cancel_ack_;
          output[count++] = {BackendEventKind::CANCEL_ACK, ack->second.token_, cqe->res, 0};
        } else
          control_progress_ = true;
        cancellation_controls_.erase(ack);
        continue;
      }
      const auto found = entries_.find(key);
      if (found == entries_.end())
        continue;
      auto& value = found->second;
      if (value.control_timeout_) {
        if (value.completion_.receive_result(false) == UringCompletionEvent::NONE)
          continue;
        if (timer_.key_ == key)
          timer_.key_ = 0;
        control_progress_ = true;
        finish_native_record(key);
        continue;
      }
      const bool notification = cqe->flags & IORING_CQE_F_NOTIF;
      const bool more = cqe->flags & IORING_CQE_F_MORE;
      const auto transition = notification ? value.completion_.receive_notification()
                                           : value.completion_.receive_result(more);
      if (transition == UringCompletionEvent::NONE)
        continue;
      const auto event_kind = transition == UringCompletionEvent::BUFFER_RELEASE
                                  ? BackendEventKind::BUFFER_RELEASE
                                  : BackendEventKind::RESULT;
      if (transition == UringCompletionEvent::BUFFER_RELEASE)
        ++statistics_.buffer_notifications_;
      else
        ++statistics_.native_completed_;
      if (value.request_ && cqe->res >= 0) {
        if (value.request_->kind_ == OperationKind::RECVFROM) {
          auto& r = request_cast<OperationKind::RECVFROM>(*value.request_);
          if (r.output_address_length_)
            *r.output_address_length_ = datagram_executions_.find(key)->second.message_.msg_namelen;
        } else if (value.request_->kind_ == OperationKind::RECVMSG) {
          auto& r = request_cast<OperationKind::RECVMSG>(*value.request_);
          const auto& message = recvmsg_executions_.find(key)->second.message_;
          r.output_message_->msg_namelen = message.msg_namelen;
          r.output_message_->msg_controllen = message.msg_controllen;
          r.output_message_->msg_flags = message.msg_flags;
        }
      }
      output[count++] = {event_kind, value.token_, cqe->res, more ? 1u : 0u};
      if (value.completion_.payload_released()) {
        if (value.sigpipe_sensitive_)
          --sigpipe_operations_;
        finish_native_record(key);
      }
    }
    ::io_uring_cq_advance(&ring_, available);
    return static_cast<int>(count);
  }

  static constexpr std::uint64_t wake_key =
      UINT64_MAX; /**< 唯一控制 wake 键，普通键禁止回绕到此值。 */
  mutable std::atomic_bool wake_pending_{
      false}; /**< 通知交接独立于 eventfd drain；const wake 可跨线程。 */
  bool wake_armed_{}, control_progress_{}; /**< 本轮是否处理了控制事件，避免误判后端完全无进展。 */
  uring_timer_execution_t timer_;          /**< 只有独立控制记录拥有 TIMEOUT 参数。 */
  io_uring ring_{};                        /**< 私有 SQ/CQ 内核映射，只有本后端拥有退出责任。 */
  int wake_fd_{-1};                        /**< 仅用于控制通知，不接管业务 fd 或借用业务 buffer。 */
  bool initialized_{};                     /**< 原生后端是否已成功初始化，析构据此回收资源。 */
  int failure_error_{};  /**< 首次永久驱动错误；不取代真实 CQE，也不解除未知内核责任。 */
  bool extended_wait_{}; /**< 实际探测到的 EXT_ARG 能力；false 也用于测试原生 TIMEOUT 兼容路径。 */
  bool socket_commands_{};            /**< 是否探测到所需 socket 命令支持，运行时按缓存分派。 */
  bool accept_nowait_{};              /**< 是否支持原生非等待 accept 扩展。 */
  std::array<bool, 256> supported_{}; /**< 按原生操作码缓存的能力表，热路径无需重复探测。 */
  mutable std::mutex mutex_;          /**< 串行保护 SQ/记录/取消；GETEVENTS 睡眠不持有此锁。 */
  std::size_t credit_limit_{4096}, credits_used_{}; /**< 原操作与迟到取消回执共享的有界额度。 */
  std::uint64_t next_key_{}; /**< 单调完成键，避免迟到 CQE 的 ABA；耗尽时禁止复用。 */
  std::pmr::unsynchronized_pool_resource
      entry_memory_; /**< 在 entries_ 之前声明，保证先销毁所有节点和 bucket，再释放其内存。SQ、CQ 和取消均由 mutex_ 串行保护，私有池无需额外锁或辅助线程。节点按实际在途高水位复用，稳态下无需逐条 malloc/free。 */
  std::pmr::unordered_map<std::uint64_t, entry_t> entries_{
      &entry_memory_}; /**< 地址稳定的原请求/ACK/TIMEOUT 节点，仍以不复用整数键查找。 */
  std::pmr::unordered_map<std::uint64_t, uring_open_execution_t> open_executions_{&entry_memory_};
  std::pmr::unordered_map<std::uint64_t, uring_datagram_execution_t> datagram_executions_{
      &entry_memory_};
  std::pmr::unordered_map<std::uint64_t, uring_recvmsg_execution_t> recvmsg_executions_{
      &entry_memory_};
  std::pmr::unsynchronized_pool_resource cancellation_memory_; /**< 取消控制的独立预热存储。 */
  std::pmr::unordered_map<std::uint64_t, cancellation_control_t> cancellation_controls_{
      &cancellation_memory_}; /**< 控制回执容量不受业务记录复用影响。 */
  CancellationQueue pending_cancels_{credit_limit_
                                     + 1}; /**< 尚未准备到 SQ 的取消责任，背压时保留。 */
  backend_statistics_t statistics_;        /**< 后端提交、完成及控制事件的诊断统计。 */
  std::size_t
      sigpipe_operations_{}; /**< 尚未消费最终 CQE 的敏感 WRITE 数，决定是否保护原生调用窗口中的信号。 */
};
}  // namespace faio::io::detail
#endif
