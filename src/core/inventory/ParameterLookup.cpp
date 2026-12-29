// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/inventory/ParameterLookup.h"
#include "core/text/AsciiText.h"

#include <algorithm>
#include <cctype>

namespace inventatory {

using namespace std;

// Names match when one's words lead the other's: "Package" matches "Package / Case",
// but "Color" does not match "Lens Color".
bool parameterLabelMatches(const string& lhs, const string& rhs) {
  const auto left = normalizedWords(lhs);
  const auto right = normalizedWords(rhs);
  if (left.empty() || right.empty()) return false;
  const auto& shorter = left.size() <= right.size() ? left : right;
  const auto& longer = left.size() <= right.size() ? right : left;
  return equal(shorter.begin(), shorter.end(), longer.begin());
}

bool looksLikePackagingValue(const string& value) {
  const auto normalized = normalizeKey(value);
  if (normalized.empty()) {
    return false;
  }

  static const initializer_list<const char*> kPackagingTokens = {"tapeandreel", "cuttape", "digireel", "tube",
                                                                 "tray",        "bulk",    "bag",      "strip",
                                                                 "ammo",        "box",     "loose",    "reel"};
  return any_of(kPackagingTokens.begin(), kPackagingTokens.end(),
                [&](const char* token) { return normalized == token || normalized.find(token) != string::npos; });
}

const Parameter* findParameter(const vector<Parameter>& parameters, initializer_list<const char*> names) {
  // An exact name match wins over a prefix match, even when the record lists the prefix first.
  for (const auto* name : names) {
    const auto wanted = normalizeKey(name);
    for (const auto& parameter : parameters) {
      if (normalizeKey(parameter.name) == wanted && !wanted.empty()) {
        return &parameter;
      }
    }
    for (const auto& parameter : parameters) {
      if (parameterLabelMatches(parameter.name, name)) {
        return &parameter;
      }
    }
  }
  return nullptr;
}

optional<string> parameterValue(const InventoryItem& item, initializer_list<const char*> names) {
  if (const auto* parameter = findParameter(item.parameters, names); parameter != nullptr) {
    const auto value = trim(parameter->value);
    if (!value.empty() && !looksLikePackagingValue(value)) {
      return value;
    }
  }
  return nullopt;
}

optional<string> inductanceValue(const InventoryItem& item) {
  for (const auto* name : {"Inductance", "Value"}) {
    for (const auto& parameter : item.parameters) {
      if (!parameterLabelMatches(parameter.name, name)) continue;
      const auto value = trim(parameter.value);
      if (!looksLikePackagingValue(value) && value_text::looksLikeInductanceValue(value)) return value;
    }
  }
  return value_text::extractInductance(item.notes + " " + item.partName + " " + item.sku);
}

}  // namespace inventatory
