// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Reading voltage, tolerance and dielectric from a BOM line or a stock part, and comparing the two.

#include "core/bom/BomRatings.h"

#include "BomMatchPrivate.h"
#include "core/inventory/ParameterLookup.h"
#include "core/parts/DecimalParse.h"
#include "core/text/AsciiText.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <initializer_list>
#include <regex>
#include <vector>

namespace inventatory {

using namespace std;

namespace {

// Descriptions are cut here, which bounds the work on an oversized one.
constexpr size_t kMaximumRatedText = 512;

// The names a part's parameters can state these ratings under, the one read first in front.
const initializer_list<const char*> kVoltageNames = {"Voltage - Rated",     "Rated Voltage", "Voltage Rating",
                                                     "Voltage Rating - DC", "Voltage",       "Operating Voltage"};
const initializer_list<const char*> kDielectricNames = {"Temperature Coefficient", "Dielectric"};

bool isDigitAt(const string& text, size_t index) {
  return index < text.size() && isdigit(static_cast<unsigned char>(text[index])) != 0;
}

double decimalIn(string text) {
  replace(text.begin(), text.end(), ',', '.');
  double number = 0.0;
  parseClassicDecimal(text, number);
  return number;
}

// Takes a word that states a rating into `ratings`. False for any other word.
bool readRatingWord(const string& word, PartRatings& ratings) {
  static const regex volts(R"(^(?:dc)?(\d+(?:[.,]\d+)?)(k?)(?:v|volts?)(?:dc)?$)", regex::icase);
  static const regex voltsBetween(R"(^(\d+)v(\d+)$)", regex::icase);  // "6V3"
  static const regex percent(R"(^(\d+(?:[.,]\d+)?)%$)");
  static const regex dielectric(R"(^(X[5-8][RSTUP]|C0G|NP0|COG|NPO|Y5V|Z5U)$)", regex::icase);
  smatch m;
  if (regex_match(word, m, volts)) {
    if (!ratings.volts) ratings.volts = decimalIn(m[1]) * (m[2].length() > 0 ? 1000.0 : 1.0);
  } else if (regex_match(word, m, voltsBetween)) {
    if (!ratings.volts) ratings.volts = decimalIn(string(m[1]) + "." + string(m[2]));
  } else if (regex_match(word, m, percent)) {
    if (!ratings.tolerance) ratings.tolerance = decimalIn(m[1]);
  } else if (regex_match(word, dielectric)) {
    const auto name = toUpper(word);
    if (ratings.dielectric.empty()) ratings.dielectric = name == "NP0" || name == "COG" || name == "NPO" ? "C0G" : name;
  } else {
    return false;
  }
  return true;
}

// Power, case size and these words say something about the part too, and are not part of its value.
bool isOtherPartWord(const string& word) {
  static const regex power(R"(^\d+(?:[./]\d+)?m?W$)", regex::icase);
  const auto& codes = bom_match_detail::kChipCodes;
  if (regex_match(word, power) || any_of(codes.begin(), codes.end(), [&](const char* code) { return word == code; }))
    return true;
  const auto name = toLower(word);
  return name == "ceramic" || name == "mlcc" || name == "smd" || name == "smt";
}

void addRatings(const string& text, PartRatings& ratings) {
  for (const auto& word : ratingWords(text)) readRatingWord(word, ratings);
}

// C0G is the most stable of them, and a wider temperature range covers a narrower one.
bool dielectricCovers(const string& part, const string& asked) {
  if (part == asked || part == "C0G") return true;
  if (asked == "X5R") return part == "X7R" || part == "X8R";
  return asked == "X7R" && part == "X8R";
}

}  // namespace

vector<string> ratingWords(string text) {
  text.resize(min(text.size(), kMaximumRatedText));
  // Signs that only say "at least" or "plus or minus".
  for (const auto* sign : {"+/-", "+-", ">=", "\xC2\xB1", "\xE2\x89\xA5"}) {
    for (size_t at = text.find(sign); at != string::npos; at = text.find(sign, at)) text.replace(at, strlen(sign), " ");
  }
  vector<string> words(1);
  for (size_t index = 0; index < text.size(); ++index) {
    const char ch = text[index];
    const bool insideNumber = (ch == ',' || ch == '/') && index > 0 && isDigitAt(text, index - 1) &&
                              isDigitAt(text, index + 1);
    if (!insideNumber && (isspace(static_cast<unsigned char>(ch)) != 0 || string(",;/()[]").find(ch) != string::npos)) {
      words.emplace_back();
    } else {
      words.back().push_back(ch);
    }
  }
  words.erase(remove(words.begin(), words.end(), string()), words.end());
  // "16 V" and "10 %" are one rating.
  for (size_t index = 1; index < words.size(); ++index) {
    const auto unit = toUpper(words[index]);
    const auto& number = words[index - 1];
    const bool ratingUnit = unit == "V" || unit == "VDC" || unit == "VOLT" || unit == "VOLTS" || unit == "%";
    if (!ratingUnit || !isDigitAt(number, number.size() - 1)) continue;
    words[index - 1] += words[index];
    words.erase(words.begin() + static_cast<ptrdiff_t>(index--));
  }
  return words;
}

PartRatings ratingsIn(const string& text) {
  PartRatings ratings;
  addRatings(text, ratings);
  return ratings;
}

RatedValue splitRatings(const string& text) {
  RatedValue split{text, {}};
  if (text.size() > kMaximumRatedText) return split;
  PartRatings ratings;
  string value;
  bool rated = false;
  for (const auto& word : ratingWords(text)) {
    if (readRatingWord(word, ratings)) rated = true;
    else if (!isOtherPartWord(word)) value += word;
  }
  ValueKind kind = ValueKind::None;
  if (!rated || !parseElectricalValue(value, kind)) return split;
  return {value, ratings};
}

PartRatings bomLineRatings(const BomLine& line) {
  const auto split = splitRatings(line.designation);
  // Only for a resistor, capacitor or inductor. Elsewhere a voltage is mostly what the chip puts out. A bare
  // number reads as ohms, so "4017" only counts as one on a reference that starts with R.
  ValueKind kind = ValueKind::None;
  parseElectricalValue(split.value, kind);
  if (kind != ValueKind::Resistance && kind != ValueKind::Capacitance && kind != ValueKind::Inductance) return {};
  const bool bare = split.value.find_first_not_of("0123456789.,") == string::npos;
  if (bare && !line.designators.empty() && toUpper(line.designators.front()).rfind('R', 0) != 0) return {};
  auto ratings = split.ratings;
  addRatings(line.ratings, ratings);
  return ratings;
}

PartRatings itemRatings(const InventoryItem& item) {
  PartRatings ratings;
  // The parameter that is named for a rating counts first, then what is written along with the value.
  addRatings(parameterValue(item, kVoltageNames).value_or(string()), ratings);
  addRatings(parameterValue(item, {"Tolerance"}).value_or(string()), ratings);
  addRatings(parameterValue(item, kDielectricNames).value_or(string()), ratings);
  for (const auto* name : {"Capacitance", "Resistance", "Inductance", "Value"}) {
    addRatings(parameterValue(item, {name}).value_or(string()), ratings);
  }
  addRatings(item.partName, ratings);
  return ratings;
}

void keepRatingNames(const vector<Parameter>& kept, vector<Parameter>& parameters) {
  for (const auto& names : {kVoltageNames, kDielectricNames}) {
    const auto isOne = [&](const Parameter& each) {
      return any_of(names.begin(), names.end(),
                    [&](const char* name) { return normalizeKey(each.name) == normalizeKey(name); });
    };
    if (none_of(kept.begin(), kept.end(), [&](const Parameter& own) { return isOne(own) && !trim(own.value).empty(); }))
      continue;
    const auto secondName = [&](const Parameter& each) {
      return isOne(each) && none_of(kept.begin(), kept.end(), [&](const Parameter& own) {
               return normalizeKey(own.name) == normalizeKey(each.name);
             });
    };
    parameters.erase(remove_if(parameters.begin(), parameters.end(), secondName), parameters.end());
  }
}

RatingFit compareRatings(const PartRatings& asked, const PartRatings& part) {
  constexpr double kSlack = 1e-9;
  if (asked.volts && part.volts && *part.volts < *asked.volts - kSlack) return RatingFit::VoltageTooLow;
  if (asked.volts && !part.volts) return RatingFit::VoltageUnknown;
  if (asked.tolerance && part.tolerance && *part.tolerance > *asked.tolerance + kSlack)
    return RatingFit::WorseTolerance;
  if (!asked.dielectric.empty() && !part.dielectric.empty() && !dielectricCovers(part.dielectric, asked.dielectric))
    return RatingFit::OtherDielectric;
  return RatingFit::Fits;
}

}  // namespace inventatory
