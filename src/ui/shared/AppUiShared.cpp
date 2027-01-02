// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "ui/shared/AppUiShared.h"

#include <ftxui/screen/string.hpp>

#include <algorithm>
#include <sstream>
#include <utility>

namespace inventatory {

using namespace std;

tm localTime(time_t when) {
  tm local{};
#ifdef _WIN32
  localtime_s(&local, &when);
#else
  localtime_r(&when, &local);
#endif
  return local;
}

int dayNumber(time_t when) {
  const auto local = localTime(when);
  return local.tm_year * 400 + local.tm_yday;
}

string dayText(time_t when) {
  static constexpr const char* kMonths[] = {"January", "February", "March",     "April",   "May",      "June",
                                            "July",    "August",   "September", "October", "November", "December"};
  const auto now = time(nullptr);
  const auto local = localTime(when);
  if (dayNumber(when) == dayNumber(now)) return "Today";
  string text = to_string(local.tm_mday) + " " + kMonths[clamp(local.tm_mon, 0, 11)];
  if (local.tm_year != localTime(now).tm_year) text += " " + to_string(local.tm_year + 1900);
  return text;
}

bool uiBoxContains(const ftxui::Box& box, int x, int y) {
  return x >= box.x_min && x <= box.x_max && y >= box.y_min && y <= box.y_max;
}

string displayCategory(const string& category) {
  auto value = trim(category);
  const auto slash = value.find(" / ");
  if (slash != string::npos) {
    value = trim(value.substr(0, slash));
  }

  const auto openParen = value.find(" (");
  if (openParen != string::npos) {
    value = trim(value.substr(0, openParen));
  }

  return value;
}

size_t displayWidth(const string& value) { return static_cast<size_t>(max(0, ftxui::string_width(value))); }

string takeCells(const string& value, size_t cells) {
  // Wide glyphs are followed by an empty entry in Utf8ToGlyphs output; combining marks merge.
  const auto glyphs = ftxui::Utf8ToGlyphs(value);
  string result;
  size_t used = 0;
  for (size_t index = 0; index < glyphs.size();) {
    if (glyphs[index].empty()) {
      ++index;
      continue;
    }
    const size_t width = index + 1 < glyphs.size() && glyphs[index + 1].empty() ? 2 : 1;
    if (used + width > cells) break;
    result += glyphs[index];
    used += width;
    index += width;
  }
  return result;
}

string ellipsize(const string& value, size_t maxLength) {
  if (maxLength == 0 || displayWidth(value) <= maxLength) {
    return value;
  }
  if (maxLength <= 3) {
    return takeCells(value, maxLength);
  }
  return takeCells(value, maxLength - 3) + "...";
}

vector<string> wrapText(const string& text, int width) {
  vector<string> lines;
  if (width <= 0) {
    return lines;
  }
  const size_t limit = static_cast<size_t>(width);

  istringstream words(text);
  string word;
  string line;
  size_t lineWidth = 0;

  const auto flushLine = [&] {
    if (!line.empty()) lines.push_back(move(line));
    line.clear();
    lineWidth = 0;
  };

  while (words >> word) {
    size_t wordWidth = displayWidth(word);
    while (wordWidth > limit) {
      flushLine();
      auto head = takeCells(word, limit);
      if (head.empty()) {
        // A glyph wider than the line is emitted alone, or the loop would never end.
        head = takeCells(word, 2);
        if (head.empty()) head = word.substr(0, 1);
      }
      word.erase(0, head.size());
      lines.push_back(move(head));
      wordWidth = displayWidth(word);
    }
    if (word.empty()) continue;
    if (!line.empty() && lineWidth + wordWidth + 1 > limit) flushLine();
    if (!line.empty()) {
      line.push_back(' ');
      ++lineWidth;
    }
    line += word;
    lineWidth += wordWidth;
  }

  flushLine();
  if (lines.empty()) {
    lines.push_back({});
  }

  return lines;
}

namespace {

bool startsWithDigit(const string& token) { return !token.empty() && token.front() >= '0' && token.front() <= '9'; }

bool isBareNumber(const string& token) {
  if (token.empty()) return false;
  for (const char character : token) {
    if (!((character >= '0' && character <= '9') || character == '.' || character == ',')) return false;
  }
  return true;
}

bool isUnitWord(const string& token) {
  static const char* const kUnits[] = {"OHM", "OHMS", "MOHM", "MOHMS", "KOHM", "KOHMS", "UF", "NF",  "PF",  "MF", "UH",
                                       "NH",  "MH",   "V",    "A",     "MA",   "W",     "HZ", "KHZ", "MHZ", "GHZ"};
  for (const auto* unit : kUnits) {
    if (token == unit) return true;
  }
  return false;
}

string joinTokens(const vector<string>& tokens, size_t begin, size_t end) {
  string joined;
  for (size_t index = begin; index < end && index < tokens.size(); ++index) {
    if (!joined.empty()) joined.push_back(' ');
    joined += tokens[index];
  }
  return joined;
}

}  // namespace

bool isImperialPackageCode(const string& token) {
  static const char* const kCodes[] = {"0201", "0402", "0603", "0805", "1206", "1210", "1812", "2010", "2512"};
  return any_of(begin(kCodes), end(kCodes), [&](const char* code) { return token == code; });
}

PartNameParts splitPartName(const string& name) {
  vector<string> tokens;
  istringstream stream(name);
  for (string token; stream >> token;) tokens.push_back(token);

  size_t valueIndex = tokens.size();
  for (size_t index = 0; index < tokens.size(); ++index) {
    if (!startsWithDigit(tokens[index])) continue;
    if (isImperialPackageCode(tokens[index])) {
      // A package code is specification, not the value, when a real value follows it.
      bool laterValue = false;
      for (size_t later = index + 1; later < tokens.size(); ++later)
        laterValue = laterValue || startsWithDigit(tokens[later]);
      if (laterValue) continue;
    }
    valueIndex = index;
    break;
  }

  PartNameParts parts;
  if (valueIndex == tokens.size()) {
    parts.value = joinTokens(tokens, 0, tokens.size());
    return parts;
  }
  size_t valueEnd = valueIndex + 1;
  if (isBareNumber(tokens[valueIndex]) && valueEnd < tokens.size() && isUnitWord(tokens[valueEnd])) ++valueEnd;
  parts.type = joinTokens(tokens, 0, valueIndex);
  parts.value = joinTokens(tokens, valueIndex, valueEnd);
  parts.spec = joinTokens(tokens, valueEnd, tokens.size());
  return parts;
}

}  // namespace inventatory
