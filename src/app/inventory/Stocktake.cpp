// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "app/inventory/Stocktake.h"

#include <algorithm>
#include <limits>

namespace inventatory {

int StocktakeCount::result(int quantity) const {
  const auto now = static_cast<long long>(pieces) + quantity - inStock;
  return static_cast<int>(std::clamp<long long>(now, 0, std::numeric_limits<int>::max()));
}

int applyStocktakeCounts(Stocktake& stocktake, InventoryStore& store, std::time_t now) {
  int changed = 0;
  for (auto& item : store.items()) {
    const auto count = stocktake.counts.find(item.id);
    if (count == stocktake.counts.end()) continue;
    const int quantity = count->second.result(item.quantity);
    count->second = {quantity, quantity};
    if (quantity == item.quantity) continue;
    item.quantity = quantity;
    item.lastUpdated = now;
    reconcileRackAssignment(store, item);
    ++changed;
  }
  return changed;
}

}  // namespace inventatory
