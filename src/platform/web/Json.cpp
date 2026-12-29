// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "platform/web/Json.h"

#include "core/parts/DecimalParse.h"
#include "core/text/AsciiText.h"
#include "platform/web/Http.h"

#include <cmath>
#include <iomanip>
#include <limits>
#include <sstream>

namespace inventatory {
using namespace std;
namespace web_api {

const JsonValue* asValue(const JsonPtr& value) { return value ? value.get() : nullptr; }

const JsonValue::Object* asObject(const JsonPtr& value) {
  if (const auto* json = asValue(value); json != nullptr) {
    return get_if<JsonValue::Object>(&json->data);
  }
  return nullptr;
}

const JsonValue::Array* asArray(const JsonPtr& value) {
  if (const auto* json = asValue(value); json != nullptr) {
    return get_if<JsonValue::Array>(&json->data);
  }
  return nullptr;
}

string valueText(const JsonPtr& value) {
  if (const auto* json = asValue(value); json != nullptr) {
    if (const auto* text = get_if<string>(&json->data)) {
      if (text->size() > kMaximumFieldBytes) return {};
      return trim(*text);
    }
    if (const auto* number = get_if<JsonValue::Number>(&json->data)) {
      if (number->text.size() > kMaximumFieldBytes) return {};
      return number->text;
    }
    if (const auto* flag = get_if<bool>(&json->data)) {
      return *flag ? "true" : "false";
    }
  }
  return {};
}

const JsonPtr* findMember(const JsonPtr& object, const string& key) {
  const auto* jsonObject = asObject(object);
  if (jsonObject == nullptr) {
    return nullptr;
  }
  const auto it = jsonObject->find(key);
  return it == jsonObject->end() ? nullptr : &it->second;
}

optional<string> readPath(const JsonPtr& root, initializer_list<const char*> path) {
  JsonPtr current = root;
  for (const auto* element : path) {
    const auto* next = findMember(current, element);
    if (next == nullptr) {
      return nullopt;
    }
    current = *next;
  }
  const auto text = valueText(current);
  if (text.empty()) {
    return nullopt;
  }
  return text;
}

optional<string> readStringPath(const JsonPtr& root, initializer_list<const char*> path) {
  JsonPtr current = root;
  for (const auto* element : path) {
    const auto* next = findMember(current, element);
    if (next == nullptr) return nullopt;
    current = *next;
  }
  const auto* json = asValue(current);
  const auto* text = json == nullptr ? nullptr : get_if<string>(&json->data);
  if (text == nullptr || text->empty() || text->size() > kMaximumFieldBytes) return nullopt;
  return trim(*text);
}

optional<string> readFirstMember(const JsonPtr& root, initializer_list<const char*> keys) {
  for (const auto* key : keys) {
    if (const auto* member = findMember(root, key); member != nullptr) {
      const auto text = valueText(*member);
      if (!text.empty()) {
        return text;
      }
    }
  }
  return nullopt;
}

string escapeJsonString(const string& value) {
  std::ostringstream out;
  for (const unsigned char ch : value) {
    switch (ch) {
      case '\\': out << "\\\\"; break;
      case '"': out << "\\\""; break;
      case '\b': out << "\\b"; break;
      case '\f': out << "\\f"; break;
      case '\n': out << "\\n"; break;
      case '\r': out << "\\r"; break;
      case '\t': out << "\\t"; break;
      default:
        if (ch < 0x20U)
          out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<int>(ch) << std::dec;
        else out << static_cast<char>(ch);
        break;
    }
  }
  return out.str();
}

bool isUnsignedDecimal(const string& value, unsigned long long maximum) {
  const auto trimmed = trim(value);
  if (trimmed.empty()) return false;
  unsigned long long parsed = 0;
  for (const unsigned char character : trimmed) {
    if (character < '0' || character > '9') return false;
    const auto digit = static_cast<unsigned long long>(character - '0');
    if (parsed > (std::numeric_limits<unsigned long long>::max() - digit) / 10U) return false;
    parsed = parsed * 10U + digit;
    if (parsed > maximum) return false;
  }
  return true;
}

bool isFiniteDecimal(const string& value, double maximum) {
  const auto trimmed = trim(value);
  if (trimmed.empty()) return false;
  double parsed = 0.0;
  return parseClassicDecimal(trimmed, parsed) && std::isfinite(parsed) && parsed >= 0.0 && parsed <= maximum;
}

}  // namespace web_api
}  // namespace inventatory
