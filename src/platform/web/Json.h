// Inventatory
// Reads the JSON answers of the stores.
//
// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <cstddef>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace inventatory {
namespace web_api {

using std::initializer_list;
using std::optional;
using std::shared_ptr;
using std::string;
using std::vector;

inline constexpr unsigned kMaximumJsonDepth = 64;
inline constexpr std::size_t kMaximumJsonContainerEntries = 100000;

struct JsonValue {
  struct Number {
    string text;
  };
  // A string over kMaximumFieldBytes is validated, but its text is dropped so no cut-off
  // prefix is read as the value. Readers treat it as absent.
  struct OversizedText {};
  using Object = std::unordered_map<string, shared_ptr<JsonValue>>;
  using Array = vector<shared_ptr<JsonValue>>;

  JsonValue() = default;
  explicit JsonValue(string text) : data(std::move(text)) {}
  explicit JsonValue(Number number) : data(std::move(number)) {}
  explicit JsonValue(bool flag) : data(flag) {}
  explicit JsonValue(OversizedText) : data(OversizedText{}) {}
  explicit JsonValue(Object object) : data(std::move(object)) {}
  explicit JsonValue(Array array) : data(std::move(array)) {}

  std::variant<std::nullptr_t, bool, string, Number, OversizedText, Object, Array> data = nullptr;
};

using JsonPtr = shared_ptr<JsonValue>;

optional<JsonPtr> parseJson(const string& body, string* error);
string escapeJsonString(const string& value);
const JsonValue* asValue(const JsonPtr& value);
const JsonValue::Object* asObject(const JsonPtr& value);
const JsonValue::Array* asArray(const JsonPtr& value);
string valueText(const JsonPtr& value);
const JsonPtr* findMember(const JsonPtr& object, const string& key);
optional<string> readPath(const JsonPtr& root, initializer_list<const char*> path);
optional<string> readStringPath(const JsonPtr& root, initializer_list<const char*> path);
optional<string> readFirstMember(const JsonPtr& root, initializer_list<const char*> keys);

bool isUnsignedDecimal(const string& value, unsigned long long maximum);
bool isFiniteDecimal(const string& value, double maximum);

}  // namespace web_api
}  // namespace inventatory
