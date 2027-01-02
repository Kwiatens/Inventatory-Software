// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/history/InventoryVersionRows.h"

#include "core/history/InventoryVersionInternal.h"
#include "core/inventory/InventoryInternals.h"

#include <algorithm>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <utility>

namespace inventatory {

using namespace std;

namespace {

bool parseRack(const string& line, InventatoryRack& rack) {
  istringstream input(line);
  if (!(input >> quoted(rack.id) >> quoted(rack.code) >> quoted(rack.componentType) >> rack.rows >> rack.columns >>
        rack.createdAt))
    return false;
  input >> ws;
  // Only a rack with a typed slot size has more.
  if (!input.eof() && !(input >> rack.slotWidth >> rack.slotDepth >> rack.slotHeight)) return false;
  input >> ws;
  return input.eof();
}

const char* entityName(HistoryEntity entity) { return entity == HistoryEntity::Item ? "item" : "rack"; }

bool prepare(SqliteConnection& connection, const char* sql, SqliteStatement& statement) {
  return sqliteApi().prepare_v2(connection.db, sql, -1, &statement.stmt, nullptr) == SQLITE_OK;
}

bool bindText(SqliteStatement& statement, int index, const string& value) {
  return sqliteApi().bind_text(statement.stmt, index, value.c_str(), static_cast<int>(value.size()),
                               SQLITE_TRANSIENT) == SQLITE_OK;
}

bool bindSequence(SqliteStatement& statement, int index, uint64_t sequence) {
  return sqliteApi().bind_int64(statement.stmt, index, static_cast<sqlite3_int64>(sequence)) == SQLITE_OK;
}

// Columns: entity_type, entity_id, entity_data.
bool readRow(sqlite3_stmt* statement, HistoryRow& row) {
  if (sqliteApi().column_type(statement, 0) != SQLITE_TEXT || sqliteApi().column_type(statement, 1) != SQLITE_TEXT) {
    return false;
  }
  const auto entity = sqliteText(statement, 0);
  if (entity == "item") row.entity = HistoryEntity::Item;
  else if (entity == "rack") row.entity = HistoryEntity::Rack;
  else return false;
  row.id = sqliteText(statement, 1);
  const auto dataType = sqliteApi().column_type(statement, 2);
  row.removed = dataType == SQLITE_NULL;
  if (!row.removed) {
    if (dataType != SQLITE_TEXT) return false;
    row.data = sqliteText(statement, 2);
  }
  return !row.id.empty();
}

void addDifferences(HistoryEntity entity, const map<string, string>& before, const map<string, string>& after,
                    vector<HistoryRow>& rows) {
  for (const auto& [id, data] : after) {
    const auto old = before.find(id);
    if (old == before.end() || old->second != data) rows.push_back({entity, id, data, false});
  }
  for (const auto& [id, data] : before) {
    if (after.count(id) == 0) rows.push_back({entity, id, {}, true});
  }
}

bool readLegacyTable(SqliteConnection& connection, const char* sql, const string& commitId,
                     map<string, string>& records) {
  SqliteStatement statement;
  if (!prepare(connection, sql, statement) || !bindText(statement, 1, commitId)) return false;
  int stepResult = SQLITE_OK;
  while ((stepResult = sqliteApi().step(statement.stmt)) == SQLITE_ROW) {
    if (sqliteApi().column_type(statement.stmt, 0) != SQLITE_TEXT ||
        sqliteApi().column_type(statement.stmt, 1) != SQLITE_TEXT)
      return false;
    auto id = sqliteText(statement.stmt, 0);
    if (id.empty()) return false;
    records.emplace(move(id), sqliteText(statement.stmt, 1));
  }
  return stepResult == SQLITE_DONE;
}

}  // namespace

vector<HistoryRow> historyRowsBetween(const HistoryState& before, const HistoryState& after) {
  vector<HistoryRow> rows;
  addDifferences(HistoryEntity::Item, before.items, after.items, rows);
  addDifferences(HistoryEntity::Rack, before.racks, after.racks, rows);
  return rows;
}

void applyHistoryRows(HistoryState& state, const vector<HistoryRow>& rows) {
  for (const auto& row : rows) {
    auto& records = row.entity == HistoryEntity::Item ? state.items : state.racks;
    if (row.removed) records.erase(row.id);
    else records[row.id] = row.data;
  }
}

bool insertHistoryRows(SqliteConnection& connection, uint64_t sequence, const vector<HistoryRow>& rows) {
  SqliteStatement statement;
  if (!prepare(connection,
               "INSERT INTO inventatory_history_rows (entity_type, entity_id, sequence, entity_data) "
               "VALUES (?, ?, ?, ?)",
               statement)) {
    return false;
  }
  for (const auto& row : rows) {
    const bool bound = bindText(statement, 1, entityName(row.entity)) && bindText(statement, 2, row.id) &&
                       bindSequence(statement, 3, sequence) &&
                       (row.removed ? sqliteApi().bind_null(statement.stmt, 4) == SQLITE_OK
                                    : bindText(statement, 4, row.data));
    if (!bound || sqliteApi().step(statement.stmt) != SQLITE_DONE) return false;
    sqliteApi().reset(statement.stmt);
    sqliteApi().clear_bindings(statement.stmt);
  }
  return true;
}

bool readHistoryState(SqliteConnection& connection, uint64_t sequence, HistoryState& state) {
  state = {};
  SqliteStatement statement;
  const char* sql = R"SQL(
    SELECT r.entity_type, r.entity_id, r.entity_data
    FROM (SELECT entity_type, entity_id, MAX(sequence) AS newest FROM inventatory_history_rows
          WHERE sequence<=? GROUP BY entity_type, entity_id) latest
    JOIN inventatory_history_rows r ON r.entity_type=latest.entity_type AND r.entity_id=latest.entity_id
                                   AND r.sequence=latest.newest
  )SQL";
  if (!prepare(connection, sql, statement) || !bindSequence(statement, 1, sequence)) return false;
  int stepResult = SQLITE_OK;
  while ((stepResult = sqliteApi().step(statement.stmt)) == SQLITE_ROW) {
    HistoryRow row;
    if (!readRow(statement.stmt, row)) return false;
    if (row.removed) continue;
    auto& records = row.entity == HistoryEntity::Item ? state.items : state.racks;
    records.emplace(move(row.id), move(row.data));
  }
  return stepResult == SQLITE_DONE;
}

bool readHistoryRows(SqliteConnection& connection, uint64_t sequence, vector<HistoryRow>& rows) {
  rows.clear();
  SqliteStatement statement;
  if (!prepare(connection,
               "SELECT entity_type, entity_id, entity_data FROM inventatory_history_rows WHERE sequence=? "
               "ORDER BY entity_type, entity_id",
               statement) ||
      !bindSequence(statement, 1, sequence)) {
    return false;
  }
  int stepResult = SQLITE_OK;
  while ((stepResult = sqliteApi().step(statement.stmt)) == SQLITE_ROW) {
    HistoryRow row;
    if (!readRow(statement.stmt, row)) return false;
    rows.push_back(move(row));
  }
  return stepResult == SQLITE_DONE;
}

bool readLegacySnapshot(SqliteConnection& connection, const string& commitId, HistoryState& state) {
  state = {};
  return readLegacyTable(connection,
                         "SELECT item_id, item_data FROM inventatory_inventory_commit_items WHERE commit_id=?",
                         commitId, state.items) &&
         readLegacyTable(connection,
                         "SELECT rack_id, rack_data FROM inventatory_inventory_commit_racks WHERE commit_id=?",
                         commitId, state.racks);
}

bool parseHistoryRow(const HistoryRow& row, InventoryItem& item, InventatoryRack& rack) {
  if (row.entity == HistoryEntity::Item) return deserializeItemStrict(row.data, item) && item.id == row.id;
  return parseRack(row.data, rack) && rack.id == row.id;
}

bool parseHistoryState(const HistoryState& state, InventoryStore& store) {
  InventoryStore parsed;
  parsed.items().reserve(state.items.size());
  for (const auto& [id, data] : state.items) {
    InventoryItem item;
    if (!deserializeItemStrict(data, item) || item.id != id) return false;
    parsed.items().push_back(move(item));
  }
  for (const auto& [id, data] : state.racks) {
    InventatoryRack rack;
    if (!parseRack(data, rack) || rack.id != id) return false;
    parsed.racks().push_back(move(rack));
  }
  store = move(parsed);
  return true;
}

bool parseHistoryStep(const InventoryStore& before, const vector<HistoryRow>& rows, InventoryStore& after) {
  InventoryStore changed;
  unordered_set<string> touchedItems;
  unordered_set<string> touchedRacks;
  for (const auto& row : rows) {
    (row.entity == HistoryEntity::Item ? touchedItems : touchedRacks).insert(row.id);
    if (row.removed) continue;
    InventoryItem item;
    InventatoryRack rack;
    if (!parseHistoryRow(row, item, rack)) return false;
    if (row.entity == HistoryEntity::Item) changed.items().push_back(move(item));
    else changed.racks().push_back(move(rack));
  }
  // Both sides are in ID order, so one merge puts the changed records in their place.
  const auto mergeInto = [](auto& target, const auto& untouched, const auto& touched, auto& replacements) {
    for (const auto& record : untouched) {
      if (touched.count(record.id) == 0) target.push_back(record);
    }
    const auto middle = static_cast<ptrdiff_t>(target.size());
    target.insert(target.end(), make_move_iterator(replacements.begin()), make_move_iterator(replacements.end()));
    inplace_merge(target.begin(), target.begin() + middle, target.end(),
                  [](const auto& lhs, const auto& rhs) { return lhs.id < rhs.id; });
  };
  after = {};
  after.items().reserve(before.items().size() + changed.items().size());
  mergeInto(after.items(), before.items(), touchedItems, changed.items());
  mergeInto(after.racks(), before.racks(), touchedRacks, changed.racks());
  return true;
}

bool convertSnapshotsToHistoryRows(SqliteConnection& connection) {
  vector<pair<uint64_t, string>> commits;
  {
    SqliteStatement statement;
    if (!prepare(connection, "SELECT sequence, commit_id FROM inventatory_inventory_commits ORDER BY sequence",
                 statement)) {
      return false;
    }
    int stepResult = SQLITE_OK;
    while ((stepResult = sqliteApi().step(statement.stmt)) == SQLITE_ROW) {
      uint64_t sequence = 0;
      if (!sqliteUInt64(statement.stmt, 0, sequence)) return false;
      commits.emplace_back(sequence, sqliteText(statement.stmt, 1));
    }
    if (stepResult != SQLITE_DONE) return false;
  }

  HistoryState previous;
  for (const auto& [sequence, commitId] : commits) {
    HistoryState snapshot;
    if (!readLegacySnapshot(connection, commitId, snapshot) ||
        !insertHistoryRows(connection, sequence, historyRowsBetween(previous, snapshot))) {
      return false;
    }
    previous = move(snapshot);
  }

  // The snapshots are dropped below and cannot be recovered afterwards. Rebuild every one from
  // the new rows first and compare it with the original, byte for byte.
  HistoryState rebuilt;
  for (const auto& [sequence, commitId] : commits) {
    vector<HistoryRow> rows;
    HistoryState snapshot;
    if (!readHistoryRows(connection, sequence, rows) || !readLegacySnapshot(connection, commitId, snapshot))
      return false;
    applyHistoryRows(rebuilt, rows);
    if (rebuilt.items != snapshot.items || rebuilt.racks != snapshot.racks) return false;
  }
  return execSql(connection, "DROP TABLE inventatory_inventory_commit_items") &&
         execSql(connection, "DROP TABLE inventatory_inventory_commit_racks");
}

namespace {

// Everything an item must not share with another one.
vector<string> itemClaims(const InventoryItem& item) {
  vector<string> claims = {"id\x1f" + toLower(trim(item.id))};
  const auto inventatoryId = toLower(trim(item.inventatoryId));
  if (!inventatoryId.empty()) claims.push_back("inventatory\x1f" + inventatoryId);
  const auto machineCode = normalizeMachineCode(item.machineCode);
  if (!machineCode.empty()) claims.push_back("code\x1f" + machineCode);
  for (const auto& slot : rackSlotKeys(item)) claims.push_back("slot\x1f" + slot);
  return claims;
}

}  // namespace

void HistoryReplay::releaseItem(const InventoryItem& item) {
  for (const auto& claim : itemClaims(item)) claimed_.erase(claim);
}

bool HistoryReplay::claimItem(const InventoryItem& item, string& error) {
  if (trim(item.id).empty()) {
    error = "Inventory commit snapshot has duplicate or invalid identifiers";
    return false;
  }
  for (const auto& claim : itemClaims(item)) {
    if (claimed_.insert(claim).second) continue;
    error = claim.rfind("slot", 0) == 0 ? "Inventory commit snapshot has an occupied rack slot twice"
                                        : "Inventory commit snapshot has duplicate or invalid identifiers";
    return false;
  }
  return true;
}

bool HistoryReplay::apply(const vector<HistoryRow>& rows, vector<InventoryFieldChange>& changes, string& error) {
  error = "Inventory commit snapshot is malformed";
  // Only the touched parts and racks, as they were and as they became.
  InventoryStore before;
  InventoryStore after;
  bool racksTouched = false;
  for (const auto& row : rows) {
    if (row.entity == HistoryEntity::Item) {
      const auto old = items_.find(row.id);
      if (old != items_.end()) before.items().push_back(old->second);
      else if (row.removed) return false;
    } else {
      racksTouched = true;
      const auto old = racks_.find(row.id);
      if (old != racks_.end()) before.racks().push_back(old->second);
      else if (row.removed) return false;
    }
    if (row.removed) continue;
    InventoryItem item;
    InventatoryRack rack;
    if (!parseHistoryRow(row, item, rack)) return false;
    if (row.entity == HistoryEntity::Item) after.items().push_back(move(item));
    else after.racks().push_back(move(rack));
  }
  changes = inventoryCommitDiff(before, after);

  for (const auto& item : before.items()) {
    releaseItem(item);
    items_.erase(item.id);
  }
  for (const auto& rack : before.racks()) racks_.erase(rack.id);
  for (const auto& rack : after.racks()) racks_[rack.id] = rack;
  for (const auto& item : after.items()) {
    if (!claimItem(item, error)) return false;
    items_[item.id] = item;
  }

  if (racksTouched) {
    // A changed rack can invalidate any part in it. Racks change rarely, so check everything.
    InventoryStore everything;
    for (const auto& entry : items_) everything.items().push_back(entry.second);
    for (const auto& entry : racks_) everything.racks().push_back(entry.second);
    return validateSnapshotSemantics(everything, &error);
  }
  RacksByKey racksByKey;
  for (const auto& entry : racks_) racksByKey[toLower(trim(entry.second.id))] = &entry.second;
  for (const auto& item : after.items()) {
    if (const char* problem = snapshotItemProblem(item, racksByKey)) {
      error = problem;
      return false;
    }
  }
  return true;
}

}  // namespace inventatory
