/**
 * @file faio/detail/coroutine/context/scheduling.hpp
 * @brief 在任务启动边界合并显式调度请求与父任务的有效约束。
 */
#pragma once

#include "faio/detail/coroutine/context/execution_binding.hpp"
#include "faio/detail/coroutine/scheduler/policy.hpp"
#include "faio/detail/coroutine/scheduler/resume_target.hpp"
#include "faio/detail/log/logger.hpp"
#include <stdexcept>

namespace faio::detail {
/** @brief 记录继承窃取策略冲突的诊断。 */
inline void warn_inherited_stealing_conflict() noexcept {
  try {
    faio::log::logger().warn(
        "task scheduling conflict: stealing requested=enabled inherited=disabled effective=disabled");
  } catch (...) {
  }
}

/** @brief 记录继承调度绑定冲突的诊断。 */
inline void warn_inherited_binding_conflict(const TaskSchedulingPolicy& inherited) noexcept {
  try {
    faio::log::logger().warn(
        "task scheduling conflict: bind_core requested=disabled inherited=enabled "
        "effective=enabled worker={} cpu={}",
        inherited.bound_worker_,
        inherited.bound_cpu_);
  } catch (...) {
  }
}

/** @brief 仅在首次启动时解析；后代可以收紧约束，请求放宽时发出警告并沿用父级约束。 */
template <class S>
TaskSchedulingPolicy resolve_task_scheduling(task_scheduling_options_t requested,
                                             TaskSchedulingPolicy inherited) {
  if (requested.bind_core_ == SchedulingSetting::ENABLED
      && requested.stealing_ == SchedulingSetting::ENABLED && !inherited.binds_core())
    throw std::logic_error("绑核任务不能同时显式允许窃取");

  auto effective = inherited;
  if (requested.stealing_ == SchedulingSetting::ENABLED) {
    if (inherited.no_stealing_ || inherited.binds_core())
      warn_inherited_stealing_conflict();
    else
      effective.no_stealing_ = false;
  } else if (requested.stealing_ == SchedulingSetting::DISABLED) {
    effective.no_stealing_ = true;
  }

  if (inherited.binds_core()) {
    if (requested.bind_core_ == SchedulingSetting::DISABLED)
      warn_inherited_binding_conflict(inherited);
    effective.no_stealing_ = true;
  } else if (requested.bind_core_ == SchedulingSetting::ENABLED) {
    effective.bound_worker_ = current_worker_id();
    effective.bound_cpu_ = current_bound_cpu();
    if (effective.bound_worker_ == no_worker_id || effective.bound_cpu_ < 0)
      throw std::logic_error("with_bind_core 需要已验证 CPU 亲和性的运行时 worker");
    effective.no_stealing_ = true;
  }

  if (effective.no_stealing_ || effective.binds_core()) {
    (void)BasicResumeTarget<S>{require_current_scheduler_for<S>(), effective};
  }
  return effective;
}
}  // namespace faio::detail
