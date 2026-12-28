// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

// What the user has counted and not saved yet.
//
// Counting changes nothing in the stock until the counts are saved. Scans go on in the meantime, so what comes in
// after a part was counted is added to its count. Main loop only.

#include "core/inventory/Inventory.h"

#include <ctime>
#include <string>
#include <unordered_map>

namespace inventatory {

struct StocktakeCount {
  int pieces = 0;   // what the user found
  int inStock = 0;  // what the app had when they counted
  // The count as of now, with everything that has changed since.
  int result(int quantity) const;
};

using StocktakeCounts = std::unordered_map<std::string, StocktakeCount>;  // by item id

// Puts every count that is not in the stock yet into `store`. Returns how many quantities changed. Doing it
// again changes nothing, also when a scan has changed a part since.
int applyStocktakeCounts(StocktakeCounts& counts, InventoryStore& store, std::time_t now);

}  // namespace inventatory
