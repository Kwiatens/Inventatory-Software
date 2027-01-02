// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/query/InventoryQueryPrivate.h"
#include "core/parts/DecimalParse.h"
#include "core/text/AsciiText.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <limits>
#include <system_error>

namespace inventatory::query_detail {

using namespace std;

optional<PhysicalValueComparison> bestPhysicalComparison(const optional<PhysicalValueComparison>& current,
                                                         const optional<PhysicalValueComparison>& candidate) {
  if (!candidate.has_value()) return current;
  if (!current.has_value() || candidate->relativeDifference < current->relativeDifference) return candidate;
  return current;
}

namespace {

struct TokenMatchResult {
  bool matched = false;
  optional<PhysicalValueComparison> physical;
};

// The words of a part name. A comma between digits stays, as in "4,7k".
vector<string> nameWords(const string& name) {
  vector<string> words;
  string current;
  for (size_t index = 0; index < name.size(); ++index) {
    const char character = name[index];
    const bool decimalComma = character == ',' && index > 0 && index + 1 < name.size() &&
                              isdigit(static_cast<unsigned char>(name[index - 1])) != 0 &&
                              isdigit(static_cast<unsigned char>(name[index + 1])) != 0;
    if (!decimalComma && (isspace(static_cast<unsigned char>(character)) || character == ',' || character == ';' ||
                          character == '/' || character == '(' || character == ')')) {
      if (!current.empty()) words.push_back(current);
      current.clear();
    } else {
      current.push_back(character);
    }
  }
  if (!current.empty()) words.push_back(current);
  return words;
}

// A number with no unit, such as "10", "-4.7" or "0.5".
bool isBareNumber(const string& text) {
  size_t index = (!text.empty() && (text[0] == '+' || text[0] == '-')) ? 1 : 0;
  size_t digits = 0;
  bool decimalPoint = false;
  for (; index < text.size(); ++index) {
    if (isdigit(static_cast<unsigned char>(text[index])) != 0) {
      ++digits;
    } else if (text[index] == '.' && !decimalPoint) {
      decimalPoint = true;
    } else {
      return false;
    }
  }
  return digits > 0;
}

// The unit a bare number is read in for a value type, so "10" on a resistance means 10 ohm.
const char* baseUnitName(PhysicalValueType type) {
  switch (type) {
    case PhysicalValueType::Resistance: return "ohm";
    case PhysicalValueType::Capacitance: return "F";
    case PhysicalValueType::Inductance: return "H";
    case PhysicalValueType::Frequency: return "Hz";
    case PhysicalValueType::Unknown: break;
  }
  return "";
}

// Whole-token search: "10" is found in "10 Ohm" but not in "100 Ohm" or "4.10".
bool containsWholeToken(const string& text, const string& needle) {
  const auto continuesValue = [](char character) {
    const auto unsignedCharacter = static_cast<unsigned char>(character);
    return isalnum(unsignedCharacter) != 0 || character == '.' || unsignedCharacter >= 0x80;
  };
  for (auto at = text.find(needle); at != string::npos; at = text.find(needle, at + 1)) {
    const auto end = at + needle.size();
    const bool startsToken = at == 0 || !continuesValue(text[at - 1]);
    const bool endsToken = end == text.size() || !continuesValue(text[end]);
    if (startsToken && endsToken) return true;
  }
  return false;
}

TokenMatchResult tokenMatchesParameterList(const vector<Parameter>& parameters, const string& value) {
  const auto equalsPos = value.find('=');
  const auto needleKey = toLower(equalsPos == string::npos ? value : value.substr(0, equalsPos));
  const auto needleValue = equalsPos == string::npos ? string() : trim(value.substr(equalsPos + 1));
  const auto loweredNeedleValue = toLower(needleValue);
  TokenMatchResult result;

  for (const auto& parameter : parameters) {
    const auto key = toLower(parameter.name);
    const auto parameterValue = toLower(parameter.value);

    if (!needleKey.empty() && key.find(needleKey) == string::npos) {
      continue;
    }

    if (needleValue.empty()) {
      continue;
    }

    // A physical needle ("0.1uF", "4k7") matches by value; raw text would match "1uF" in "11uF".
    auto parsedNeedle = parsePhysicalValue(needleValue);
    if (parsedNeedle.has_value() && parsedNeedle->type != PhysicalValueType::Unknown) {
      // With a key ("param:Capacitance=0.1uF"), only parameters of the same physical type match.
      if (!needleKey.empty()) {
        auto paramType = parameterNameToType(parameter.name);
        if (paramType != PhysicalValueType::Unknown && paramType != parsedNeedle->type) {
          continue;
        }
      }
      const auto comparison = comparePhysicalValues(parameter.value, needleValue);
      if (comparison.has_value() && comparison->band != PhysicalValueMatchBand::None) {
        result.matched = true;
        result.physical = bestPhysicalComparison(result.physical, comparison);
      }
      continue;
    }

    // A bare number on a value-typed parameter ("param:Resistance=10") is read in its base unit.
    // A parseable value must equal it exactly, so "10" does not find "100 Ohm".
    // An unparseable value needs a whole-token match.
    const auto valueType = parameterNameToType(parameter.name);
    if (valueType != PhysicalValueType::Unknown && isBareNumber(needleValue)) {
      const auto parsedValue = parsePhysicalValue(parameter.value);
      if (parsedValue.has_value() && parsedValue->type != PhysicalValueType::Unknown) {
        if (parsedValue->type == valueType) {
          const auto comparison = comparePhysicalValues(parameter.value, needleValue + " " + baseUnitName(valueType));
          if (comparison.has_value() && comparison->band == PhysicalValueMatchBand::Exact) {
            result.matched = true;
            result.physical = bestPhysicalComparison(result.physical, comparison);
          }
        }
      } else if (containsWholeToken(parameterValue, loweredNeedleValue)) {
        result.matched = true;
      }
      continue;
    }

    if (parameterValue.find(loweredNeedleValue) != string::npos) {
      result.matched = true;
    }
  }

  return result;
}

TokenMatchResult tokenMatchesParameter(const InventoryItem& item, const string& value) {
  const auto primary = tokenMatchesParameterList(item.parameters, value);
  const auto vendor = tokenMatchesParameterList(item.vendorMetadata.parameters, value);
  return {primary.matched || vendor.matched, bestPhysicalComparison(primary.physical, vendor.physical)};
}

// Component family from the category or the leading word of the name ("CAP CER", "Resistor").
// Returns nullopt when undeclared or valueless (switches, MOSFETs, connectors).
optional<PhysicalValueType> declaredValueType(const InventoryItem& item) {
  const auto classify = [](const string& text) -> optional<PhysicalValueType> {
    const auto has = [&](const char* needle) { return text.find(needle) != string::npos; };
    if (has("capacitor") || has("supercap")) return PhysicalValueType::Capacitance;
    if (has("resistor") || has("thermistor") || has("potentiometer") || has("trimmer")) {
      return PhysicalValueType::Resistance;
    }
    if (has("inductor") || has("choke") || has("ferrite")) return PhysicalValueType::Inductance;
    if (has("crystal") || has("oscillator") || has("resonator")) return PhysicalValueType::Frequency;
    return nullopt;
  };
  if (const auto fromCategory = classify(toLower(item.category)); fromCategory.has_value()) return fromCategory;

  string word;
  for (const char character : item.partName) {
    if (!isalpha(static_cast<unsigned char>(character))) {
      if (!word.empty()) break;
      continue;
    }
    word.push_back(static_cast<char>(asciiToLower(static_cast<unsigned char>(character))));
  }
  if (word == "cap") return PhysicalValueType::Capacitance;
  if (word == "res") return PhysicalValueType::Resistance;
  if (word == "ind") return PhysicalValueType::Inductance;
  if (word == "xtal" || word == "osc") return PhysicalValueType::Frequency;
  return classify(word);
}

// "100n", "4u7" and "4.7u" leave the unit out, because at the bench a capacitor is in farad and an
// inductor in henry. Every other part keeps the text: "2n2" on a transistor is part of its number.
string withTheUnitOf(const InventoryItem& item, const string& token) {
  const auto type = declaredValueType(item);
  if (type != PhysicalValueType::Capacitance && type != PhysicalValueType::Inductance) return token;
  string text = token;
  for (const char* micro : {"\xC2\xB5", "\xCE\xBC"}) {
    if (const auto at = text.find(micro); at != string::npos) text.replace(at, 2, "u");
  }
  const auto prefix = text.find_first_of("pnuPNU");
  if (prefix == string::npos || prefix == 0) return token;
  const auto whole = text.substr(0, prefix);
  const auto rest = text.substr(prefix + 1);
  if (!isBareNumber(whole)) return token;
  // 1N34 and 1N60 are diodes.
  if (whole == "1" && rest.size() > 1 && asciiToLower(static_cast<unsigned char>(text[prefix])) == 'n') return token;
  const string unit = baseUnitName(*type);
  if (rest.empty()) return whole + text[prefix] + unit;
  const bool decimals = rest.size() <= 2 && whole.find('.') == string::npos &&
                        rest.find_first_not_of("0123456789") == string::npos;
  return decimals ? whole + "." + rest + text[prefix] + unit : token;
}

optional<PhysicalValueComparison> tokenMatchesParameterPhysicallyList(const vector<Parameter>& parameters,
                                                                      const string& token, bool declaredMatch,
                                                                      bool allowOutsideBands) {
  const auto parsed = parsePhysicalValue(token);
  if (!parsed.has_value() || parsed->type == PhysicalValueType::Unknown) {
    return nullopt;
  }

  optional<PhysicalValueComparison> best;
  for (const auto& parameter : parameters) {
    // Count a parameter named for this type. Unknown-meaning parameters ("Contact Rating")
    // count only when the item declares this type.
    const auto paramType = parameterNameToType(parameter.name);
    if (paramType == PhysicalValueType::Unknown ? !declaredMatch : paramType != parsed->type) continue;
    const auto comparison = comparePhysicalValues(parameter.value, token);
    if (comparison.has_value() && (allowOutsideBands || comparison->band != PhysicalValueMatchBand::None)) {
      best = bestPhysicalComparison(best, comparison);
    }
  }
  return best;
}

// The values the part itself states, from its parameters and the words of its name.
vector<PhysicalValue> valuesOf(const InventoryItem& item) {
  const auto declared = declaredValueType(item);
  vector<PhysicalValue> values;
  const auto consider = [&](const string& text) {
    const auto value = parsePhysicalValue(text);
    if (value.has_value() && (!declared.has_value() || *declared == value->type)) values.push_back(*value);
  };
  for (const auto* list : {&item.parameters, &item.vendorMetadata.parameters}) {
    for (const auto& parameter : *list) {
      const auto type = parameterNameToType(parameter.name);
      if (type != PhysicalValueType::Unknown || declared.has_value() || toLower(parameter.name) == "value")
        consider(parameter.value);
    }
  }
  for (const auto& word : nameWords(item.partName)) consider(word);
  return values;
}

// A number without a unit finds a value written with any usual prefix: "4700" finds 4.7k and 4.7 nF.
bool hasNumber(PhysicalValue value, double number) {
  const auto isIn = [&](initializer_list<double> prefixes) {
    return any_of(prefixes.begin(), prefixes.end(),
                  [&](double prefix) { return abs(value.value - number * prefix) <= abs(number * prefix) * 1e-9; });
  };
  switch (value.type) {
    case PhysicalValueType::Resistance: return isIn({1.0, 1e3, 1e6});
    case PhysicalValueType::Capacitance: return isIn({1e-12, 1e-9, 1e-6});
    case PhysicalValueType::Inductance: return isIn({1e-9, 1e-6, 1e-3});
    case PhysicalValueType::Frequency: return isIn({1.0, 1e3, 1e6});
    case PhysicalValueType::Unknown: break;
  }
  return false;
}

optional<PhysicalValueComparison> bareNumberComparison(const InventoryItem& item, const string& token) {
  // "0603" is a package.
  if (!isBareNumber(token) || (token.size() > 1 && token[0] == '0' && isdigit(static_cast<unsigned char>(token[1]))))
    return nullopt;
  double number = 0.0;
  const auto text = readDecimalComma(token);
  if (!text || !parseClassicDecimal(*text, number) || number <= 0.0) return nullopt;
  for (const auto& value : valuesOf(item)) {
    if (hasNumber(value, number)) {
      return PhysicalValueComparison{value.type, value.value, value.value, 0.0, 0.0, PhysicalValueMatchBand::Exact};
    }
  }
  return nullopt;
}

// Whole-operand decimal integer; trailing text ("5abc", "1e3") is rejected, overflow saturates.
optional<long long> parseQuantityOperand(const string& text) {
  if (text.empty()) return nullopt;
  long long value = 0;
  const auto* first = text.data();
  const auto* last = text.data() + text.size();
  const auto result = from_chars(first, last, value);
  if (result.ec == errc::result_out_of_range && result.ptr == last) {
    return text.front() == '-' ? numeric_limits<long long>::min() : numeric_limits<long long>::max();
  }
  if (result.ec != errc{} || result.ptr != last) return nullopt;
  return value;
}

bool tokenMatchesQuantity(const InventoryItem& item, const string& token) {
  struct Comparison {
    const char* prefix;
    bool (*matches)(long long quantity, long long operand);
  };
  static const Comparison kComparisons[] = {
      {"qty>=", [](long long quantity, long long operand) { return quantity >= operand; }},
      {"qty<=", [](long long quantity, long long operand) { return quantity <= operand; }},
      {"qty>", [](long long quantity, long long operand) { return quantity > operand; }},
      {"qty<", [](long long quantity, long long operand) { return quantity < operand; }},
      {"qty=", [](long long quantity, long long operand) { return quantity == operand; }},
  };
  for (const auto& comparison : kComparisons) {
    const string prefix = comparison.prefix;
    if (token.rfind(prefix, 0) != 0) continue;
    const auto operand = parseQuantityOperand(token.substr(prefix.size()));
    return operand.has_value() && comparison.matches(item.quantity, *operand);
  }
  return false;
}

bool tokenMatchesStatus(const InventoryItem& item, const string& value, int lowStockThreshold) {
  const auto lowerValue = toLower(value);
  if (lowerValue == "low") {
    return isLowStock(item, lowStockThreshold);
  }
  if (lowerValue == "missing") {
    return item.hasMissingMetadata();
  }
  if (lowerValue == "synced") {
    return toLower(item.syncStatus) == "synced";
  }
  if (lowerValue == "unsynced") {
    return needsVendorSync(item);
  }
  return containsInsensitive(item.syncStatus, lowerValue);
}

bool tokenMatchesCategory(const InventoryItem& item, const string& value) {
  return containsInsensitive(item.category, value);
}

bool tokenMatchesField(const string& field, const string& value) { return containsInsensitive(field, value); }

// Rack match on a location such as "R1-A1". Without a dash the value names a whole rack ("r1"
// finds R1-A1, not R10-A1). With a dash, a case-insensitive prefix: "r1-a" finds R1-A1, R1-A2.
bool tokenMatchesRackLocation(const string& location, const string& value) {
  if (value.empty()) return containsInsensitive(location, value);
  const auto loweredLocation = toLower(location);
  const auto loweredValue = toLower(value);
  if (loweredLocation.rfind(loweredValue, 0) != 0) return false;
  if (loweredValue.find('-') != string::npos) return true;
  return loweredLocation.size() == loweredValue.size() || loweredLocation[loweredValue.size()] == '-';
}

}  // namespace

optional<PhysicalValueComparison> partNamePhysicalComparison(const InventoryItem& item, const string& target) {
  const auto parsedTarget = parsePhysicalValue(target);
  if (!parsedTarget.has_value() || parsedTarget->type == PhysicalValueType::Unknown) return nullopt;

  const auto words = nameWords(item.partName);
  optional<PhysicalValueComparison> best;
  const auto consider = [&](const string& candidate) {
    const auto comparison = comparePhysicalValues(candidate, target);
    if (comparison.has_value()) best = bestPhysicalComparison(best, comparison);
  };
  for (size_t index = 0; index < words.size(); ++index) {
    consider(words[index]);
    // Values written with a space, such as "0.1 uF" or "10 k".
    if (index + 1 < words.size()) consider(words[index] + " " + words[index + 1]);
  }
  return best;
}

optional<PhysicalValueComparison> itemPhysicalComparison(const InventoryItem& item, const string& target,
                                                         bool allowOutsideBands) {
  const auto parsed = parsePhysicalValue(target);
  if (!parsed.has_value() || parsed->type == PhysicalValueType::Unknown) return nullopt;

  // An item declaring a different component family never matches, whatever its numbers.
  const auto declared = declaredValueType(item);
  if (declared.has_value() && *declared != parsed->type) return nullopt;
  const bool declaredMatch = declared.has_value();

  auto best = bestPhysicalComparison(tokenMatchesParameterPhysicallyList(item.parameters, target, declaredMatch,
                                                                         allowOutsideBands),
                                     tokenMatchesParameterPhysicallyList(item.vendorMetadata.parameters, target,
                                                                         declaredMatch, allowOutsideBands));
  const auto fromName = partNamePhysicalComparison(item, target);
  if (fromName.has_value() && (allowOutsideBands || fromName->band != PhysicalValueMatchBand::None)) {
    best = bestPhysicalComparison(best, fromName);
  }
  return best;
}

QueryMatchResult evaluateQueryWithRack(const InventoryItem& item, const string& query, const string& itemRackLocation,
                                       int lowStockThreshold) {
  const auto tokens = tokenizeQuery(query);
  if (tokens.empty()) return {true, nullopt};

  optional<PhysicalValueComparison> bestPhysical;
  for (const auto& rawToken : tokens) {
    const auto token = toLower(rawToken);
    if (tokenMatchesQuantity(item, token)) continue;

    if (token.rfind("cat:", 0) == 0 || token.rfind("category:", 0) == 0) {
      const auto value = token.substr(token.find(':') + 1);
      if (tokenMatchesCategory(item, value)) continue;
      return {false, nullopt};
    }
    if (token.rfind("mfg:", 0) == 0 || token.rfind("manufacturer:", 0) == 0) {
      const auto value = token.substr(token.find(':') + 1);
      if (tokenMatchesField(item.manufacturer, value)) continue;
      return {false, nullopt};
    }
    if (token.rfind("name:", 0) == 0 || token.rfind("part:", 0) == 0) {
      const auto value = token.substr(token.find(':') + 1);
      if (tokenMatchesField(item.partName, value)) continue;
      return {false, nullopt};
    }
    if (token.rfind("loc:", 0) == 0 || token.rfind("location:", 0) == 0) {
      const auto value = token.substr(token.find(':') + 1);
      if (tokenMatchesField(item.location, value)) continue;
      return {false, nullopt};
    }
    if (token.rfind("rack:", 0) == 0) {
      const auto value = token.substr(5);
      if (tokenMatchesRackLocation(itemRackLocation, value)) continue;
      return {false, nullopt};
    }
    if (token.rfind("sku:", 0) == 0) {
      const auto value = token.substr(4);
      if (tokenMatchesField(item.sku, value)) continue;
      return {false, nullopt};
    }
    if (token.rfind("inventatory:", 0) == 0 || token.rfind("inventatoryid:", 0) == 0) {
      const auto value = token.substr(token.find(':') + 1);
      if (tokenMatchesField(item.inventatoryId, value)) continue;
      return {false, nullopt};
    }
    if (token.rfind("dg:", 0) == 0 || token.rfind("digikey:", 0) == 0) {
      const auto value = token.substr(token.find(':') + 1);
      if (tokenMatchesField(item.digikeyPartNumber, value)) continue;
      return {false, nullopt};
    }
    if (token.rfind("tme:", 0) == 0) {
      const auto value = token.substr(token.find(':') + 1);
      if (tokenMatchesField(tmeProductSymbol(item), value)) continue;
      return {false, nullopt};
    }
    if (token.rfind("mouser:", 0) == 0) {
      const auto value = token.substr(token.find(':') + 1);
      if (tokenMatchesField(mouserPartNumberOf(item), value)) continue;
      return {false, nullopt};
    }
    if (token.rfind("tag:", 0) == 0) {
      const auto value = token.substr(4);
      const auto matched = any_of(item.tags.begin(), item.tags.end(),
                                  [&](const string& tag) { return containsInsensitive(tag, value); });
      if (matched) continue;
      return {false, nullopt};
    }
    if (token.rfind("param:", 0) == 0) {
      const auto parameterMatch = tokenMatchesParameter(item, rawToken.substr(6));
      if (parameterMatch.matched) {
        bestPhysical = bestPhysicalComparison(bestPhysical, parameterMatch.physical);
        continue;
      }
      return {false, nullopt};
    }
    if (token.rfind("status:", 0) == 0) {
      if (tokenMatchesStatus(item, token.substr(7), lowStockThreshold)) continue;
      return {false, nullopt};
    }

    // Physical comparison first, so a normalized match is ranked even if the raw text also appears.
    const auto physicalMatch = itemPhysicalComparison(item, withTheUnitOf(item, rawToken));
    if (physicalMatch.has_value()) {
      bestPhysical = bestPhysicalComparison(bestPhysical, physicalMatch);
      continue;
    }
    if (const auto numberMatch = bareNumberComparison(item, token)) {
      bestPhysical = bestPhysicalComparison(bestPhysical, numberMatch);
      continue;
    }
    if (containsInsensitive(item.searchableText(), token)) continue;
    if (tokenMatchesRackLocation(itemRackLocation, token)) continue;
    return {false, nullopt};
  }

  return {true, bestPhysical};
}

}  // namespace inventatory::query_detail
