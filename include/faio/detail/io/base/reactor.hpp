/**
 * @file faio/detail/io/base/reactor.hpp
 * @brief 就绪反应器。
 */
#pragma once
#include "faio/detail/io/traits/reactor.hpp"
#include <memory>
#include <utility>

namespace faio::io::detail {
/** @brief CRTP readiness 约定，显式对象参数直接调用具体 reactor。 */
template <class Derived>
class ReactorApi {
 protected:
  /** @brief 构造就绪反应器协议基类。 */
  ReactorApi() = default;
  /** @brief 销毁就绪反应器协议基类。 */
  ~ReactorApi() = default;

 public:
  /** @brief 登记长期资源及其事件 key；不接管原生句柄的所有权。 */
  int register_resource(this Derived& self, int fd, std::uint64_t key) noexcept {
    return self.object().register_resource(fd, key);
  }

  /** @brief 撤销资源登记而不关闭 fd；迟到事件仍须由上层按资源 key 过滤。 */
  void unregister_resource(this Derived& self, int fd) noexcept {
    self.object().unregister_resource(fd);
  }

  /** @brief 在给定输出容量与等待预算内消费一批事件，保留后续未消费事件。 */
  int poll(this Derived& self,
           std::span<readiness_event_t> out,
           std::optional<int> timeout) noexcept {
    return self.object().poll(out, timeout);
  }

  /** @brief 在具体 reactor 内直接生成调用方事件，映射器在编译期内联。 */
  template <class Event, class Map>
  int poll_into(this Derived& self,
                std::span<Event> out,
                std::optional<int> timeout,
                Map map) noexcept
    requires requires { self.object().poll_into(out, timeout, map); }
  {
    return self.object().poll_into(out, timeout, map);
  }

  /** @brief 通过独立控制通知唤醒底层等待，处理已发布的工作。 */
  void wake(this const auto& self) noexcept { self.object().wake(); }

  /** @brief 返回实际后端用于诊断的静态名称。 */
  const char* name(this const auto&) noexcept { return Derived::ReactorType::backend_name; }
};

/** @brief 就绪反应器的静态封装。 */
template <class R>
class BasicReactorBox : public ReactorApi<BasicReactorBox<R>> {
 public:
  using ReactorType = R; /**< 编译期选定的具体就绪反应器类型。 */

  /** @brief 构造就绪反应器的静态封装。 */
  explicit BasicReactorBox(std::unique_ptr<R> object) noexcept
    requires reactor_implementation<R>
      : object_(std::move(object)) {}

  /** @brief 移动构造就绪反应器的静态封装。 */
  BasicReactorBox(BasicReactorBox&&) noexcept = default;
  /** @brief 禁止移动赋值。 */
  BasicReactorBox& operator=(BasicReactorBox&&) = delete;
  /** @brief 禁止复制构造就绪反应器的静态封装。 */
  BasicReactorBox(const BasicReactorBox&) = delete;
  /** @brief 禁止复制赋值。 */
  BasicReactorBox& operator=(const BasicReactorBox&) = delete;
  /** @brief 销毁就绪反应器的静态封装。 */
  ~BasicReactorBox() = default;

 private:
  friend class ReactorApi<BasicReactorBox<R>>;

  /** @brief 访问包装器独占持有的具体实现，保留静态类型。 */
  R& object() const noexcept { return *object_; }

  std::unique_ptr<R> object_; /**< 唯一拥有的具体后端或反应器对象，静态转发不额外擦除类型。 */
};

}  // namespace faio::io::detail
