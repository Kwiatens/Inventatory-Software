// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "core/bom/BomMatch.h"

#include <initializer_list>
#include <string>
#include <vector>

namespace inventatory::bom_match_detail {

inline const std::initializer_list<const char*> kChipCodes = {"01005", "0201", "0402", "0603", "0805", "1206",
                                                              "1210",  "1806", "1812", "2010", "2512"};

inline const std::initializer_list<const char*> kPackageFamilies = {"HTSSOP", "TSSOP", "TSOT", "SSOP", "MSOP", "SOIC",
                                                                    "SOT",    "SOD",   "SOP",  "QFN",  "DFN",  "TQFP",
                                                                    "LQFP",   "QFP",   "BGA",  "WSON", "VSON", "SC",
                                                                    "TO",     "DIP",   "PDIP"};

std::vector<std::string> splitOnUnderscore(const std::string& value);
std::string diameterToken(const std::vector<std::string>& tokens);
std::string pinCountToken(const std::vector<std::string>& tokens);
// How the text around a number was written, which decides the letters it may use.
enum class NumberNotation {
  Unitless,    // "4k7", "10", "R280": a bare resistor value
  Resistance,  // explicit ohm unit
  Reactive,    // explicit F, H or Hz unit
};
std::optional<double> parseNumberWithMultiplier(const std::string& body, NumberNotation notation);
std::optional<double> itemValueFor(const InventoryItem& item, ValueKind kind);

struct ItemValueCache {
  std::optional<double> capacitance;
  std::optional<double> resistance;
  std::optional<double> inductance;
  std::optional<double> frequency;
  PartRatings ratings;

  std::optional<double> valueFor(ValueKind kind) const {
    switch (kind) {
      case ValueKind::Capacitance: return capacitance;
      case ValueKind::Resistance: return resistance;
      case ValueKind::Inductance: return inductance;
      case ValueKind::Frequency: return frequency;
      case ValueKind::None:
      default: return std::nullopt;
    }
  }
};

ItemValueCache precomputeItemValues(const InventoryItem& item);

std::optional<std::string> itemPackage(const InventoryItem& item);
// Equal after case and separators are removed. Empty never matches.
bool samePartNumber(const std::string& lhs, const std::string& rhs);
// True when compacted `needle` is a whole word of `text`, split on spaces, commas, semicolons.
bool partNumberWordIn(const std::string& text, const std::string& needle);
bool partNameHasToken(const InventoryItem& item, const std::string& designation);

// Best score for a line; `identity` is set when it came from an identifier match.
struct CandidateScore {
  int score = 0;
  bool identity = false;
  double valueDifference = 0.0;  // see BomMatchCandidate
  bool similarNumber = false;
  RatingFit ratings = RatingFit::Fits;
};
CandidateScore scoreItem(const InventoryItem& item, const BomLine& line, const std::string& bomPackage,
                         std::optional<double> bomValue, ValueKind bomKind, const PartRatings& asked,
                         const ItemValueCache& cache);
int saturatingAdd(int lhs, int rhs);
int saturatingMultiplyNonNegative(int lhs, int rhs);

}  // namespace inventatory::bom_match_detail
