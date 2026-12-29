// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "platform/digikey/DigiKeyApiPrivate.h"
#include "core/text/AsciiText.h"

#include "core/parts/PartDescriptor.h"
#include "platform/system/Environment.h"

#include <algorithm>
#include <cctype>
#include <utility>

namespace inventatory {
using namespace std;
namespace digikey_detail {

namespace {

void appendCategoryPathFromNode(const JsonPtr& node, vector<string>& path) {
  if (node == nullptr || path.size() >= kMaximumCategoryPathEntries) {
    return;
  }
  if (const auto name = readFirstMember(node, {"Name", "CategoryName"}); name.has_value()) {
    if (path.empty() || path.back() != *name) {
      path.push_back(*name);
    }
  }
  if (const auto* children = asArray(findMember(node, "Children") == nullptr ? nullptr : *findMember(node, "Children"));
      children != nullptr) {
    for (const auto& child : *children) {
      if (path.size() >= kMaximumCategoryPathEntries) break;
      appendCategoryPathFromNode(child, path);
    }
  }
}

}  // namespace

vector<string> extractCategoryPath(const JsonPtr& product) {
  for (const auto* key : {"Category", "ProductCategory"}) {
    if (const auto* node = findMember(product, key); node != nullptr) {
      vector<string> path;
      appendCategoryPathFromNode(*node, path);
      if (!path.empty()) {
        return path;
      }
    }
  }

  if (const auto* taxonomy = asArray(
          findMember(product, "LimitedTaxonomy") == nullptr ? nullptr : *findMember(product, "LimitedTaxonomy"));
      taxonomy != nullptr && !taxonomy->empty()) {
    vector<string> path;
    for (const auto& node : *taxonomy) {
      appendCategoryPathFromNode(node, path);
    }
    if (!path.empty()) {
      return path;
    }
  }

  if (const auto* classifications = asArray(
          findMember(product, "Classifications") == nullptr ? nullptr : *findMember(product, "Classifications"));
      classifications != nullptr && !classifications->empty()) {
    vector<string> path;
    for (const auto& node : *classifications) {
      appendCategoryPathFromNode(node, path);
    }
    if (!path.empty()) {
      return path;
    }
  }

  return {};
}

optional<string> readParameterText(const JsonPtr& entry, const string& label) {
  vector<string> candidates;
  for (const auto* key : {"ParameterValue", "ValueText", "Value"}) {
    if (const auto* member = findMember(entry, key); member != nullptr) {
      const auto text = valueText(*member);
      if (!text.empty()) {
        candidates.push_back(text);
      }
    }
  }

  if (candidates.empty()) {
    return nullopt;
  }

  const auto normalizedLabel = normalizeKey(label);
  const auto chooseFirstMatching = [&](auto predicate) -> optional<string> {
    for (const auto& candidate : candidates) {
      if (predicate(candidate)) {
        return candidate;
      }
    }
    return nullopt;
  };

  if (normalizedLabel.find("inductance") != string::npos || normalizedLabel == "l") {
    if (const auto inductance = chooseFirstMatching(looksLikeInductanceValue); inductance.has_value()) {
      return inductance;
    }
    if (const auto nonFrequency = chooseFirstMatching(
            [&](const string& candidate) { return !looksLikeFrequencyValue(candidate); });
        nonFrequency.has_value()) {
      return nonFrequency;
    }
    return nullopt;
  }

  if (normalizedLabel.find("frequency") != string::npos || normalizedLabel == "f") {
    if (const auto frequency = chooseFirstMatching(looksLikeFrequencyValue); frequency.has_value()) {
      return frequency;
    }
  }

  return candidates.front();
}

bool looksLikePackagingType(const string& value) {
  const auto normalized = normalizeKey(value);
  if (normalized.empty()) {
    return false;
  }

  static const initializer_list<const char*> kPackagingTokens = {"tapeandreel", "cuttape", "digireel", "reel",  "tube",
                                                                 "tray",        "bulk",    "bag",      "strip", "ammo",
                                                                 "box",         "loose",   "pack"};
  return any_of(kPackagingTokens.begin(), kPackagingTokens.end(),
                [&](const char* token) { return normalized == token || normalized.find(token) != string::npos; });
}

optional<string> readParameterValue(const JsonPtr& product, initializer_list<const char*> names,
                                    const function<bool(const string&)>& accept) {
  const auto* entries = asArray(findMember(product, "Parameters") == nullptr ? nullptr
                                                                             : *findMember(product, "Parameters"));
  if (entries == nullptr) {
    return nullopt;
  }

  // An exact label beats a loose one: "Package" must not shadow "Package / Case" by list order.
  for (const bool exact : {true, false}) {
    for (const auto& entry : *entries) {
      const auto label = readFirstMember(entry, {"Parameter", "ParameterText"});
      const auto value = readParameterText(entry, label.value_or(""));
      if (!label.has_value() || !value.has_value()) {
        continue;
      }

      const auto normalizedLabel = normalizeKey(*label);
      if (normalizedLabel.empty()) {
        continue;  // a label such as "-" would otherwise match every needle
      }
      for (const auto* name : names) {
        const auto normalizedNeedle = normalizeKey(name);
        const bool matches = exact ? normalizedLabel == normalizedNeedle
                                   : normalizedLabel.find(normalizedNeedle) != string::npos ||
                                         normalizedNeedle.find(normalizedLabel) != string::npos;
        if (!matches) continue;
        const auto trimmed = trim(*value);
        if (!trimmed.empty() && (!accept || accept(trimmed))) {
          return trimmed;
        }
      }
    }
  }

  return nullopt;
}

namespace {

bool tokenAppears(const string& haystack, const string& needle) {
  const auto normalizedHaystack = normalizeKey(haystack);
  const auto normalizedNeedle = normalizeKey(needle);
  return !normalizedNeedle.empty() && normalizedHaystack.find(normalizedNeedle) != string::npos;
}

int scoreSearchMatch(const SearchMatch& match, const string& query, bool exactBucket) {
  const auto normalizedQuery = normalizeKey(query);
  const auto queryTokens = normalizedWords(query);

  const auto scoreCandidate = [&](const string& candidate, int exactScore, int containsScore) {
    int score = 0;
    const auto normalizedCandidate = normalizeKey(candidate);
    if (normalizedCandidate.empty()) {
      return score;
    }
    if (!normalizedQuery.empty() && normalizedCandidate == normalizedQuery) {
      score += exactScore;
    } else if (!normalizedQuery.empty() && (normalizedCandidate.find(normalizedQuery) != string::npos ||
                                            normalizedQuery.find(normalizedCandidate) != string::npos)) {
      score += containsScore;
    }
    for (const auto& token : queryTokens) {
      if (token.size() >= 2 && normalizedCandidate.find(token) != string::npos) {
        score += 8;
      }
    }
    return score;
  };

  int score = exactBucket ? 20 : 0;
  score += scoreCandidate(match.productNumber, 120, 80);
  score += scoreCandidate(match.manufacturerPartNumber, 140, 90);
  score += scoreCandidate(match.productDescription, 40, 25);
  score += scoreCandidate(match.detailedDescription, 30, 20);

  for (const auto& token : queryTokens) {
    if (token.size() >= 2 &&
        (tokenAppears(match.productNumber, token) || tokenAppears(match.manufacturerPartNumber, token))) {
      score += 15;
    }
    if (token.size() >= 2 && tokenAppears(match.productDescription, token)) {
      score += 4;
    }
  }

  return score;
}

optional<SearchMatch> extractSearchMatch(const JsonPtr& product) {
  SearchMatch match;
  match.manufacturerId = readPath(product, {"Manufacturer", "Id"}).value_or("");
  match.manufacturerPartNumber = readPath(product, {"ManufacturerProductNumber"}).value_or("");
  match.productDescription = readPath(product, {"Description", "ProductDescription"}).value_or("");
  match.detailedDescription = readPath(product, {"Description", "DetailedDescription"}).value_or("");

  const auto* variations = asArray(
      findMember(product, "ProductVariations") == nullptr ? nullptr : *findMember(product, "ProductVariations"));
  if (variations != nullptr) {
    for (const auto& variation : *variations) {
      if (const auto number = readFirstMember(variation, {"DigiKeyProductNumber"});
          number.has_value() && !number->empty()) {
        match.productNumbers.push_back(*number);
      }
    }
    if (!match.productNumbers.empty()) {
      match.productNumber = match.productNumbers.front();
      return match;
    }
  }

  if (const auto directNumber = readFirstMember(product, {"DigiKeyProductNumber"});
      directNumber.has_value() && !directNumber->empty()) {
    match.productNumber = *directNumber;
    match.productNumbers.push_back(*directNumber);
    return match;
  }

  if (const auto mpn = readPath(product, {"ManufacturerProductNumber"}); mpn.has_value() && !mpn->empty()) {
    match.productNumber = *mpn;
    return match;
  }

  return nullopt;
}

// Accept a keyword result only if the query is one of its DigiKey numbers or its MPN.
// A weaker match could merge another part's data.
optional<string> identifiedProductNumber(const SearchMatch& match, const string& query) {
  const auto wanted = normalizeKey(query);
  if (wanted.empty()) return nullopt;
  for (const auto& number : match.productNumbers) {
    if (normalizeKey(number) == wanted) return number;
  }
  if (normalizeKey(match.manufacturerPartNumber) == wanted) return match.productNumber;
  return nullopt;
}

}  // namespace

optional<SearchMatch> resolveSearchResult(const JsonPtr& root, const string& query) {
  optional<SearchMatch> bestMatch;
  int bestScore = 0;

  const auto considerMatches = [&](const JsonValue::Array* products, bool exactBucket) {
    if (products == nullptr) {
      return;
    }
    for (const auto& product : *products) {
      if (auto match = extractSearchMatch(product); match.has_value()) {
        const auto identified = identifiedProductNumber(*match, query);
        if (!identified.has_value()) continue;
        match->productNumber = *identified;
        const int score = scoreSearchMatch(*match, query, exactBucket);
        if (score > bestScore) {
          bestScore = score;
          bestMatch = move(*match);
        }
      }
    }
  };

  considerMatches(asArray(findMember(root, "ExactMatches") == nullptr ? nullptr : *findMember(root, "ExactMatches")),
                  true);
  considerMatches(asArray(findMember(root, "Products") == nullptr ? nullptr : *findMember(root, "Products")), false);

  if (bestScore <= 0) {
    return nullopt;
  }
  return bestMatch;
}

}  // namespace digikey_detail
}  // namespace inventatory
