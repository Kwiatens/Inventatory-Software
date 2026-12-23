// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "app/inventory/Stocktake.h"

namespace inventatory {

int applyStocktakeCounts(Stocktake& stocktake, InventoryStore& store, std::time_t now) {
  int changed = 0;
  for (auto& item : store.items()) {
    const auto count = stocktake.counts.find(item.id);
    if (count == stocktake.counts.end()) continue;
    const auto applied = stocktake.applied.find(item.id);
    if (applied != stocktake.applied.end() && applied->second == count->second) continue;
    stocktake.applied[item.id] = count->second;
    if (count->second == item.quantity) continue;
    item.quantity = count->second;
    item.lastUpdated = now;
    reconcileRackAssignment(store, item);
    ++changed;
  }
  return changed;
}

}  // namespace inventatory
