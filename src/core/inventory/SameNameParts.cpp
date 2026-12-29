// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/inventory/SameNameParts.h"

#include <algorithm>

namespace inventatory {

using namespace std;

namespace {

string nameKey(const InventoryItem& item) { return toLower(trim(item.partName)); }

string detailIn(const InventoryItem& item, const vector<const InventoryItem*>& sameName,
                const vector<InventatoryRack>& racks) {
  // `read` gives one property. It helps only when this item has it and no other item has the same.
  const auto unique = [&](const auto& read) {
    const auto own = trim(read(item));
    if (own.empty()) return string();
    const auto wanted = toLower(own);
    const bool shared = any_of(sameName.begin(), sameName.end(), [&](const InventoryItem* other) {
      return other->id != item.id && toLower(trim(read(*other))) == wanted;
    });
    return shared ? string() : own;
  };
  auto detail = unique([](const InventoryItem& part) { return part.vendorMetadata.manufacturerPartNumber; });
  if (detail.empty()) detail = unique([](const InventoryItem& part) { return part.manufacturer; });
  if (detail.empty()) detail = unique([&](const InventoryItem& part) { return storageLocation(part, racks); });
  return detail;
}

}  // namespace

string sameNameDetail(const InventoryItem& item, const vector<InventoryItem>& items,
                      const vector<InventatoryRack>& racks) {
  const auto wanted = nameKey(item);
  if (wanted.empty()) return {};
  vector<const InventoryItem*> sameName;
  for (const auto& other : items) {
    if (other.id != item.id && nameKey(other) == wanted) sameName.push_back(&other);
  }
  return sameName.empty() ? string() : detailIn(item, sameName, racks);
}

}  // namespace inventatory
