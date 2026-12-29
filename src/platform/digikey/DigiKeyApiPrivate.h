// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "core/parts/PhysicalValue.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/web/Http.h"
#include "platform/web/Json.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace inventatory {
namespace digikey_detail {

using namespace web_api;

struct SearchMatch {
  string productNumber;
  // Every DigiKey number the product is sold under (one per packaging variation).
  vector<string> productNumbers;
  string manufacturerId;
  string manufacturerPartNumber;
  string productDescription;
  string detailedDescription;
};

inline constexpr std::size_t kMaximumCategoryPathEntries = 256;
vector<string> extractCategoryPath(const JsonPtr& product);

using value_text::looksLikeFrequencyValue;
using value_text::looksLikeInductanceValue;
optional<string> readParameterText(const JsonPtr& entry, const string& label);
bool looksLikePackagingType(const string& value);
// Looks up a parameter by label. Exact labels beat substring matches; `accept` skips entries.
optional<string> readParameterValue(const JsonPtr& product, initializer_list<const char*> names,
                                    const std::function<bool(const string&)>& accept = {});
optional<string> extractInductanceFromText(const string& text);
// Package name (SOT-23, 0805, QFN-32, ...) in product text; only a bounded prefix is searched.
optional<string> extractComponentPackageFromText(const string& text);

optional<SearchMatch> resolveSearchResult(const JsonPtr& root, const string& query);
// Every product of a keyword search answer, each parsed as a details answer is. Exact matches come first;
// a product listed in both buckets is kept once.
vector<DigiKeyProductDetails> parseSearchProducts(const JsonPtr& root);
DigiKeyProductDetails parseProductDetails(const string& lookupKey, const JsonPtr& root);

// Blanks invalid display-only numbers (stock, lead time, price) instead of discarding the product.
// Returns true when something was cleared.
bool clearInvalidOptionalFields(DigiKeyProductDetails& details);
// Seconds a token may be reused: expires_in less a margin, or a default if unusable.
int tokenLifetimeSeconds(const string& expiresIn);

}  // namespace digikey_detail
}  // namespace inventatory
