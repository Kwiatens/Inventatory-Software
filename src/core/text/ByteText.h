// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Byte counts as short text: "640 KB", "1.5 MB".

#pragma once

#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <string>

namespace inventatory {

inline std::string formatBytes(std::uint64_t bytes) {
  static constexpr const char* units[] = {"B", "KB", "MB", "GB"};
  double value = static_cast<double>(bytes);
  std::size_t unit = 0;
  while (value >= 1024.0 && unit + 1U < std::size(units)) {
    value /= 1024.0;
    ++unit;
  }
  std::ostringstream output;
  output << std::fixed << std::setprecision(unit == 0 ? 0 : value < 10.0 ? 1 : 0) << value << ' ' << units[unit];
  return output.str();
}

}  // namespace inventatory
