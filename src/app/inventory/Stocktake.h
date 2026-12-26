// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

// One physical count of the whole stock, from T until S has saved it or the user gave it up.
//
// Counting changes nothing. S puts the counts into the stock and saves. Scans go on in the meantime, so what
// comes in after a part was counted is added to its count. If the save fails, the count stays open: S tries
// again, also with parts counted anew, and giving it up takes the counts back out.
// Main loop only.

#include "app/persistence/InventorySaver.h"
#include "core/inventory/Inventory.h"

#include <ctime>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace inventatory {

struct StocktakeCount {
  int pieces = 0;   // what the user found
  int inStock = 0;  // what the app had when they counted
  // The count as of now, with everything that has changed since.
  int result(int quantity) const;
};

struct Stocktake {
  bool active = false;
  bool commitPending = false;  // S was pressed and not everything was saved
  bool askingToStop = false;   // Esc was pressed with counts in it: Y drops them
  std::string sessionId;
  std::unordered_map<std::string, StocktakeCount> counts;  // by item id

  // What giving it up goes back to, as long as the counts are not on disk.
  std::optional<InventoryBefore> before;
  std::vector<ActivityEntry> activitiesBefore;
};

// Puts every count that is not in the stock yet into `store`. Returns how many quantities changed. Doing it
// again changes nothing, also when a scan has changed a part since.
int applyStocktakeCounts(Stocktake& stocktake, InventoryStore& store, std::time_t now);

}  // namespace inventatory
