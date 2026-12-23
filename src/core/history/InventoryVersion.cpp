// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - appending a commit to the inventory history.

#include "core/history/InventoryVersionInternal.h"
#include "core/history/InventoryVersionRows.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace inventatory {

using namespace std;

namespace {

// Only the parts and racks named in `rows`, as `state` has them.
bool parseTouched(const vector<HistoryRow>& rows, const HistoryState& state, InventoryStore& store) {
  HistoryState touched;
  for (const auto& row : rows) {
    const auto& records = row.entity == HistoryEntity::Item ? state.items : state.racks;
    const auto found = records.find(row.id);
    if (found == records.end()) continue;
    (row.entity == HistoryEntity::Item ? touched.items : touched.racks).insert(*found);
  }
  return parseHistoryState(touched, store);
}

}  // namespace

bool ensureInventoryCommitSchema(SqliteConnection& connection) {
  return ensureInventoryDatabaseSchema(connection);
}

bool writeInventoryCommit(SqliteConnection& connection, const vector<InventoryItem>& items,
                          const vector<InventatoryRack>& racks, const InventoryCommitDraft& draft,
                          InventoryCommit& committed) {
  // Refuse a snapshot that history validation rejects; it would make the database unloadable.
  InventoryStore snapshot;
  snapshot.items() = items;
  snapshot.racks() = racks;
  if (!validateSnapshotSemantics(snapshot, nullptr)) return false;

  SqliteStatement latestStatement;
  if (sqliteApi().prepare_v2(connection.db,
                              "SELECT commit_id, sequence FROM inventatory_inventory_commits "
                              "ORDER BY sequence DESC LIMIT 1",
                              -1, &latestStatement.stmt, nullptr) != SQLITE_OK) {
    return false;
  }

  string parentId;
  uint64_t sequence = 1;
  const int latestStep = sqliteApi().step(latestStatement.stmt);
  if (latestStep == SQLITE_ROW) {
    parentId = sqliteText(latestStatement.stmt, 0);
    if (!sqliteUInt64(latestStatement.stmt, 1, sequence) || sequence >= static_cast<uint64_t>(numeric_limits<sqlite3_int64>::max())) {
      return false;
    }
    ++sequence;
  } else if (latestStep != SQLITE_DONE) {
    return false;
  }

  // What changed comes from the stored parent, not the caller's in-memory baseline.
  HistoryState parent;
  HistoryState current;
  if (!readHistoryState(connection, sequence - 1, parent)) return false;
  for (const auto& item : items) current.items[item.id] = serializeItem(item);
  for (const auto& rack : racks) current.racks[rack.id] = serializeRackSnapshot(rack);
  const auto rows = historyRowsBetween(parent, current);

  InventoryCommitDraft counted = draft;
  if (!parentId.empty()) {
    InventoryStore before;
    InventoryStore after;
    if (!parseTouched(rows, parent, before) || !parseTouched(rows, current, after)) return false;
    countChangedEntities(inventoryCommitDiff(before, after), counted.changedItemCount, counted.changedRackCount);
    if (counted.changedItemCount == 0 && counted.changedRackCount == 0 && !draft.checkpoint) {
      committed = {};
      return true;
    }
  }

  InventoryCommit next;
  next.id = makeId();
  next.parentId = move(parentId);
  next.sequence = sequence;
  next.timestamp = time(nullptr);
  next.source = trim(draft.source).empty() ? "manual" : trim(draft.source);
  next.reference = draft.reference;
  next.message = trim(draft.message).empty() ? "Inventory updated" : trim(draft.message);
  next.checkpoint = draft.checkpoint;
  next.corrective = draft.corrective;
  next.revertedCommitId = draft.revertedCommitId;
  next.changedItemCount = counted.changedItemCount;
  next.changedRackCount = counted.changedRackCount;

  SqliteStatement statement;
  const char* sql = R"SQL(
    INSERT INTO inventatory_inventory_commits (
      commit_id, sequence, parent_id, committed_at, source, reference, message,
      checkpoint, corrective, reverted_commit_id, changed_item_count, changed_rack_count, snapshot_version
    ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 1)
  )SQL";
  if (sqliteApi().prepare_v2(connection.db, sql, -1, &statement.stmt, nullptr) != SQLITE_OK) return false;
  sqliteApi().bind_text(statement.stmt, 1, next.id.c_str(), -1, SQLITE_TRANSIENT);
  sqliteApi().bind_int64(statement.stmt, 2, static_cast<sqlite3_int64>(next.sequence));
  sqliteApi().bind_text(statement.stmt, 3, next.parentId.c_str(), -1, SQLITE_TRANSIENT);
  sqliteApi().bind_int64(statement.stmt, 4, static_cast<sqlite3_int64>(next.timestamp));
  sqliteApi().bind_text(statement.stmt, 5, next.source.c_str(), -1, SQLITE_TRANSIENT);
  sqliteApi().bind_text(statement.stmt, 6, next.reference.c_str(), -1, SQLITE_TRANSIENT);
  sqliteApi().bind_text(statement.stmt, 7, next.message.c_str(), -1, SQLITE_TRANSIENT);
  sqliteApi().bind_int(statement.stmt, 8, next.checkpoint ? 1 : 0);
  sqliteApi().bind_int(statement.stmt, 9, next.corrective ? 1 : 0);
  sqliteApi().bind_text(statement.stmt, 10, next.revertedCommitId.c_str(), -1, SQLITE_TRANSIENT);
  sqliteApi().bind_int64(statement.stmt, 11, static_cast<sqlite3_int64>(next.changedItemCount));
  sqliteApi().bind_int64(statement.stmt, 12, static_cast<sqlite3_int64>(next.changedRackCount));
  if (sqliteApi().step(statement.stmt) != SQLITE_DONE) return false;

  if (!insertHistoryRows(connection, next.sequence, rows)) return false;

  committed = move(next);
  return true;
}

}  // namespace inventatory
