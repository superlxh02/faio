/**
 * @file faio/detail/common/match.hpp
 * @brief Expected、optional、variant 和普通值的有序模式匹配。
 */
#ifndef FAIO_DETAIL_COMMON_MATCH_HPP
#define FAIO_DETAIL_COMMON_MATCH_HPP

#include <concepts>
#include <cstddef>
#include <expected>
#include <functional>
#include <optional>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

namespace faio::detail::match_detail {
enum class SubjectKind { VALUE, EXPECTED, OPTIONAL_VALUE, VARIANT };
enum class ArmKind { OK, ERR, SOME, NONE, TYPE, INDEX, VALUE, GUARD, OTHERWISE };

struct no_guard_t {};

struct no_pattern_t {};

template <class T>
struct type_pattern_t {
  using type = T;
};

template <class T>
struct subject_traits_t {
  static constexpr auto kind = SubjectKind::VALUE;
  static constexpr std::size_t branches = 1;
};

template <class T, class E>
struct subject_traits_t<std::expected<T, E>> {
  static constexpr auto kind = SubjectKind::EXPECTED;
  static constexpr std::size_t branches = 2;
};

template <class T>
struct subject_traits_t<std::optional<T>> {
  static constexpr auto kind = SubjectKind::OPTIONAL_VALUE;
  static constexpr std::size_t branches = 2;
};

template <class... T>
struct subject_traits_t<std::variant<T...>> {
  static constexpr auto kind = SubjectKind::VARIANT;
  static constexpr std::size_t branches = sizeof...(T);
};

template <ArmKind Kind,
          class Function,
          class Pattern = no_pattern_t,
          class Guard = no_guard_t,
          std::size_t Index = 0>
struct arm_t {
  static constexpr auto kind = Kind;
  static constexpr auto index = Index;
  static constexpr bool guarded = !std::same_as<Guard, no_guard_t>;
  using PatternType = Pattern;

  [[no_unique_address]] Function function_;
  [[no_unique_address]] Pattern pattern_;
  [[no_unique_address]] Guard guard_;
};

template <class T>
inline constexpr bool is_arm = false;

template <ArmKind Kind, class Function, class Pattern, class Guard, std::size_t Index>
inline constexpr bool is_arm<arm_t<Kind, Function, Pattern, Guard, Index>> = true;

template <SubjectKind Kind, std::size_t Branch, class Subject, class Payload = void>
struct context_t {
  static constexpr auto kind = Kind;
  static constexpr auto branch = Branch;
  using SubjectType = Subject;
  using PayloadType = Payload;

  Subject&& subject_;
  Payload&& payload_;
};

template <SubjectKind Kind, std::size_t Branch, class Subject>
struct context_t<Kind, Branch, Subject, void> {
  static constexpr auto kind = Kind;
  static constexpr auto branch = Branch;
  using SubjectType = Subject;
  using PayloadType = void;

  Subject&& subject_;
};

template <std::size_t Branch, class Subject>
constexpr auto make_context(Subject&& subject) {
  constexpr auto kind = subject_traits_t<std::remove_cvref_t<Subject>>::kind;
  if constexpr (kind == SubjectKind::EXPECTED) {
    if constexpr (Branch == 0) {
      if constexpr (std::is_void_v<typename std::remove_cvref_t<Subject>::value_type>)
        return context_t<kind, Branch, Subject>{std::forward<Subject>(subject)};
      else
        return context_t<kind, Branch, Subject, decltype(*std::forward<Subject>(subject))>{
            std::forward<Subject>(subject), *std::forward<Subject>(subject)};
    } else {
      return context_t<kind, Branch, Subject, decltype(std::forward<Subject>(subject).error())>{
          std::forward<Subject>(subject), std::forward<Subject>(subject).error()};
    }
  } else if constexpr (kind == SubjectKind::OPTIONAL_VALUE) {
    if constexpr (Branch == 0)
      return context_t<kind, Branch, Subject, decltype(*std::forward<Subject>(subject))>{
          std::forward<Subject>(subject), *std::forward<Subject>(subject)};
    else
      return context_t<kind, Branch, Subject>{std::forward<Subject>(subject)};
  } else if constexpr (kind == SubjectKind::VARIANT) {
    return context_t<kind,
                     Branch,
                     Subject,
                     decltype(std::get<Branch>(std::forward<Subject>(subject)))>{
        std::forward<Subject>(subject), std::get<Branch>(std::forward<Subject>(subject))};
  } else {
    return context_t<kind, Branch, Subject>{std::forward<Subject>(subject)};
  }
}

template <class Context, class T, std::size_t... Indices>
consteval bool applicable_type(std::index_sequence<Indices...>) {
  using VariantType = std::remove_cvref_t<typename Context::SubjectType>;
  return (
      (std::same_as<T, std::variant_alternative_t<Indices, VariantType>>
       && std::same_as<typename Context::PayloadType,
                       decltype(std::get<Indices>(std::declval<typename Context::SubjectType>()))>
       && (Context::branch == std::variant_npos || Context::branch == Indices))
      || ...);
}

template <class T, class Subject, std::size_t... Indices>
constexpr bool holds_type_index(const Subject& subject, std::index_sequence<Indices...>) {
  using VariantType = std::remove_cvref_t<Subject>;
  return ((std::same_as<T, std::variant_alternative_t<Indices, VariantType>>
           && subject.index() == Indices)
          || ...);
}

template <class Context, class Arm>
consteval bool applicable() {
  using Pattern = std::remove_cvref_t<Arm>;
  constexpr auto kind = Pattern::kind;
  if constexpr (kind == ArmKind::OK || kind == ArmKind::ERR)
    return Context::kind == SubjectKind::EXPECTED
           && Context::branch == (kind == ArmKind::OK ? 0 : 1);
  else if constexpr (kind == ArmKind::SOME || kind == ArmKind::NONE)
    return Context::kind == SubjectKind::OPTIONAL_VALUE
           && Context::branch == (kind == ArmKind::SOME ? 0 : 1);
  else if constexpr (kind == ArmKind::TYPE) {
    if constexpr (Context::kind != SubjectKind::VARIANT)
      return false;
    else
      return match_detail::applicable_type<Context, typename Pattern::PatternType::type>(
          std::make_index_sequence<
              std::variant_size_v<std::remove_cvref_t<typename Context::SubjectType>>>{});
  } else if constexpr (kind == ArmKind::INDEX) {
    if constexpr (Context::kind != SubjectKind::VARIANT)
      return false;
    else if constexpr (Pattern::index
                       >= std::variant_size_v<std::remove_cvref_t<typename Context::SubjectType>>)
      return false;
    else
      return (Context::branch == std::variant_npos || Context::branch == Pattern::index)
             && std::same_as<typename Context::PayloadType,
                             decltype(std::get<Pattern::index>(
                                 std::declval<typename Context::SubjectType>()))>;
  } else
    return true;
}

template <class Context, class Arm>
inline constexpr bool covers = applicable<Context, Arm>() && !std::remove_cvref_t<Arm>::guarded
                               && (std::remove_cvref_t<Arm>::kind != ArmKind::VALUE
                                   && std::remove_cvref_t<Arm>::kind != ArmKind::GUARD);

template <class Function, class Argument>
constexpr decltype(auto) invoke(Function&& function, Argument&& argument) {
  if constexpr (std::invocable<Function, Argument>)
    return std::invoke(std::forward<Function>(function), std::forward<Argument>(argument));
  else {
    static_assert(std::invocable<Function>,
                  "faio::match handler must accept its matched value or no arguments");
    return std::invoke(std::forward<Function>(function));
  }
}

template <class Context, class Arm>
constexpr decltype(auto) invoke_handler(Context& selected, Arm&& selected_arm) {
  constexpr auto kind = std::remove_cvref_t<Arm>::kind;
  auto&& function = std::forward<Arm>(selected_arm).function_;
  if constexpr (kind == ArmKind::OTHERWISE || kind == ArmKind::GUARD || kind == ArmKind::VALUE)
    return match_detail::invoke(std::forward<decltype(function)>(function),
                                std::forward<typename Context::SubjectType>(selected.subject_));
  else if constexpr (std::is_void_v<typename Context::PayloadType>) {
    static_assert(std::invocable<decltype(function)>,
                  "faio::match none/Expected<void> handler must accept no arguments");
    return std::invoke(std::forward<decltype(function)>(function));
  } else
    return match_detail::invoke(std::forward<decltype(function)>(function),
                                std::forward<typename Context::PayloadType>(selected.payload_));
}

template <class Function, class Argument>
constexpr bool invoke_guard(Function&& function, const Argument& argument) {
  static_assert(
      std::is_invocable_r_v<bool, Function, const Argument&>,
      "faio::match guard must accept a const reference and return a bool-convertible value");
  return static_cast<bool>(std::invoke(std::forward<Function>(function), argument));
}

template <class Left, class Right>
constexpr bool values_equal(const Left& left, const Right& right) {
  if constexpr (std::convertible_to<const Left&, std::string_view>
                && std::convertible_to<const Right&, std::string_view>) {
    if constexpr (std::is_pointer_v<Left>)
      if (!left) {
        if constexpr (std::is_pointer_v<Right>)
          return right == nullptr;
        else
          return false;
      }
    if constexpr (std::is_pointer_v<Right>)
      if (!right)
        return false;
    return std::string_view{left} == std::string_view{right};
  } else {
    static_assert(
        requires { static_cast<bool>(left == right); },
        "faio::case_ requires a value comparable with the match subject");
    return static_cast<bool>(left == right);
  }
}

template <class Context, class Arm>
constexpr bool accepts(Context& selected, Arm&& selected_arm) {
  using Pattern = std::remove_cvref_t<Arm>;
  constexpr auto kind = Pattern::kind;
  if constexpr (kind == ArmKind::INDEX)
    if (selected.subject_.index() != Pattern::index)
      return false;
  if constexpr (kind == ArmKind::TYPE)
    if (!match_detail::holds_type_index<typename Pattern::PatternType::type>(
            selected.subject_,
            std::make_index_sequence<
                std::variant_size_v<std::remove_cvref_t<typename Context::SubjectType>>>{}))
      return false;
  if constexpr (kind == ArmKind::VALUE)
    if (!match_detail::values_equal(std::as_const(selected.subject_),
                                    std::as_const(selected_arm.pattern_)))
      return false;
  if constexpr (kind == ArmKind::GUARD)
    return match_detail::invoke_guard(std::forward<Arm>(selected_arm).pattern_, selected.subject_);
  else if constexpr (!Pattern::guarded)
    return true;
  else if constexpr (std::is_void_v<typename Context::PayloadType>) {
    static_assert(std::is_invocable_r_v<bool, decltype((std::forward<Arm>(selected_arm).guard_))>,
                  "faio::match guard for a valueless branch must accept no arguments");
    return static_cast<bool>(std::invoke(std::forward<Arm>(selected_arm).guard_));
  } else
    return match_detail::invoke_guard(std::forward<Arm>(selected_arm).guard_, selected.payload_);
}

template <class... T>
struct type_list_t {};

template <class... Lists>
struct concatenate_t;

template <>
struct concatenate_t<> {
  using type = type_list_t<>;
};

template <class... T>
struct concatenate_t<type_list_t<T...>> {
  using type = type_list_t<T...>;
};

template <class... Left, class... Right, class... Rest>
struct concatenate_t<type_list_t<Left...>, type_list_t<Right...>, Rest...>
    : concatenate_t<type_list_t<Left..., Right...>, Rest...> {};

template <class Context, class Arm, bool = applicable<Context, Arm>()>
struct arm_result_t {
  using type = type_list_t<>;
};

template <class Context, class Arm>
struct arm_result_t<Context, Arm, true> {
  using type = type_list_t<decltype(match_detail::invoke_handler(std::declval<Context&>(),
                                                                 std::declval<Arm>()))>;
};

template <class Subject, class Indices, class... Arms>
struct analysis_t;

template <class Subject, std::size_t... Branches, class... Arms>
struct analysis_t<Subject, std::index_sequence<Branches...>, Arms...> {
  template <std::size_t Branch>
  using BranchContext = decltype(match_detail::make_context<Branch>(std::declval<Subject>()));

  template <std::size_t Branch>
  static constexpr bool covered = (covers<BranchContext<Branch>, Arms> || ...);

  template <class Arm>
  static constexpr bool useful = (applicable<BranchContext<Branches>, Arm>() || ...);

  template <std::size_t Branch>
  using BranchResults =
      typename concatenate_t<typename arm_result_t<BranchContext<Branch>, Arms>::type...>::type;

  static constexpr bool exhaustive = (covered<Branches> && ...);
  static constexpr bool all_useful = (useful<Arms> && ...);
  using Results = typename concatenate_t<BranchResults<Branches>...>::type;
};

template <class List>
struct result_type_t;

template <>
struct result_type_t<type_list_t<>> {
  using type = void;
  static constexpr bool consistent = true;
};

template <class First, class... Rest>
struct result_type_t<type_list_t<First, Rest...>> {
  using type = First;
  static constexpr bool consistent = (std::same_as<First, Rest> && ...);
};

template <class Result, std::size_t Index = 0, class Context, class Arms>
constexpr Result dispatch(Context& selected, Arms&& arms) {
  if constexpr (Index == std::tuple_size_v<std::remove_cvref_t<Arms>>)
    std::unreachable();
  else {
    auto&& selected_arm = std::get<Index>(std::forward<Arms>(arms));
    if constexpr (applicable<Context, decltype(selected_arm)>())
      if (match_detail::accepts(selected, std::forward<decltype(selected_arm)>(selected_arm)))
        return match_detail::invoke_handler(selected,
                                            std::forward<decltype(selected_arm)>(selected_arm));
    return match_detail::dispatch<Result, Index + 1>(selected, std::forward<Arms>(arms));
  }
}

template <ArmKind Kind, class Function, class Guard = no_guard_t>
constexpr auto make_arm(Function&& function, Guard&& guard = {}) {
  return arm_t<Kind, std::decay_t<Function>, no_pattern_t, std::decay_t<Guard>>{
      std::forward<Function>(function), {}, std::forward<Guard>(guard)};
}
}  // namespace faio::detail::match_detail

namespace faio {
/** @brief 匹配 Expected 的成功值；Expected<void> 使用无参处理函数。 */
template <class Function>
[[nodiscard]] constexpr auto ok(Function&& function) {
  return detail::match_detail::make_arm<detail::match_detail::ArmKind::OK>(
      std::forward<Function>(function));
}

/** @brief 守卫观察成功值，返回 true 后才把值交给处理函数。 */
template <class Guard, class Function>
[[nodiscard]] constexpr auto ok(Guard&& guard, Function&& function) {
  return detail::match_detail::make_arm<detail::match_detail::ArmKind::OK>(
      std::forward<Function>(function), std::forward<Guard>(guard));
}

/** @brief 匹配 Expected 的错误值。 */
template <class Function>
[[nodiscard]] constexpr auto err(Function&& function) {
  return detail::match_detail::make_arm<detail::match_detail::ArmKind::ERR>(
      std::forward<Function>(function));
}

/** @brief 仅在错误值通过守卫时执行处理函数。 */
template <class Guard, class Function>
[[nodiscard]] constexpr auto err(Guard&& guard, Function&& function) {
  return detail::match_detail::make_arm<detail::match_detail::ArmKind::ERR>(
      std::forward<Function>(function), std::forward<Guard>(guard));
}

/** @brief 匹配 optional 中存在的值。 */
template <class Function>
[[nodiscard]] constexpr auto some(Function&& function) {
  return detail::match_detail::make_arm<detail::match_detail::ArmKind::SOME>(
      std::forward<Function>(function));
}

/** @brief 仅在 optional 的值通过守卫时执行处理函数。 */
template <class Guard, class Function>
[[nodiscard]] constexpr auto some(Guard&& guard, Function&& function) {
  return detail::match_detail::make_arm<detail::match_detail::ArmKind::SOME>(
      std::forward<Function>(function), std::forward<Guard>(guard));
}

/** @brief 匹配空 optional，调用无参处理函数。 */
template <class Function>
[[nodiscard]] constexpr auto none(Function&& function) {
  return detail::match_detail::make_arm<detail::match_detail::ArmKind::NONE>(
      std::forward<Function>(function));
}

/** @brief 按 variant 声明的类型精确匹配，包括该类型的重复 alternative。 */
template <class T, class Function>
[[nodiscard]] constexpr auto type_case(Function&& function) {
  using namespace detail::match_detail;
  return arm_t<ArmKind::TYPE, std::decay_t<Function>, type_pattern_t<T>>{
      std::forward<Function>(function), {}, {}};
}

/** @brief 匹配 variant 中指定类型且通过守卫的值。 */
template <class T, class Guard, class Function>
[[nodiscard]] constexpr auto type_case(Guard&& guard, Function&& function) {
  using namespace detail::match_detail;
  return arm_t<ArmKind::TYPE, std::decay_t<Function>, type_pattern_t<T>, std::decay_t<Guard>>{
      std::forward<Function>(function), {}, std::forward<Guard>(guard)};
}

/** @brief 按 variant alternative 的位置匹配，可区分重复类型。 */
template <std::size_t Index, class Function>
[[nodiscard]] constexpr auto index_case(Function&& function) {
  using namespace detail::match_detail;
  return arm_t<ArmKind::INDEX, std::decay_t<Function>, no_pattern_t, no_guard_t, Index>{
      std::forward<Function>(function), {}, {}};
}

/** @brief 按 variant 的位置和守卫匹配。 */
template <std::size_t Index, class Guard, class Function>
[[nodiscard]] constexpr auto index_case(Guard&& guard, Function&& function) {
  using namespace detail::match_detail;
  return arm_t<ArmKind::INDEX, std::decay_t<Function>, no_pattern_t, std::decay_t<Guard>, Index>{
      std::forward<Function>(function), {}, std::forward<Guard>(guard)};
}

/** @brief 匹配相等的普通值；窄字符串按文本比较，处理函数可接收原值或无参数。 */
template <class Value, class Function>
[[nodiscard]] constexpr auto case_(Value&& value, Function&& function) {
  using namespace detail::match_detail;
  return arm_t<ArmKind::VALUE, std::decay_t<Function>, std::decay_t<Value>>{
      std::forward<Function>(function), std::forward<Value>(value), {}};
}

/** @brief 守卫以 const 引用观察完整输入，成立后执行处理函数。 */
template <class Guard, class Function>
[[nodiscard]] constexpr auto when(Guard&& guard, Function&& function) {
  using namespace detail::match_detail;
  return arm_t<ArmKind::GUARD, std::decay_t<Function>, std::decay_t<Guard>>{
      std::forward<Function>(function), std::forward<Guard>(guard), {}};
}

/** @brief 无条件兜底；处理函数可接收完整输入或不接收参数。 */
template <class Function>
[[nodiscard]] constexpr auto otherwise(Function&& function) {
  return detail::match_detail::make_arm<detail::match_detail::ArmKind::OTHERWISE>(
      std::forward<Function>(function));
}

/**
 * @brief 按顺序执行首个匹配分支，保留输入的引用和移动语义。
 * @details Expected、optional 和 variant 必须由无守卫分支或 otherwise 穷尽覆盖。
 * 普通值需要 otherwise。所有适用分支的返回类型必须完全一致，包括 void 和引用。
 * 守卫只观察 const 借用；只有选中分支才会把原始值类别传给处理函数。
 * variant 的空异常状态按 std::visit 规则抛出 bad_variant_access。
 */
template <class Subject, class... Arms>
constexpr decltype(auto) match(Subject&& subject, Arms&&... arms) {
  using namespace detail::match_detail;
  static_assert(sizeof...(Arms) != 0, "faio::match requires at least one pattern arm");
  if constexpr (!(is_arm<std::remove_cvref_t<Arms>> && ...)) {
    static_assert(
        (is_arm<std::remove_cvref_t<Arms>> && ...),
        "faio::match expects arms built with ok/err/some/none/type_case/index_case/case_/when/otherwise");
  } else {
    using Traits = subject_traits_t<std::remove_cvref_t<Subject>>;
    using Checked = analysis_t<Subject&&, std::make_index_sequence<Traits::branches>, Arms&&...>;
    static_assert(Checked::all_useful, "faio::match contains an arm incompatible with its subject");
    static_assert(Checked::exhaustive,
                  "faio::match must cover every state with an unguarded arm or otherwise");
    using Results = result_type_t<typename Checked::Results>;
    static_assert(
        Results::consistent,
        "faio::match handlers must return exactly the same type (including references/void)");
    using Result = typename Results::type;
    auto handlers = std::forward_as_tuple(std::forward<Arms>(arms)...);
    if constexpr (Traits::kind == SubjectKind::EXPECTED
                  || Traits::kind == SubjectKind::OPTIONAL_VALUE) {
      if (subject.has_value()) {
        auto selected = detail::match_detail::make_context<0>(std::forward<Subject>(subject));
        return detail::match_detail::dispatch<Result>(selected, std::move(handlers));
      }
      auto selected = detail::match_detail::make_context<1>(std::forward<Subject>(subject));
      return detail::match_detail::dispatch<Result>(selected, std::move(handlers));
    } else if constexpr (Traits::kind == SubjectKind::VARIANT) {
      return std::visit(
          [&](auto&& payload) -> Result {
            context_t<SubjectKind::VARIANT, std::variant_npos, Subject, decltype(payload)> selected{
                std::forward<Subject>(subject), std::forward<decltype(payload)>(payload)};
            return detail::match_detail::dispatch<Result>(selected, std::move(handlers));
          },
          std::forward<Subject>(subject));
    } else {
      auto selected = detail::match_detail::make_context<0>(std::forward<Subject>(subject));
      return detail::match_detail::dispatch<Result>(selected, std::move(handlers));
    }
  }
}
}  // namespace faio
#endif
