// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// assert() for the tests. It is active in every build type, runs the registered cleanups before it
// exits, and prints both sides of a failed comparison:
//
//   Assertion failed: item.quantity == 5 at tests/bom/BomProjectTests.cpp:41 (in test bom/BuildTakesParts)
//     left:  3
//     right: 5
//
// Only the outermost comparison is shown, so write one check per assert: a && chain says neither
// which half failed nor what the values were.
//
// How it works: `assert(a == b)` becomes `AssertStart{} <= a == b`. C++ reads that as
// `(AssertStart{} <= a) == b`, so the first step can remember a and the second one sees both.
#pragma once

#include <cstddef>
#include <filesystem>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace inventatory_test {

[[noreturn]] void testAssertionFailed(const char* expression, const std::string& values, const char* file, int line);

template <typename T, typename = void>
struct IsPrintable : std::false_type {};
template <typename T>
struct IsPrintable<T, std::void_t<decltype(std::declval<std::ostream&>() << std::declval<const T&>())>>
    : std::true_type {};

template <typename T, typename = void>
struct IsList : std::false_type {};
template <typename T>
struct IsList<T, std::void_t<decltype(std::begin(std::declval<const T&>()), std::end(std::declval<const T&>()))>>
    : std::true_type {};

inline std::string quotedText(std::string_view text) {
  constexpr std::size_t kMostShown = 2000;
  std::ostringstream out;
  out << '"';
  for (const char ch : text.substr(0, kMostShown)) {
    const auto byte = static_cast<unsigned char>(ch);
    if (ch == '\n') out << "\\n";
    else if (byte < 0x20 || byte == 0x7F) out << "\\x" << "0123456789abcdef"[byte >> 4U] << "0123456789abcdef"[byte & 15U];
    else out << ch;
  }
  out << '"';
  if (text.size() > kMostShown) out << "... (" << text.size() << " bytes)";
  return out.str();
}

template <typename T>
std::string shownValue(const T& value) {
  if constexpr (std::is_same_v<T, bool>) {
    return value ? "true" : "false";
  } else if constexpr (std::is_same_v<T, std::nullptr_t>) {
    return "nullptr";
  } else if constexpr (std::is_same_v<T, std::filesystem::path>) {
    return quotedText(value.u8string());
  } else if constexpr (std::is_same_v<T, const char*> || std::is_same_v<T, char*>) {
    return value == nullptr ? "nullptr" : quotedText(value);
  } else if constexpr (std::is_convertible_v<const T&, std::string_view>) {
    return quotedText(value);
  } else if constexpr (std::is_enum_v<T>) {
    return "enum value " + std::to_string(static_cast<long long>(value));
  } else if constexpr (std::is_same_v<T, signed char> || std::is_same_v<T, unsigned char>) {
    return std::to_string(static_cast<int>(value));
  } else if constexpr (IsList<T>::value) {
    std::string text = "{";
    for (const auto& entry : value) text += (text.size() > 1U ? ", " : "") + shownValue(entry);
    return text + "}";
  } else if constexpr (IsPrintable<T>::value) {
    std::ostringstream out;
    out.precision(17);
    out << value;
    return out.str();
  } else {
    return "(no text for this type)";
  }
}

template <typename T>
std::string shownValue(const std::optional<T>& value) {
  return value.has_value() ? shownValue(*value) : "nothing";
}
template <typename First, typename Second>
std::string shownValue(const std::pair<First, Second>& value) {
  return "(" + shownValue(value.first) + ", " + shownValue(value.second) + ")";
}
inline std::string shownValue(std::nullopt_t) { return "nothing"; }

struct AssertResult {
  bool passed = false;
  std::string values;
  explicit operator bool() const { return passed; }
};

// The tests compare counts with plain numbers everywhere.
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4018 4389)
#endif

template <typename Left>
class AssertLeft {
 public:
  explicit AssertLeft(const Left& left) : left_(left) {}

  template <typename Right>
  AssertResult operator==(const Right& right) const { return result(static_cast<bool>(left_ == right), right); }
  template <typename Right>
  AssertResult operator!=(const Right& right) const { return result(static_cast<bool>(left_ != right), right); }
  template <typename Right>
  AssertResult operator<(const Right& right) const { return result(static_cast<bool>(left_ < right), right); }
  template <typename Right>
  AssertResult operator<=(const Right& right) const { return result(static_cast<bool>(left_ <= right), right); }
  template <typename Right>
  AssertResult operator>(const Right& right) const { return result(static_cast<bool>(left_ > right), right); }
  template <typename Right>
  AssertResult operator>=(const Right& right) const { return result(static_cast<bool>(left_ >= right), right); }

  explicit operator bool() const { return static_cast<bool>(left_); }

 private:
  template <typename Right>
  AssertResult result(bool passed, const Right& right) const {
    if (passed) return {true, {}};
    return {false, "\n  left:  " + shownValue(left_) + "\n  right: " + shownValue(right)};
  }

  const Left& left_;
};

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

struct AssertStart {
  template <typename Left>
  AssertLeft<Left> operator<=(const Left& left) const { return AssertLeft<Left>(left); }
};

inline AssertResult assertResult(AssertResult result) { return result; }
template <typename Left>
AssertResult assertResult(const AssertLeft<Left>& value) { return {static_cast<bool>(value), {}}; }
inline AssertResult assertResult(bool passed) { return {passed, {}}; }

}  // namespace inventatory_test

// It exits rather than throws: code under test catches exceptions from hooks and callbacks and
// would swallow the failure.
#undef assert
#define assert(...)                                                                                          \
  do {                                                                                                       \
    if (const ::inventatory_test::AssertResult assertion =                                                   \
            ::inventatory_test::assertResult(::inventatory_test::AssertStart{} <= __VA_ARGS__);              \
        !assertion.passed) {                                                                                 \
      ::inventatory_test::testAssertionFailed(#__VA_ARGS__, assertion.values, __FILE__, __LINE__);           \
    }                                                                                                        \
  } while (false)
