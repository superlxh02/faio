/**
 * @file faio/detail/common/cancellation.hpp
 * @brief 取消异常及其处理策略。
 */
#ifndef FAIO_DETAIL_COMMON_CANCELLATION_HPP
#define FAIO_DETAIL_COMMON_CANCELLATION_HPP
#include <exception>

namespace faio {
/** @brief 等待操作响应 stop 请求时抛出；协程可显式捕获此异常并完成清理。 */
class OperationCancelled : public std::exception {
 public:
  /** @brief 取得异常说明。 */
  const char* what() const noexcept override;
};

// 类外 inline 定义使 GCC 模块提供取消异常的 RTTI，供只捕获该类型的导入方链接。
inline const char* OperationCancelled::what() const noexcept {
  return "协程等待操作已取消";
}
}  // namespace faio
#endif
