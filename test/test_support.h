#ifndef KNET_TEST_SUPPORT_H_
#define KNET_TEST_SUPPORT_H_

#include <expected>
#include <iostream>
#include <source_location>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace knet_test {

class failure : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

inline std::string format_location(std::string_view expression,
                                   std::source_location location) {
  std::ostringstream out;
  out << location.file_name() << ':' << location.line()
      << " (condition: " << expression << ')';
  return out.str();
}

[[noreturn]] inline void fail(
    std::string_view message, std::string_view expression,
    std::source_location location = std::source_location::current()) {
  throw failure(std::string(message) + "\n  " +
                format_location(expression, location));
}

inline void check(
    bool condition, std::string_view expression,
    std::source_location location = std::source_location::current()) {
  if (!condition) fail("condition is false", expression, location);
}

template <typename Lhs, typename Rhs>
void check_eq(const Lhs& lhs, const Rhs& rhs, std::string_view expression,
              std::source_location location = std::source_location::current()) {
  if (!(lhs == rhs)) fail("values are not equal", expression, location);
}

inline void require_ok(
    const std::error_code& error, std::string_view expression,
    std::source_location location = std::source_location::current()) {
  if (error) {
    std::ostringstream message;
    message << "expected success, got " << error.value() << " ("
            << error.category().name() << "): " << error.message();
    fail(message.str(), expression, location);
  }
}

inline void require_generic_error(
    const std::error_code& error, std::string_view expression,
    std::source_location location = std::source_location::current()) {
  if (!error) fail("expected an error, got success", expression, location);
  if (error.category() != std::generic_category()) {
    std::ostringstream message;
    message << "expected std::generic_category, got "
            << error.category().name();
    fail(message.str(), expression, location);
  }
}

template <typename T>
void require_ok(
    const std::expected<T, std::error_code>& result,
    std::string_view expression,
    std::source_location location = std::source_location::current()) {
  if (!result) {
    std::ostringstream message;
    message << "expected success, got " << result.error().value() << " ("
            << result.error().category().name()
            << "): " << result.error().message();
    fail(message.str(), expression, location);
  }
}

template <typename T>
T require_value(
    std::expected<T, std::error_code> result, std::string_view expression,
    std::source_location location = std::source_location::current()) {
  if (!result) {
    std::ostringstream message;
    message << "expected a value, got " << result.error().value() << " ("
            << result.error().category().name()
            << "): " << result.error().message();
    fail(message.str(), expression, location);
  }
  return std::move(*result);
}

template <typename T>
std::error_code require_error(
    const std::expected<T, std::error_code>& result,
    std::string_view expression,
    std::source_location location = std::source_location::current()) {
  if (result) fail("expected an error, got a value", expression, location);
  return result.error();
}

template <typename Function>
void require_system_error(
    Function&& function, std::error_code expected, std::string_view expression,
    std::source_location location = std::source_location::current()) {
  try {
    std::forward<Function>(function)();
  } catch (const std::system_error& error) {
    if (error.code() != expected) {
      std::ostringstream message;
      message << "wrong system_error code: expected " << expected.value()
              << " (" << expected.category().name() << "), got "
              << error.code().value() << " (" << error.code().category().name()
              << "): " << error.code().message();
      fail(message.str(), expression, location);
    }
    return;
  } catch (const std::exception& error) {
    fail(std::string("wrong exception type: ") + error.what(), expression,
         location);
  }
  fail("operation did not throw", expression, location);
}

template <typename Exception, typename Function>
void require_throws(
    Function&& function, std::string_view expression,
    std::source_location location = std::source_location::current()) {
  try {
    std::forward<Function>(function)();
  } catch (const Exception&) {
    return;
  } catch (const std::exception& error) {
    fail(std::string("wrong exception type: ") + error.what(), expression,
         location);
  }
  fail("operation did not throw", expression, location);
}

struct test_case {
  std::string_view name;
  void (*run)();
};

inline int run_tests(std::initializer_list<test_case> tests) {
  int failed = 0;
  int passed = 0;

  for (const auto& test : tests) {
    try {
      test.run();
      std::cout << "[PASS] " << test.name << '\n' << std::flush;
      ++passed;
    } catch (const std::exception& error) {
      std::cerr << "[FAIL] " << test.name << ": " << error.what() << '\n'
                << std::flush;
      ++failed;
    } catch (...) {
      std::cerr << "[FAIL] " << test.name << ": unknown exception\n"
                << std::flush;
      ++failed;
    }
  }

  std::cout << passed << " passed, " << failed << " failed\n" << std::flush;
  return failed == 0 ? 0 : 1;
}

}  // namespace knet_test

#define REQUIRE(condition)                                     \
  ::knet_test::check(static_cast<bool>(condition), #condition, \
                     std::source_location::current())

#define REQUIRE_FALSE(condition)                                \
  ::knet_test::check(!static_cast<bool>(condition), #condition, \
                     std::source_location::current())

#define REQUIRE_EQ(lhs, rhs)                            \
  ::knet_test::check_eq((lhs), (rhs), #lhs " == " #rhs, \
                        std::source_location::current())

#define REQUIRE_NE(lhs, rhs)                              \
  ::knet_test::check(!((lhs) == (rhs)), #lhs " != " #rhs, \
                     std::source_location::current())

#define REQUIRE_OK(expression)                       \
  ::knet_test::require_ok((expression), #expression, \
                          std::source_location::current())

#define REQUIRE_GENERIC_ERROR(expression)                       \
  ::knet_test::require_generic_error((expression), #expression, \
                                     std::source_location::current())

#define REQUIRE_VALUE(expression)                       \
  ::knet_test::require_value((expression), #expression, \
                             std::source_location::current())

#define REQUIRE_ERROR(expression)                       \
  ::knet_test::require_error((expression), #expression, \
                             std::source_location::current())

#define REQUIRE_SYSTEM_ERROR(expression, expected)                           \
  ::knet_test::require_system_error([&] { (void)(expression); }, (expected), \
                                    #expression,                             \
                                    std::source_location::current())

#define REQUIRE_THROWS_AS(expression, Exception)                      \
  ::knet_test::require_throws<Exception>([&] { (void)(expression); }, \
                                         #expression,                 \
                                         std::source_location::current())

#endif  // KNET_TEST_SUPPORT_H_
