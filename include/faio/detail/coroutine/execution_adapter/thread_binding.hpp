/**
 * @file faio/detail/coroutine/execution_adapter/thread_binding.hpp
 * @brief execution 工作宿主的线程绑定扩展，不装配宿主实现。
 */
#pragma once

#if defined(FAIO_EXPERIMENTAL_HAS_EXECUTION) && FAIO_EXPERIMENTAL_HAS_EXECUTION
namespace faio::detail {
/** @brief 外部执行图的生命周期宿主。 */
class ExternalWorkHost;

/** @brief 执行线程与外部执行宿主的绑定。 */
class ExecutionHostBinding {
 public:
  /** @brief 取得关联的外部执行宿主。 */
  ExternalWorkHost* external_host() const noexcept { return external_host_; }

 protected:
  /** @brief 构造执行线程与外部执行宿主的绑定。 */
  explicit ExecutionHostBinding(ExternalWorkHost* host) noexcept : external_host_(host) {}

 private:
  ExternalWorkHost* external_host_{};
};

/** @brief 外部提交与执行宿主的绑定。 */
struct submission_host_binding_t {
  ExternalWorkHost* external_host_{};
};

/** @brief 取得指定静态执行上下文的宿主。 */
template <class ExecutionBindingType, class SubmissionBindingType>
ExternalWorkHost* execution_host_for(const ExecutionBindingType* execution,
                                     const SubmissionBindingType* submission) noexcept {
  return execution ? execution->external_host() : submission ? submission->external_host_ : nullptr;
}
}  // namespace faio::detail
#endif
