// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// How inventory history is stored: one row per part or rack that a commit changed.
//
// The inventory at commit 57 is the newest row of every part and rack with a sequence of 57 or
// less. A row without data means the part or rack was removed in that commit. A commit that
// changed two parts therefore costs two rows, however large the inventory is.
//
// Databases up to schema version 2 stored every part again in every commit. They are read
// through the same rows (only what differs from the commit before), which is also how they are
// upgraded.

#pragma once

#include "core/inventory/Inventory.h"
#include "core/storage/InventorySqlite.h"

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace inventatory {

enum class HistoryEntity { Item, Rack };

// One part or rack as a commit left it. `data` is the serialized record, unused when `removed`.
struct HistoryRow {
  HistoryEntity entity = HistoryEntity::Item;
  std::string id;
  std::string data;
  bool removed = false;
};

// Serialized records by ID.
struct HistoryState {
  std::map<std::string, std::string> items;
  std::map<std::string, std::string> racks;
};

// The rows that turn `before` into `after`.
std::vector<HistoryRow> historyRowsBetween(const HistoryState& before, const HistoryState& after);
void applyHistoryRows(HistoryState& state, const std::vector<HistoryRow>& rows);

bool insertHistoryRows(SqliteConnection& connection, std::uint64_t sequence, const std::vector<HistoryRow>& rows);
// The inventory as commit `sequence` left it; 0 gives an empty one.
bool readHistoryState(SqliteConnection& connection, std::uint64_t sequence, HistoryState& state);
bool readHistoryRows(SqliteConnection& connection, std::uint64_t sequence, std::vector<HistoryRow>& rows);
// The full snapshot of one commit, from a database up to schema version 2.
bool readLegacySnapshot(SqliteConnection& connection, const std::string& commitId, HistoryState& state);

bool parseHistoryState(const HistoryState& state, InventoryStore& store);
bool parseHistoryRow(const HistoryRow& row, InventoryItem& item, InventatoryRack& rack);
// The inventory `rows` make of `before`, reading only what changed. `before` comes from
// parseHistoryState(), which leaves its records in ID order, and so does the result.
bool parseHistoryStep(const InventoryStore& before, const std::vector<HistoryRow>& rows, InventoryStore& after);

// Fills the version table from the full snapshots of a schema version 2 database and drops them.
// Runs inside the caller's transaction. Every commit is read back and compared before the drop.
bool convertSnapshotsToHistoryRows(SqliteConnection& connection);

// Follows the history from the first commit on, checking each step the way a full snapshot check
// would, but looking only at the parts and racks a commit touched.
class HistoryReplay {
 public:
  // False when a row is malformed or leaves an inventory validateSnapshotSemantics() refuses.
  bool apply(const std::vector<HistoryRow>& rows, std::vector<InventoryFieldChange>& changes, std::string& error);

 private:
  bool claimItem(const InventoryItem& item, std::string& error);
  void releaseItem(const InventoryItem& item);

  std::unordered_map<std::string, InventoryItem> items_;
  std::unordered_map<std::string, InventatoryRack> racks_;
  // What must be unique across the inventory: IDs, codes and rack slots in use.
  std::unordered_set<std::string> claimed_;
};

}  // namespace inventatory
