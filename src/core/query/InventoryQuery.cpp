// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/inventory/Inventory.h"
#include "core/query/InventoryQueryPrivate.h"
#include "core/parts/PhysicalValue.h"

#include <algorithm>
#include <cstddef>
#include <unordered_set>

namespace inventatory {

using namespace std;

using namespace query_detail;

namespace {}  // namespace

int effectiveReorderThreshold(const InventoryItem& item, int globalThreshold) {
  return item.reorderThreshold > 0 ? item.reorderThreshold : max(0, globalThreshold);
}

bool isLowStock(const InventoryItem& item, int threshold) {
  return effectiveReorderThreshold(item, threshold) > 0 && item.quantity > 0 &&
         item.quantity <= effectiveReorderThreshold(item, threshold);
}

namespace {

bool matchesQueryWithRack(const InventoryItem& item, const string& query, const string& itemRackLocation,
                          int lowStockThreshold) {
  return evaluateQueryWithRack(item, query, itemRackLocation, lowStockThreshold).matched;
}

}  // namespace

bool matchesQuery(const InventoryItem& item, const string& query, int lowStockThreshold) {
  return matchesQueryWithRack(item, query, {}, lowStockThreshold);
}

bool matchesQuery(const InventoryItem& item, const string& query, const vector<InventatoryRack>& racks,
                  int lowStockThreshold) {
  return matchesQueryWithRack(item, query, rackLocations(item, racks), lowStockThreshold);
}

vector<size_t> filterItems(const vector<InventoryItem>& items, const string& query, int lowStockThreshold) {
  vector<size_t> indices;
  const vector<InventatoryRack> racks;
  for (const auto& match : rankedFilterItems(items, query, racks, lowStockThreshold))
    indices.push_back(match.itemIndex);
  return indices;
}

vector<size_t> filterItems(const vector<InventoryItem>& items, const string& query,
                           const vector<InventatoryRack>& racks, int lowStockThreshold) {
  vector<size_t> indices;
  for (const auto& match : rankedFilterItems(items, query, racks, lowStockThreshold))
    indices.push_back(match.itemIndex);
  return indices;
}

vector<InventorySearchMatch> rankedFilterItems(const vector<InventoryItem>& items, const string& query,
                                               const vector<InventatoryRack>& racks, int lowStockThreshold) {
  vector<InventorySearchMatch> matches;
  matches.reserve(items.size());
  if (tokenizeQuery(query).empty()) {
    // No search text: every item matches, so skip the per-item rack lookup and evaluation.
    for (size_t index = 0; index < items.size(); ++index) {
      InventorySearchMatch match;
      match.itemIndex = index;
      matches.push_back(match);
    }
    return matches;
  }
  for (size_t index = 0; index < items.size(); ++index) {
    const auto result = evaluateQueryWithRack(items[index], query, rackLocations(items[index], racks),
                                              lowStockThreshold);
    if (!result.matched) continue;
    InventorySearchMatch match;
    match.itemIndex = index;
    if (result.physical.has_value()) {
      match.band = result.physical->band;
      match.relativeDifference = result.physical->relativeDifference;
      match.signedRelativeDifference = result.physical->signedRelativeDifference;
      match.hasPhysicalComparison = true;
    }
    matches.push_back(match);
  }
  return matches;
}

Summary summarize(const vector<InventoryItem>& items, int lowStockThreshold) {
  Summary summary;
  summary.itemCount = items.size();

  for (const auto& item : items) {
    summary.totalUnits += static_cast<size_t>(max(item.quantity, 0));
    if (isLowStock(item, lowStockThreshold)) {
      ++summary.lowStockCount;
    }
    if (item.hasMissingMetadata()) {
      ++summary.missingMetadataCount;
    }
    if (needsVendorSync(item)) {
      ++summary.unsyncedCount;
    }
  }

  return summary;
}

bool matchesQuery(const InventoryItem& item, const string& query) { return matchesQuery(item, query, 5); }

bool matchesQuery(const InventoryItem& item, const string& query, const vector<InventatoryRack>& racks) {
  return matchesQuery(item, query, racks, 5);
}

vector<size_t> filterItems(const vector<InventoryItem>& items, const string& query) {
  return filterItems(items, query, 5);
}

vector<size_t> filterItems(const vector<InventoryItem>& items, const string& query,
                           const vector<InventatoryRack>& racks) {
  return filterItems(items, query, racks, 5);
}

Summary summarize(const vector<InventoryItem>& items) { return summarize(items, 5); }

}  // namespace inventatory
