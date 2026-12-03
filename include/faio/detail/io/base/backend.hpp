/**
 * @file faio/detail/io/base/backend.hpp
 * @brief 后端封装与提交协议。
 */
#pragma once
#include "faio/detail/io/traits/backend.hpp"
#include <memory>
#include <utility>

namespace faio::io::detail {
/**
 *  @brief 后端约定的 CRTP 接口；显式对象参数保留持有资源的派生对象的静态类型。
 * @details 不擦除对象类型，不保存函数表。可选能力在编译期选择，调用具体后端。
 */
template <class Derived>
class BackendApi {
 protected:
  /** @brief 构造 I/O 后端协议基类。 */
  BackendApi() = default;
  /** @brief 销毁 I/O 后端协议基类。 */
  ~BackendApi() = default;

 public:
  /** @brief 向具体后端登记完整原生资源身份，不接管句柄所有权。 */
  int register_resource(this Derived& self,
                        native_registration_t handle,
                        std::uint64_t key) noexcept {
    return self.object().register_resource(handle, key);
  }

  /** @brief 撤销原生资源登记，保留句柄供唯一关闭责任接管。 */
  void unregister_resource(this Derived& self, native_registration_t handle) noexcept {
    self.object().unregister_resource(handle);
  }

  /** @brief 在首次提交前配置业务操作的有界原生控制额度。 */
  void configure_operation_limit(this Derived& self, std::size_t limit) {
    if constexpr (requires { self.object().configure_operation_limit(limit); })
      self.object().configure_operation_limit(limit);
  }

  /** @brief 尝试接受稳定请求，明确区分已接受、暂时满载与拒绝。 */
  backend_submit_result_t try_submit(this Derived& self, backend_operation_t op) noexcept {
    return self.object().try_submit(op);
  }

  /** @brief 提交缓冲的写入或已准备的后端请求，失败保留尚未完成的责任。 */
  backend_flush_result_t flush(this Derived& self) noexcept { return self.object().flush(); }

  /** @brief 查询本后端的 poll 是否同时负责冲刷已准备的提交。 */
  bool poll_flushes_submissions(this const auto&) noexcept {
    using B = typename Derived::BackendType;
    if constexpr (requires { B::poll_flushes_submissions; })
      return static_cast<bool>(B::poll_flushes_submissions);
    else
      return false;
  }

  /** @brief 在给定输出容量与等待预算内消费一批事件，保留后续未消费事件。 */
  int poll(this Derived& self,
           std::span<backend_event_t> out,
           std::optional<int> timeout) noexcept {
    return self.object().poll(out, timeout);
  }

  /** @brief ACK 不代替原业务完成，后端始终收到完整代际及稳定 request。 */
  void request_cancel(this Derived& self, backend_operation_t op) noexcept {
    self.object().request_cancel(op);
  }

  /** @brief 通过独立控制通知唤醒底层等待，处理已发布的工作。 */
  void wake(this const auto& self) noexcept { self.object().wake(); }

  /** @brief 停止接受新业务，按停止策略取消或保留已接受请求并启动排空。 */
  void begin_shutdown(this Derived& self) noexcept { self.object().begin_shutdown(); }

  /** @brief 进入真实排空；返回值不授予释放未知内核借用的权限。 */
  bool begin_failure(this Derived& self, int error) noexcept {
    if constexpr (requires { self.object().begin_failure(error); })
      return self.object().begin_failure(error);
    else {
      self.object().begin_shutdown();
      return !self.native();
    }
  }

  /** @brief 已知永久故障的首个正错误码；无故障返回零。 */
  int failure_error(this const Derived& self) noexcept {
    if constexpr (requires { self.object().failure_error(); })
      return self.object().failure_error();
    else
      return 0;
  }

  /** @brief 检查执行、内核引用和完成责任是否均已归还。 */
  bool quiescent(this const auto& self) noexcept { return self.object().quiescent(); }

  /** @brief 查询具体后端是否直接提供原生异步提交与完成。 */
  bool native(this const auto&) noexcept { return Derived::BackendType::native_proactor; }

  /** @brief 查询初始化时固定的原生能力，避免普通请求热路径重复探测平台。 */
  bool supports(this const auto& self, std::uint32_t kind) noexcept {
    return self.object().supports(kind);
  }

  /** @brief 返回实际后端用于诊断的静态名称。 */
  const char* name(this const auto& self) noexcept { return self.object().name(); }

  /** @brief 读取后端累计的提交、完成和控制事件统计。 */
  backend_statistics_t statistics(this const auto& self) noexcept {
    return self.object().statistics();
  }
};

/** @brief 原生完成后端的静态封装。 */
template <class B>
class BasicBackendBox : public BackendApi<BasicBackendBox<B>> {
 public:
  using BackendType = B; /**< 编译期选定的具体后端类型，转发时保留静态分派。 */

  /** @brief 构造原生完成后端的静态封装。 */
  explicit BasicBackendBox(std::unique_ptr<B> object) noexcept
    requires backend_implementation<B>
      : object_(std::move(object)) {}

  /** @brief 移动构造原生完成后端的静态封装。 */
  BasicBackendBox(BasicBackendBox&&) noexcept = default;
  /** @brief 禁止移动赋值。 */
  BasicBackendBox& operator=(BasicBackendBox&&) = delete;
  /** @brief 禁止复制构造原生完成后端的静态封装。 */
  BasicBackendBox(const BasicBackendBox&) = delete;
  /** @brief 禁止复制赋值。 */
  BasicBackendBox& operator=(const BasicBackendBox&) = delete;
  /** @brief 销毁原生完成后端的静态封装。 */
  ~BasicBackendBox() = default;

 private:
  friend class BackendApi<BasicBackendBox<B>>;

  /** @brief 持有后端的 const 句柄仍允许跨线程 wake；const 不改变后端的通知状态约定。 */
  B& object() const noexcept { return *object_; }

  std::unique_ptr<B> object_; /**< 唯一拥有的具体后端或反应器对象，静态转发不额外擦除类型。 */
};

}  // namespace faio::io::detail
