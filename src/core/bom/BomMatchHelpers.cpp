// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "BomMatchPrivate.h"
#include "core/text/AsciiText.h"
#include "core/parts/DecimalParse.h"

#include "core/inventory/ParameterLookup.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <unordered_set>

namespace inventatory::bom_match_detail {

using namespace std;

vector<string> splitOnUnderscore(const string& value) {
  vector<string> tokens;
  string current;
  for (const char ch : value) {
    if (ch == '_') {
      if (!current.empty()) {
        tokens.push_back(current);
      }
      current.clear();
    } else {
      current.push_back(ch);
    }
  }
  if (!current.empty()) {
    tokens.push_back(current);
  }
  return tokens;
}

// Pulls "5.0" out of a "D5.0mm" diameter token.
string diameterToken(const vector<string>& tokens) {
  for (const auto& token : tokens) {
    if (token.size() > 2 && (token[0] == 'D' || token[0] == 'd') && toLower(token).substr(token.size() - 2) == "mm") {
      return token.substr(1, token.size() - 3);
    }
  }
  return {};
}

// Pulls the pin count out of a "1x03" grid token.
string pinCountToken(const vector<string>& tokens) {
  for (const auto& token : tokens) {
    const auto lowered = toLower(token);
    const auto cross = lowered.find('x');
    if (cross == string::npos || cross == 0 || cross + 1 >= lowered.size()) {
      continue;
    }
    const auto rows = lowered.substr(0, cross);
    const auto columns = lowered.substr(cross + 1);
    if (!all_of(rows.begin(), rows.end(), [](unsigned char ch) { return isdigit(ch) != 0; }) ||
        !all_of(columns.begin(), columns.end(), [](unsigned char ch) { return isdigit(ch) != 0; })) {
      continue;
    }
    unsigned long long rowCount = 0;
    unsigned long long columnCount = 0;
    for (const unsigned char ch : rows) {
      const auto digit = static_cast<unsigned long long>(ch - '0');
      if (rowCount > (numeric_limits<unsigned long long>::max() - digit) / 10U) return {};
      rowCount = rowCount * 10U + digit;
    }
    for (const unsigned char ch : columns) {
      const auto digit = static_cast<unsigned long long>(ch - '0');
      if (columnCount > (numeric_limits<unsigned long long>::max() - digit) / 10U) return {};
      columnCount = columnCount * 10U + digit;
    }
    if (rowCount == 0 || columnCount == 0 || rowCount > numeric_limits<unsigned long long>::max() / columnCount) {
      return {};
    }
    const auto pinCount = rowCount * columnCount;
    if (pinCount > static_cast<unsigned long long>(numeric_limits<int>::max())) return {};
    return to_string(pinCount);
  }
  return {};
}

// Splits a multiplier letter off the number, which may stand for the decimal point ("4R7", "1u5").
optional<double> parseNumberWithMultiplier(const string& body, NumberNotation notation) {
  if (body.empty()) {
    return nullopt;
  }

  size_t alpha = string::npos;
  for (size_t index = 0; index < body.size(); ++index) {
    if (isalpha(static_cast<unsigned char>(body[index])) != 0) {
      if (alpha != string::npos) {
        return nullopt;  // more than one letter is not a value
      }
      alpha = index;
    } else if (isdigit(static_cast<unsigned char>(body[index])) == 0 && body[index] != '.') {
      return nullopt;
    }
  }

  string numberText = body;
  double multiplier = 1.0;

  if (alpha != string::npos) {
    const auto letter = static_cast<char>(asciiToLower(static_cast<unsigned char>(body[alpha])));
    const auto head = body.substr(0, alpha);
    const auto tail = body.substr(alpha + 1);

    // Only a leading R is a decimal point on its own (R280 is 0.28 ohm); other
    // markers need digits in front, so "M3" is a designator.
    if (head.empty() && letter != 'r') {
      return nullopt;
    }

    switch (letter) {
      case 'p': multiplier = 1e-12; break;
      case 'n': multiplier = 1e-9; break;
      case 'u': multiplier = 1e-6; break;
      case 'm':
        // Unitless m means mega; with an explicit unit it is milli ("10mOhm" is a shunt).
        multiplier = notation == NumberNotation::Unitless ? 1e6 : 1e-3;
        break;
      case 'k': multiplier = 1e3; break;
      case 'g': multiplier = 1e9; break;
      case 'r': multiplier = 1.0; break;
      default: return nullopt;
    }
    // Unitless p, n and u are capacitor or inductor markers ("4u7"), never ohms.
    if (notation == NumberNotation::Unitless && (letter == 'p' || letter == 'n' || letter == 'u')) {
      return nullopt;
    }
    // An uppercase M is mega whatever the unit.
    if (body[alpha] == 'M') {
      multiplier = 1e6;
    }

    if (!tail.empty()) {
      numberText = (head.empty() ? string("0") : head) + "." + tail;
    } else {
      numberText = head;
    }
  }

  if (numberText.empty()) {
    return nullopt;
  }

  double number = 0.0;
  if (!parseClassicDecimal(numberText, number)) {
    return nullopt;
  }
  const double result = number * multiplier;
  if (!isfinite(result) || result < 0.0) return nullopt;
  return result;
}

namespace {

// Unit spellings that DigiKey-style descriptions put in their own word.
bool isStandaloneUnitWord(const string& word) {
  static const unordered_set<string> kUnitWords = {"ohm", "ohms", "hz", "khz", "mhz", "f",  "uf",
                                                   "nf",  "pf",   "mf", "h",   "uh",  "nh", "mh"};
  return kUnitWords.count(toLower(word)) != 0;
}

}  // namespace

// Item value of a kind: from DigiKey parameters, else from the description text.
optional<double> itemValueFor(const InventoryItem& item, ValueKind kind) {
  // Keep the initializer lists inline: a named variable would dangle the backing array.
  optional<string> text;
  switch (kind) {
    case ValueKind::Capacitance: text = parameterValue(item, {"Capacitance", "Value"}); break;
    case ValueKind::Resistance: text = parameterValue(item, {"Resistance", "Value"}); break;
    case ValueKind::Inductance: text = parameterValue(item, {"Inductance", "Value"}); break;
    case ValueKind::Frequency: text = parameterValue(item, {"Frequency", "Value"}); break;
    case ValueKind::None: return nullopt;
  }

  if (text) {
    ValueKind parsedKind = ValueKind::None;
    if (const auto value = parseElectricalValue(splitRatings(*text).value, parsedKind); value && parsedKind == kind) {
      return value;
    }
  }

  // Recover the value from free text such as "CAP CER 1UF 25V X7R 0603". A bare number is a package
  // code or pin count, so it counts only with a unit, including a unit word after it ("604 OHM").
  // Scan at most 512 bytes of each text, which bounds the work on oversized descriptions.
  constexpr size_t kMaxFreeTextBytes = 512;
  const auto partNameCap = item.partName.substr(0, min(item.partName.size(), kMaxFreeTextBytes));
  const auto notesCap = item.notes.substr(0, min(item.notes.size(), kMaxFreeTextBytes));
  const auto tokens = tokenizeQuery(partNameCap + " " + notesCap);
  for (size_t index = 0; index < tokens.size(); ++index) {
    auto token = tokens[index];
    if (none_of(token.begin(), token.end(), [](unsigned char ch) { return isalpha(ch) != 0; })) {
      if (index + 1 >= tokens.size() || !isStandaloneUnitWord(tokens[index + 1])) {
        continue;
      }
      token += tokens[index + 1];
    }
    ValueKind parsedKind = ValueKind::None;
    if (const auto value = parseElectricalValue(token, parsedKind); value && parsedKind == kind) {
      return value;
    }
  }
  return nullopt;
}

ItemValueCache precomputeItemValues(const InventoryItem& item) {
  ItemValueCache cache;
  cache.capacitance = itemValueFor(item, ValueKind::Capacitance);
  cache.resistance = itemValueFor(item, ValueKind::Resistance);
  cache.inductance = itemValueFor(item, ValueKind::Inductance);
  cache.frequency = itemValueFor(item, ValueKind::Frequency);
  cache.ratings = itemRatings(item);
  return cache;
}

optional<string> itemPackage(const InventoryItem& item) {
  if (const auto package = parameterValue(item, {"Package / Case", "Package Case", "Case / Package", "Case Package",
                                                 "Supplier Device Package", "Device Package", "Package"})) {
    return package;
  }
  // Fall back to a chip code sitting in the description.
  const auto compact = normalizeKey(item.partName);
  for (const auto* code : kChipCodes) {
    if (compact.find(code) != string::npos) {
      return string(code);
    }
  }
  return nullopt;
}

bool samePartNumber(const string& lhs, const string& rhs) {
  const auto left = normalizeKey(lhs);
  return !left.empty() && left == normalizeKey(rhs);
}

bool partNumberWordIn(const string& text, const string& needle) {
  if (needle.empty()) {
    return false;
  }
  string word;
  const auto wordMatches = [&] {
    const bool matches = !word.empty() && normalizeKey(word) == needle;
    word.clear();
    return matches;
  };
  for (const char ch : text) {
    if (isspace(static_cast<unsigned char>(ch)) || ch == ',' || ch == ';') {
      if (wordMatches()) return true;
    } else {
      word.push_back(ch);
    }
  }
  return wordMatches();
}

bool partNameHasToken(const InventoryItem& item, const string& designation) {
  const auto needle = normalizeKey(designation);
  if (needle.size() < 4) {
    return false;
  }
  return partNumberWordIn(item.partName, needle) || partNumberWordIn(item.notes, needle);
}

namespace {

// Parsing "4k7" and "4700" can differ in the last digits; anything larger is another value.
constexpr double kSameValue = 1e-6;
// Up to 1% away is offered as a near value, such as 12.1k for a 12k line.
constexpr double kNearValue = 0.01;

// The scores. A part is listed from kBomMatchThreshold (60) up, and a value match counts by itself from 90 up.
//   100  a part number of the line is one of the item's own
//    85  a part number of the line is a word in the item's name
//    90  same value, same package
//    70  same value, one of the packages unknown or without a size ("Axial")
//    69  the same part number with another ending, unless the packages differ
//    69  same value, but a rating is unknown or worse, so it is asked
//    68  near value, same package
//    62  near value, one of the packages unknown
//    61  near value, and a rating unknown or worse
//    30  another package, so it is not listed

CandidateScore evaluateScoredCandidate(const InventoryItem& item, const string& bomPackage, optional<double> bomValue,
                                       optional<double> candidateValue) {
  if (!candidateValue) {
    return {};
  }
  auto difference = (*candidateValue - *bomValue) / max(fabs(*bomValue), 1e-18);
  if (fabs(difference) > kNearValue) {
    return {};
  }
  const bool same = fabs(difference) <= kSameValue;
  if (same) difference = 0.0;

  // A near value always ranks below the right one, even when only the near part's package is known.
  const auto package = itemPackage(item);
  if (bomPackage.empty() || !package) {
    return {same ? 70 : 62, false, difference};
  }
  if (!packageMatches(bomPackage, *package)) return {30, false, difference};
  // "Axial" is a 1/8 W resistor and a 5 W one, and MELF comes in three sizes, so the user has a look.
  const auto kind = normalizeKey(bomPackage);
  if (kind == "axial" || kind == "disc" || kind == "rect" || kind == "melf") return {same ? 70 : 62, false, difference};
  return {same ? 90 : 68, false, difference};
}

// The DigiKey part number an item holds, from either field that can carry it.
string digiKeyNumberOf(const InventoryItem& item) {
  if (!item.digikeyPartNumber.empty()) return item.digikeyPartNumber;
  if (normalizeKey(item.vendorMetadata.provider) == "digikey") return item.vendorMetadata.providerProductNumber;
  return {};
}

// Makers put the package, the reel or the grade at the end: 1N4148W and 1N4148W-7-F, BC547 and BC547B. A digit
// there makes another part: LM358 and LM3580.
bool differsOnlyInItsEnding(const string& lhs, const string& rhs) {
  constexpr size_t kShortestNumber = 5;
  const auto left = toUpper(trim(lhs));
  const auto right = toUpper(trim(rhs));
  const auto& shorter = left.size() < right.size() ? left : right;
  const auto& longer = left.size() < right.size() ? right : left;
  return shorter.size() >= kShortestNumber && longer.size() > shorter.size() &&
         longer.compare(0, shorter.size(), shorter) == 0 &&
         isdigit(static_cast<unsigned char>(longer[shorter.size()])) == 0;
}

bool similarPartNumber(const InventoryItem& item, const string& number) {
  if (!looksLikePartNumber(number)) return false;
  if (differsOnlyInItsEnding(number, item.sku) ||
      differsOnlyInItsEnding(number, item.vendorMetadata.manufacturerPartNumber)) {
    return true;
  }
  // A part typed in by hand is often just called by its number.
  return looksLikePartNumber(item.partName) && item.partName.find(' ') == string::npos &&
         differsOnlyInItsEnding(number, item.partName);
}

bool isDigiKeySupplier(const BomLine& line) { return normalizeKey(line.supplier) == "digikey"; }

// A value match with the ratings taken into account. A part number match is not rated: the number says it all.
CandidateScore rated(CandidateScore scored, const PartRatings& asked, const PartRatings& part) {
  if (scored.score < kBomMatchThreshold) return scored;
  scored.ratings = compareRatings(asked, part);
  if (scored.ratings == RatingFit::VoltageTooLow) return {};
  if (scored.ratings != RatingFit::Fits) scored.score = min(scored.score, scored.valueDifference == 0.0 ? 69 : 61);
  return scored;
}

}  // namespace

CandidateScore scoreItem(const InventoryItem& item, const BomLine& line, const string& bomPackage,
                         optional<double> bomValue, ValueKind bomKind, const PartRatings& asked,
                         const ItemValueCache& cache) {
  // Identifier matches decide alone, each against its named field. A part number is never a value.
  if (samePartNumber(line.designation, item.sku) || samePartNumber(line.designation, item.digikeyPartNumber)) {
    return {100, true};
  }
  if (!line.manufacturerPartNumber.empty() &&
      (samePartNumber(line.manufacturerPartNumber, item.sku) ||
       samePartNumber(line.manufacturerPartNumber, item.vendorMetadata.manufacturerPartNumber))) {
    return {100, true};
  }
  if (isDigiKeySupplier(line) && !line.supplierPartNumber.empty() &&
      samePartNumber(line.supplierPartNumber, digiKeyNumberOf(item))) {
    return {100, true};
  }
  if (!line.supplierPartNumber.empty() && !isDigiKeySupplier(line)) {
    // A TME symbol or Mouser number counts as the item's source or as a vendor record
    // kept beside another source.
    const bool tmeLine = normalizeKey(line.supplier) == "tme";
    const bool mouserLine = normalizeKey(line.supplier) == "mouser";
    if (samePartNumber(line.supplierPartNumber, item.sku) ||
        (tmeLine && samePartNumber(line.supplierPartNumber, tmeProductSymbol(item))) ||
        (mouserLine && samePartNumber(line.supplierPartNumber, mouserPartNumberOf(item))) ||
        (!item.vendorMetadata.provider.empty() &&
         normalizeKey(item.vendorMetadata.provider) == normalizeKey(line.supplier) &&
         samePartNumber(line.supplierPartNumber, item.vendorMetadata.providerProductNumber))) {
      return {100, true};
    }
  }
  if (!line.manufacturerPartNumber.empty() && partNameHasToken(item, line.manufacturerPartNumber)) {
    return {85, true};
  }
  if (looksLikePartNumber(line.designation) && partNameHasToken(item, line.designation)) {
    return {85, true};
  }

  if (similarPartNumber(item, line.manufacturerPartNumber.empty() ? line.designation : line.manufacturerPartNumber)) {
    const auto package = itemPackage(item);
    if (bomPackage.empty() || !package || packageMatches(bomPackage, *package)) return {69, false, 0.0, true};
  }

  if (!bomValue) {
    return {0, false};
  }
  return rated(evaluateScoredCandidate(item, bomPackage, bomValue, cache.valueFor(bomKind)), asked, cache.ratings);
}

int saturatingAdd(int lhs, int rhs) {
  if (lhs < 0 || rhs < 0) return numeric_limits<int>::min();
  if (lhs > numeric_limits<int>::max() - rhs) return numeric_limits<int>::max();
  return lhs + rhs;
}

int saturatingMultiplyNonNegative(int lhs, int rhs) {
  if (lhs <= 0 || rhs <= 0) return 0;
  if (lhs > numeric_limits<int>::max() / rhs) return numeric_limits<int>::max();
  return lhs * rhs;
}

}  // namespace inventatory::bom_match_detail
