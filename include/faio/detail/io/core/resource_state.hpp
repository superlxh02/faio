/**
 * @file faio/detail/io/core/resource_state.hpp
 * @brief 长期资源控制块。
 */
#pragma once
#include "faio/detail/io/core/context.hpp"
#include "faio/detail/io/protocol/backend.hpp"
#include <atomic>
#include <memory>
#include <mutex>

namespace faio::io::detail {
/**
 *  @brief 发布后保持不变的 domain 租约；普通访问只需以 acquire 读取一次布尔标记。
 * @details 首次写入由 resource.binding_mutex 串行保护；以 release 发布后，读者才访问
 * shared_ptr。未发布时不读取 shared_ptr，避免多个 worker 首次绑定时发生读写竞争。
 */
class DomainOwner {
 public:
  /** @brief 构造 I/O 域的共享所有者。 */
  DomainOwner() = default;

  /** @brief 禁止复制构造 I/O 域的共享所有者。 */
  DomainOwner(const DomainOwner&) = delete;

  /** @brief 禁止复制赋值。 */
  DomainOwner& operator=(const DomainOwner&) = delete;

  /** @brief 接管共享域租约，并发布首次绑定结果。 */
  DomainOwner& operator=(std::shared_ptr<IoDomain> value) noexcept {
    value_ = std::move(value);
    published_.store(true, std::memory_order_release);
    return *this;
  }

  /** @brief 判断是否持有有效状态。 */
  explicit operator bool() const noexcept { return published_.load(std::memory_order_acquire); }

  /** @brief 借用已发布的 I/O 域指针。 */
  IoDomain* get() const noexcept {
    return published_.load(std::memory_order_acquire) ? value_.get() : nullptr;
  }

  /** @brief 访问已发布 I/O 域的成员。 */
  IoDomain* operator->() const noexcept { return get(); }

  /** @brief 取得已发布 I/O 域的共享所有权。 */
  operator std::shared_ptr<IoDomain>() const noexcept {
    return published_.load(std::memory_order_acquire) ? value_ : std::shared_ptr<IoDomain>{};
  }

 private:
  std::shared_ptr<IoDomain> value_; /**< 首次绑定后不可变的 IO 域共享租约，发布后才允许读取。 */
  std::atomic<bool> published_{};   /**< 一次发布的归属状态；acquire 成功后才允许读取共享域租约。 */
};

/** @brief 同方向独占适用于 descriptor 和低层普通文件访问。 */
struct resource_direction_state_t {
  void* read_reserved_{};
  void* write_reserved_{};
  OperationState* reader_{};
  OperationState* writer_{};
};

/** @brief 具体资源访问形状共有方向接纳合同，由实际类型负责销毁。 */
class ResourceAccessState {
 public:
  virtual ~ResourceAccessState() = default;
  resource_direction_state_t directions_;
};

/** @brief 低层普通文件只保存其方向接纳，不带 socket 或就绪状态。 */
class FileResourceAccess final : public ResourceAccessState {};

/** @brief descriptor 拥有自己的方向、就绪、观察和半关闭状态。 */
class DescriptorResourceAccess final : public ResourceAccessState {
 public:
  int socket_family_{};
  std::uint32_t readiness_{};
  std::uint64_t readiness_generation_{};
  OperationState* observers_{};
  bool write_shutdown_{};
  bool write_shutdown_issued_{};
};

/**  @brief 长期资源控制块；普通文件不分配 descriptor 执行扩展。 */
class ResourceState : public std::enable_shared_from_this<ResourceState> {
 public:
  explicit ResourceState(bool regular = false)
      : regular_file_(regular), access_(make_access(regular)) {}

  DomainOwner owner_; /**< 首次归属发布后不可变，租约覆盖所有完成与清理。 */
  mutable std::mutex mutex_;
  OperationState* active_head_{};
  OperationOwner close_record_;
  std::mutex binding_mutex_;       /**< 仅在控制面首次绑定时获取，不进入普通 IO 热路径。 */
  bool wrapper_close_requested_{}; /**< binding_mutex 保护的最后包装退出，拒绝迟到的首次绑定。 */
  std::atomic<NativeDescriptor> handle_{
      -1}; /**< exchange(-1) 是关闭/导出的唯一接管点，不截断 Win64 SOCKET。 */
#if defined(_WIN32)
  NativeHandleKind native_kind_{NativeHandleKind::WINDOWS_SOCKET};
#endif
  std::atomic<std::size_t> wrappers_{0};    /**< 包装对象所有者数量，与操作租约区分。 */
  NativeDescriptor indexed_descriptor_{-1}; /**< 不随句柄失效改变的原始索引键，仅控制面读写。 */
  std::uint64_t id_{};                      /**< 单调资源 token，fd 重用不能命中旧注册事件。 */
  bool owns_handle_{}, registered_{}, closing_{}, close_pending_{};
  const bool regular_file_; /**< 构造时固定资源执行形状，不能事后将普通文件变成 descriptor。 */
  std::size_t active_{};    /**< 资源上尚未安全完成的活跃操作数量，归零后才可关闭。 */
  OperationState* close_waiter_{}; /**< 等待该资源全部活跃 IO 排空的关闭操作节点。 */

  /** @brief 销毁原生 I/O 资源的共享状态。 */
  ~ResourceState();

  /**
   *  @brief 最后 owned write half
   * 析构请求半关闭，单次写及组合写租约均排空后执行。
   */
  void request_shutdown_write() noexcept;

  /** @brief 读取原生句柄值，不转移关闭责任。 */
  NativeDescriptor fd() const noexcept { return handle_.load(std::memory_order_acquire); }

  const DescriptorResourceAccess* descriptor_state() const noexcept {
    return regular_file_ ? nullptr : static_cast<const DescriptorResourceAccess*>(access_.get());
  }

  const FileResourceAccess* file_access_state() const noexcept {
    return regular_file_ ? static_cast<const FileResourceAccess*>(access_.get()) : nullptr;
  }

  OperationState* reader() const noexcept { return access_->directions_.reader_; }

  OperationState* writer() const noexcept { return access_->directions_.writer_; }

  void set_reader(OperationState* operation) noexcept { access_->directions_.reader_ = operation; }

  void set_writer(OperationState* operation) noexcept { access_->directions_.writer_ = operation; }

  void* read_reservation() const noexcept { return access_->directions_.read_reserved_; }

  void* write_reservation() const noexcept { return access_->directions_.write_reserved_; }

  void set_read_reservation(void* owner) noexcept { access_->directions_.read_reserved_ = owner; }

  void set_write_reservation(void* owner) noexcept { access_->directions_.write_reserved_ = owner; }

  int socket_family() const noexcept {
    const auto* state = descriptor_state();
    return state ? state->socket_family_ : 0;
  }

  void set_socket_family(int family) noexcept {
    if (auto* state = mutable_descriptor_state())
      state->socket_family_ = family;
  }

  std::uint32_t readiness() const noexcept {
    const auto* state = descriptor_state();
    return state ? state->readiness_ : 0;
  }

  void add_readiness(std::uint32_t flags) noexcept {
    if (auto* state = mutable_descriptor_state())
      state->readiness_ |= flags;
  }

  void clear_readiness(std::uint32_t flags) noexcept {
    if (auto* state = mutable_descriptor_state())
      state->readiness_ &= ~flags;
  }

  std::uint64_t readiness_generation() const noexcept {
    const auto* state = descriptor_state();
    return state ? state->readiness_generation_ : 0;
  }

  void advance_readiness_generation() noexcept {
    if (auto* state = mutable_descriptor_state())
      ++state->readiness_generation_;
  }

  OperationState* observers() const noexcept {
    const auto* state = descriptor_state();
    return state ? state->observers_ : nullptr;
  }

  void set_observers(OperationState* observer) noexcept {
    if (auto* state = mutable_descriptor_state())
      state->observers_ = observer;
    else if (observer)
      std::terminate();
  }

  bool write_shutdown() const noexcept {
    const auto* state = descriptor_state();
    return state && state->write_shutdown_;
  }

  void request_write_shutdown() noexcept {
    if (auto* state = mutable_descriptor_state())
      state->write_shutdown_ = true;
  }

  bool write_shutdown_issued() const noexcept {
    const auto* state = descriptor_state();
    return state && state->write_shutdown_issued_;
  }

  void mark_write_shutdown_issued() noexcept {
    if (auto* state = mutable_descriptor_state())
      state->write_shutdown_issued_ = true;
  }

 private:
  static std::unique_ptr<ResourceAccessState> make_access(bool regular) {
    if (regular)
      return std::make_unique<FileResourceAccess>();
    return std::make_unique<DescriptorResourceAccess>();
  }

  DescriptorResourceAccess* mutable_descriptor_state() noexcept {
    return regular_file_ ? nullptr : static_cast<DescriptorResourceAccess*>(access_.get());
  }

  std::unique_ptr<ResourceAccessState> access_;
};
}  // namespace faio::io::detail
