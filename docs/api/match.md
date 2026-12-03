# 模式匹配

[查看此模块的 Doxygen 逐项接口：签名、形参、返回值与重载 →](../../api/group__match.html)

`faio::match(value, arms...)` 按参数顺序执行第一个匹配的分支并返回结果。入口 `<faio/common/match.hpp>`，模块入口 `import faio.common;`。所有适用分支须返回完全一致的类型；缺少未带守卫的穷尽覆盖时在编译期报错。

## 接口

| 类别 | 接口 | 行为 |
| --- | --- | --- |
| 匹配入口 | `match(value, arms...)` | 同步求值；不分配内存、支持常量表达式，按输入值类别转发给选中分支 |
| `Expected` | `ok(fn)` / `err(fn)` | 匹配 `std::expected<T, E>` 或 `faio::Expected<T>` 成功与失败分支；`Expected<void>` 的 `ok` 回调无参数 |
| `optional` | `some(fn)` / `none(fn)` | 匹配 `std::optional<T>` 有值与空值分支 |
| `variant` | `type_case<T>(fn)` / `index_case<I>(fn)` | 按替代项类型或下标匹配 `std::variant<T...>`；`valueless_by_exception()` 时抛 `std::bad_variant_access` |
| 值与谓词 | `case_(value, fn)` / `when(predicate, fn)` | 与给定值相等或满足谓词时执行 |
| 谓词守卫 | `ok(pred, fn)` / `err(pred, fn)` / `some(pred, fn)` / `type_case<T>(pred, fn)` / `index_case<I>(pred, fn)` | 先匹配状态再以 const 借用校验谓词；不计入穷尽覆盖，须另配无守卫分支或 `otherwise` |
| 兜底 | `otherwise(fn)` | 匹配前面尚未命中的情况，回调可接收完整输入或无参数 |

示例见 [match.cpp](../../examples/common/match.cpp)，边界用例见 [test_common.cpp](../../tests/test_common.cpp)。
