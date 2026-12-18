// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

// Inventatory - writing the live inventory to inventory.db, without the App.
//
// App::saveInventoryState() first calls saveInventoryChanges() for inventory.db, then saves printer
// settings, scanner settings, application settings and activity history on their own. Only the
// first of these decides whether the inventory is durable: a later settings failure leaves the
// stock change on disk. Tests call the same function, so a failed write followed by a retry is
// checked in the code the application runs.

#include "core/inventory/Inventory.h"

#include <filesystem>

namespace inventatory {

struct InventorySaveStep {
  // True when inventory.db now holds `live`. When false nothing was written.
  bool inventorySaved = false;
  // True when the write records a history commit (field changes or a checkpoint). A failed write
  // of this kind keeps `draft` for the retry so the commit keeps its source and message.
  bool needsCommit = false;
  // The draft as written, with the default message filled in when the caller gave none.
  InventoryCommitDraft draft;
};

// Writes `live` to `inventoryPath` in one transaction with the stock movements and history
// commit that lead from `saved`, the inventory last written. It first gives new items their
// identifiers and places them in their racks, in `live` itself, as the App always has.
// With `savedValid` false the previous state is unknown: no movements or field changes are
// recorded, and only a checkpoint draft records a commit. The caller publishes `live` as saved
// only when `inventorySaved` is true; a retry after a failure computes the movements again from
// the same `saved`, so the change is recorded once.
InventorySaveStep saveInventoryChanges(const std::filesystem::path& inventoryPath, InventoryStore& live,
                                       const InventoryStore& saved, bool savedValid,
                                       const InventoryCommitDraft& draft);

}  // namespace inventatory
