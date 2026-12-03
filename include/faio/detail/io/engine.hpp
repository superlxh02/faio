/**
 * @file faio/detail/io/engine.hpp
 * @brief IO 引擎拥有者。
 */
#pragma once
#include "faio/detail/coroutine/context/thread_context.hpp"
#include "faio/detail/io/core/driver_ref.hpp"
#if defined(_WIN32)
#include <expected>
#include <system_error>
#endif
namespace faio::io {
/**  @brief 平台无关的 owning 引擎；纯头文件，不要求具体 runtime 或调度器。 */
class IoEngine {
 public:
  /** @brief 构造 I/O 提交与驱动引擎。 */
  explicit IoEngine(engine_config_t config = {})
      : domain_(std::make_shared<detail::IoDomain>(std::move(config))) {}
#if defined(_WIN32)
  /**
   *  @brief 保留 Windows 旧入口的无异常工厂；成功时返回已初始化的 IOCP 引擎。
   * @param config 域槽、资源和隔离服务的有界配置。
   * @return 初始化成功且持有资源所有权的引擎；错误保留系统代码，不降级后端。
   */
  static std::expected<IoEngine, std::error_code> create(engine_config_t config = {}) noexcept {
    try {
      return IoEngine{std::move(config)};
    } catch (const std::system_error& error) {
      return std::unexpected{error.code()};
    } catch (const std::invalid_argument&) {
      return std::unexpected{std::make_error_code(std::errc::invalid_argument)};
    } catch (...) {
      return std::unexpected{std::make_error_code(std::errc::not_enough_memory)};
    }
  }
#endif
  /** @brief 禁止复制构造 I/O 提交与驱动引擎。 */
  IoEngine(const IoEngine&) = delete;

  /** @brief 禁止复制赋值。 */
  IoEngine& operator=(const IoEngine&) = delete;

  /** @brief 移动构造 I/O 提交与驱动引擎。 */
  IoEngine(IoEngine&&) = default;

  /** @brief 移动赋值。 */
  IoEngine& operator=(IoEngine&& other) noexcept {
    if (this != &other) {
      shutdown();
      domain_ = std::move(other.domain_);
    }
    return *this;
  }

  /** @brief 销毁 I/O 提交与驱动引擎。 */
  ~IoEngine() { shutdown(); }

  /** @brief 取得该对象关联的 I/O 上下文租约。 */
  IoContext context() const noexcept { return IoContext{domain_}; }

  /** @brief 返回永久驱动故障首因；并不声称未知原生访问已解除。 */
  int failure_error() const noexcept { return domain_ ? domain_->failure_error() : 0; }

  /** @brief 取得 I/O 事件驱动接口。 */
  IoDriverRef driver() const noexcept { return domain_ ? IoDriverRef{*domain_} : IoDriverRef{}; }

  /** @brief 按操作身份请求取消，已完成或失效身份没有副作用。 */
  void request_cancel(operation_token_t token,
                      CancelReason reason = CancelReason::USER) const noexcept {
    if (domain_)
      domain_->request_cancel(token, reason);
  }

  /** @brief 返回实际已初始化后端提供的能力快照。 */
  io_capabilities_t capabilities() const noexcept {
    return domain_ ? domain_->capabilities() : io_capabilities_t{};
  }

  /** @brief 读取后端累计的提交、完成和控制事件统计。 */
  detail::backend_statistics_t statistics() const noexcept {
    return domain_ ? domain_->statistics() : detail::backend_statistics_t{};
  }

  /** @brief 停止接受新业务，按停止策略取消或保留已接受请求并启动排空。 */
  void begin_shutdown(ShutdownPolicy policy = ShutdownPolicy::CANCEL_ALL) noexcept {
    if (domain_)
      domain_->begin_shutdown(policy);
  }

  /**
   * @brief 控制线程同步停止、排空并关闭服务。
   * @details 完成发布和执行服务回调只能请求 begin_shutdown，不能同步等待自身退出。
   */
  void shutdown() noexcept {
    if (domain_)
      domain_->shutdown();
  }

  /**  @brief 临时安装 IO TLS；仅提供默认上下文，资源永远保存独立归属 lease。 */
  class Binding {
   public:
    /** @brief 构造 I/O 驱动的作用域绑定。 */
    explicit Binding(const IoEngine& engine) noexcept
        : previous_(::faio::detail::current_thread_context().io_.domain_) {
      ::faio::detail::current_thread_context().io_.domain_ = engine.domain_.get();
    }

    /** @brief 销毁 I/O 驱动的作用域绑定。 */
    ~Binding() {
      if (auto* context = ::faio::detail::try_current_thread_context())
        context->io_.domain_ = previous_;
    }

    /** @brief 禁止复制构造 I/O 驱动的作用域绑定。 */
    Binding(const Binding&) = delete;

   private:
    detail::IoDomain* previous_; /**< 进入当前作用域前保存的线程绑定或任务上下文，析构时恢复。 */
  };

 private:
  std::shared_ptr<detail::IoDomain>
      domain_; /**< 共享持有所属 I/O 域，使其在取消回调和完成发布期间保持有效。 */
};
}  // namespace faio::io

#include "faio/detail/runtime/common/coroutine_integration.hpp"
