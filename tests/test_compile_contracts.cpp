/**
 * @file test_compile_contracts.cpp
 * @brief 端点字面量、模式覆盖和格式串的编译期契约。
 */
#ifndef FAIO_COMPILE_CASE
#error Define FAIO_COMPILE_CASE for one compile contract
#endif

#if FAIO_COMPILE_CASE <= 4
#include "faio/net/address.hpp"
#else
#include "faio/common/match.hpp"
#include <expected>
#include <optional>
#include <string>
#include <variant>
#if FAIO_COMPILE_CASE == 5 || FAIO_COMPILE_CASE >= 11
#include "faio/stdio/print.hpp"
#endif
#endif

void check_compile_contract() {
#if FAIO_COMPILE_CASE == 0
  (void)faio::net::endpoint::from_string("127.0.0.1:8080");
  (void)faio::net::endpoint::from_string("0.0.0.0:0");
  (void)faio::net::endpoint::from_string("255.255.255.255:65535");
  (void)faio::net::endpoint::from_string("[::]:0");
  (void)faio::net::endpoint::from_string("[::1]:8080");
  (void)faio::net::endpoint::from_string("[1:2:3:4:5:6:7:8]:65535");
  (void)faio::net::endpoint::from_string("[2001:db8::]:80");
  (void)faio::net::endpoint::from_string("[::ffff:192.0.2.1]:80");
  (void)faio::net::endpoint::from_string("[1:2:3:4:5:6:192.0.2.1]:80");
  (void)faio::net::endpoint::from_string("[fe80::1%3]:80");
#elif FAIO_COMPILE_CASE == 1
  (void)faio::net::endpoint::from_string("256.0.0.1:80");
#elif FAIO_COMPILE_CASE == 2
  (void)faio::net::endpoint::from_string("[1::2::3]:80");
#elif FAIO_COMPILE_CASE == 3
  (void)faio::net::endpoint::from_string("127.0.0.1:65536");
#elif FAIO_COMPILE_CASE == 4
  (void)faio::net::endpoint::from_string("127.0.0.1:80\0ignored");
#elif FAIO_COMPILE_CASE == 5
  constexpr std::expected<int, int> result{42};
  static_assert(faio::match(result, faio::ok([](int value) { return value; }), faio::err([](int) {
                              return 0;
                            }))
                == 42);
  constexpr std::optional<int> optional{7};
  static_assert(faio::match(optional, faio::some([](int value) { return value; }), faio::none([] {
                              return 0;
                            }))
                == 7);
  constexpr std::variant<int, int> indexed{std::in_place_index<1>, 42};
  static_assert(faio::match(indexed,
                            faio::index_case<0>([](int) { return 0; }),
                            faio::index_case<1>([](int value) { return value; }))
                == 42);
  (void)faio::stdio::print("value={:04d} optional={}", 42, optional);
  (void)faio::stdio::format("{}", result);
#elif FAIO_COMPILE_CASE == 6
  std::expected<int, int> result{42};
  (void)faio::match(result, faio::ok([](int value) { return value; }));
#elif FAIO_COMPILE_CASE == 7
  std::optional<int> value{42};
  (void)faio::match(
      value,
      faio::some([](int number) { return number > 0; }, [](int number) { return number; }),
      faio::none([] { return 0; }));
#elif FAIO_COMPILE_CASE == 8
  (void)faio::match(
      42, faio::when([](int number) { return number > 0; }, [](int number) { return number; }));
#elif FAIO_COMPILE_CASE == 9
  std::variant<int, std::string> value{42};
  (void)faio::match(value, faio::type_case<int>([](int number) { return number; }));
#elif FAIO_COMPILE_CASE == 10
  std::expected<int, int> result{42};
  (void)faio::match(result, faio::ok([](int) { return 42; }), faio::err([](int) { return 0.0; }));
#elif FAIO_COMPILE_CASE == 11
  (void)faio::stdio::print("{:d}", std::string{"text"});
#elif FAIO_COMPILE_CASE == 12
  (void)faio::stdio::print("{} {}", 42);
#else
#error Unknown compile contract
#endif
}
