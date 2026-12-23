// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

// Inventatory - one physical count of the whole stock, from T until S has saved it or Q gave it up.
//
// Counting changes nothing. S puts the counts into the stock and saves. If that save fails, the count
// stays open: S tries again, also with parts counted anew, and Q takes the counts back out.
// Main loop only.

#include "app/persistence/InventorySaver.h"
#include "core/inventory/Inventory.h"

#include <ctime>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace inventatory {

struct Stocktake {
  bool active = false;
  bool commitPending = false;  // S was pressed and not everything was saved
  std::string sessionId;
  std::unordered_map<std::string, int> counts;   // by item id
  std::unordered_map<std::string, int> applied;  // the counts that S has already put into the stock

  // What Q goes back to, as long as the counts are not on disk.
  std::optional<InventoryBefore> before;
  std::vector<ActivityEntry> activitiesBefore;
};

// Puts every count that is not in the stock yet into `store`. Returns how many quantities changed. A
// count that was put in before is left alone: a scan may have changed that part since.
int applyStocktakeCounts(Stocktake& stocktake, InventoryStore& store, std::time_t now);

}  // namespace inventatory
