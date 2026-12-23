// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - internal SQLite storage operations used by InventoryStore.

#pragma once

#include "core/inventory/Inventory.h"
#include "core/storage/InventorySqlite.h"

namespace inventatory {

bool ensureInventatoryTableSchema(SqliteConnection& connection);
// Everything that decides whether an inventory opens: stored values, history, identifiers. Reads
// inside the caller's transaction and changes nothing.
bool readInventory(SqliteConnection& connection, InventoryStore& store, string* error = nullptr);
bool readInventoryRevision(SqliteConnection& connection, InventoryRevision& revision);
bool loadRacks(SqliteConnection& connection, std::vector<InventatoryRack>& racks);
// Loads every item, or only the one with `itemId` and those sharing its name when it is given.
bool loadItemsFromInventatoryTable(SqliteConnection& connection, std::vector<InventoryItem>& items,
                                   const std::string& itemId = {});
bool writeInventoryMovements(SqliteConnection& connection, const std::vector<InventoryMovement>& movements);
bool writeItemsToInventatoryTable(
    SqliteConnection& connection, const std::vector<InventoryItem>& items,
    const std::vector<InventatoryRack>& racks, const DeviceEventCommit* deviceEvent = nullptr,
    const std::vector<InventoryMovement>* movements = nullptr,
    const InventoryCommitDraft* commitDraft = nullptr, InventoryCommit* committed = nullptr,
    bool ensureInitialHistory = false, const std::vector<InventoryItem>* initialItems = nullptr,
    const std::vector<InventatoryRack>* initialRacks = nullptr,
    const InventoryStore* expected = nullptr, InventoryWriteFailure* failure = nullptr);

}  // namespace inventatory
