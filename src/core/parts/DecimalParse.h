// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Locale-independent decimal parsing and printing for machine-format text.
//
// Vendor data, labels and files always use a dot decimal, whatever language the user runs.
// C functions (strtod, stod, snprintf "%g") follow LC_NUMERIC, which reads "3.3" as 3 and prints
// "3,3" in 134 of the 327 UTF-8 locales glibc ships. These helpers use the classic locale
// explicitly, so they stay correct even if the process locale changes.
// tools/check_locale_safety.py rejects the C functions in src/; use these instead.

#pragma once

#include <iomanip>
#include <locale>
#include <sstream>
#include <string>

namespace inventatory {

// Parses a dot-decimal literal. Fails unless the whole string is one number.
inline bool parseClassicDecimal(const std::string& text, double& value) {
  std::istringstream stream(text);
  stream.imbue(std::locale::classic());
  double parsed = 0.0;
  stream >> parsed;
  if (stream.fail() || stream.peek() != std::char_traits<char>::eof()) return false;
  value = parsed;
  return true;
}

// "%.<digits>g" with a dot decimal: 3.3 with 6 digits gives "3.3", 0.0001 gives "0.0001".
inline std::string formatClassicDecimal(double value, int significantDigits) {
  std::ostringstream stream;
  stream.imbue(std::locale::classic());
  stream << std::setprecision(significantDigits) << value;
  return stream.str();
}

// "%.<decimals>f" with a dot decimal: 1.6 with 2 decimals gives "1.60".
inline std::string formatClassicFixed(double value, int decimals) {
  std::ostringstream stream;
  stream.imbue(std::locale::classic());
  stream << std::fixed << std::setprecision(decimals) << value;
  return stream.str();
}

}  // namespace inventatory
