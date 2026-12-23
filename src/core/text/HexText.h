// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Bytes as lower-case hex text, and back.

#pragma once

#include <algorithm>
#include <cstddef>
#include <string>

namespace inventatory {

inline std::string hexText(const unsigned char* bytes, std::size_t size) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string text;
  text.reserve(size * 2U);
  for (std::size_t index = 0; index < size; ++index) {
    text.push_back(kDigits[bytes[index] >> 4U]);
    text.push_back(kDigits[bytes[index] & 0x0FU]);
  }
  return text;
}

inline std::string hexText(const std::string& bytes) {
  return hexText(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
}

// The value of one hex digit in either case, or -1.
constexpr int hexDigit(char ch) noexcept {
  if (ch >= '0' && ch <= '9') return ch - '0';
  if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
  if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
  return -1;
}

// True for a SHA-256 checksum written as 64 hex digits.
inline bool isSha256Text(const std::string& value) {
  return value.size() == 64U && std::all_of(value.begin(), value.end(), [](char ch) { return hexDigit(ch) >= 0; });
}

}  // namespace inventatory
