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

#include <string>

namespace inventatory {

// Same calling convention as std::tolower: takes and returns an int.
constexpr int asciiToLower(int ch) noexcept { return ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch; }
constexpr int asciiToUpper(int ch) noexcept { return ch >= 'a' && ch <= 'z' ? ch - 'a' + 'A' : ch; }

inline std::string asciiLower(std::string value) {
  for (auto& ch : value) ch = static_cast<char>(asciiToLower(static_cast<unsigned char>(ch)));
  return value;
}

inline std::string asciiUpper(std::string value) {
  for (auto& ch : value) ch = static_cast<char>(asciiToUpper(static_cast<unsigned char>(ch)));
  return value;
}

}  // namespace inventatory
