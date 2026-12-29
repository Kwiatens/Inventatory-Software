// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// ASCII case mapping that never depends on the locale.
//
// std::tolower and std::toupper follow LC_CTYPE: in Turkish, Azerbaijani and other Turkic locales
// 'I' does not lower-case to 'i', so "Iout" would never match "iout". Parameter names, units and
// keywords are ASCII, so their case rules must be the same for every user. Bytes outside A-Z and
// a-z, UTF-8 included, pass through unchanged.
//
// tools/check_locale_safety.py rejects std::tolower and std::toupper in src/; use these instead.

#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace inventatory {

// Same calling convention as std::tolower: takes and returns an int.
constexpr int asciiToLower(int ch) noexcept { return ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch; }
constexpr int asciiToUpper(int ch) noexcept { return ch >= 'a' && ch <= 'z' ? ch - 'a' + 'A' : ch; }

inline std::string toLower(std::string value) {
  for (auto& ch : value) ch = static_cast<char>(asciiToLower(static_cast<unsigned char>(ch)));
  return value;
}

inline std::string toUpper(std::string value) {
  for (auto& ch : value) ch = static_cast<char>(asciiToUpper(static_cast<unsigned char>(ch)));
  return value;
}

inline std::string trim(const std::string& value) {
  const auto isSpace = [](unsigned char ch) { return std::isspace(ch) != 0; };
  const auto begin = std::find_if_not(value.begin(), value.end(), isSpace);
  const auto end = std::find_if_not(value.rbegin(), value.rend(), isSpace).base();
  return begin >= end ? std::string() : std::string(begin, end);
}

constexpr bool isAsciiLetterOrDigit(char ch) noexcept {
  return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
}

// Letters and digits only, in lower case, so "RC0603FR-0710KL" and "rc0603fr 0710kl" compare equal.
// Part numbers, parameter names and CSV headers are compared this way. Some keys are stored in the
// database (bomLineKey), so the result must not change.
inline std::string normalizeKey(std::string_view value) {
  std::string key;
  key.reserve(value.size());
  for (const char ch : value) {
    if (isAsciiLetterOrDigit(ch)) key.push_back(static_cast<char>(asciiToLower(ch)));
  }
  return key;
}

// The words of `value` in lower case, split at everything that is not a letter or digit:
// "IC BUF SC70-5" gives "ic", "buf", "sc70" and "5".
inline std::vector<std::string> normalizedWords(std::string_view value) {
  std::vector<std::string> words;
  std::string word;
  for (const char ch : value) {
    if (isAsciiLetterOrDigit(ch)) {
      word.push_back(static_cast<char>(asciiToLower(ch)));
    } else if (!word.empty()) {
      words.push_back(std::move(word));
      word.clear();
    }
  }
  if (!word.empty()) words.push_back(std::move(word));
  return words;
}

}  // namespace inventatory
