// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "support/TestSupport.h"
#include "support/DatabaseCheck.h"

#include "core/bom/BomProjectProgress.h"
#include "core/bom/BomProjectStore.h"
#include "core/inventory/Inventory.h"
#include "core/scanner/InventatoryScanProtocol.h"
#include "core/storage/InventorySqlite.h"

using namespace inventatory;
using namespace std;

namespace inventatory_test {

namespace {

string firstText(SqliteConnection& connection, const char* sql) {
  SqliteStatement statement;
  assert(sqliteApi().prepare_v2(connection.db, sql, -1, &statement.stmt, nullptr) == SQLITE_OK);
  assert(sqliteApi().step(statement.stmt) == SQLITE_ROW);
  return sqliteText(statement.stmt, 0);
}

struct Movements {
  size_t size = 0;
  int total = 0;
};

// Each movement starts at the count where the one before it ended, and the last one ends at the
// count in stock. Read in the order they were written: several can carry the same second.
Movements checkMovementsAddUp(const filesystem::path& path, const InventoryStore& store) {
  SqliteConnection connection;
  assert(openDatabaseReadOnly(path, connection));
  SqliteStatement statement;
  assert(sqliteApi().prepare_v2(connection.db,
                                "SELECT item_id, quantity_before, delta, quantity_after FROM "
                                "inventatory_stock_movements ORDER BY rowid",
                                -1, &statement.stmt, nullptr) == SQLITE_OK);
  Movements movements;
  map<string, int> counts;
  int step = SQLITE_OK;
  while ((step = sqliteApi().step(statement.stmt)) == SQLITE_ROW) {
    const auto itemId = sqliteText(statement.stmt, 0);
    const int before = sqliteApi().column_int(statement.stmt, 1);
    const int delta = sqliteApi().column_int(statement.stmt, 2);
    const int after = sqliteApi().column_int(statement.stmt, 3);
    assert(before + delta == after);
    if (const auto known = counts.find(itemId); known != counts.end()) assert(known->second == before);
    counts[itemId] = after;
    ++movements.size;
    movements.total += delta;
  }
  assert(step == SQLITE_DONE);
  for (const auto& [itemId, count] : counts) {
    const auto* item = store.findById(itemId);
    assert(count == (item == nullptr ? 0 : item->quantity));
  }
  return movements;
}

}  // namespace

string databaseSummary(const filesystem::path& path) {
  {
    SqliteConnection connection;
    assert(openDatabase(path, connection, false));
    assert(firstText(connection, "PRAGMA integrity_check") == "ok");
    string error;
    assert(validateInventoryDatabase(connection, &error));
  }
  InventoryStore store;
  assert(store.load(path));
  vector<InventoryCommit> commits;
  assert(loadInventoryCommits(path, commits));
  if (!commits.empty()) {
    InventoryCommitDetail newest;
    assert(loadInventoryCommit(path, commits.front().id, newest));
    assert(!inventoryHasChanges(newest.snapshot, store));
  }
  const auto movements = checkMovementsAddUp(path, store);
  vector<BomProject> projects;
  assert(loadBomProjects(path, projects));

  map<string, string> parts;
  for (const auto& item : store.items()) {
    parts[item.id] = to_string(item.quantity) + " (" + item.partName +
                     (item.rackSlot.empty() ? "" : ", " + item.rackSlot) + ")";
  }
  ostringstream text;
  for (const auto& [id, part] : parts) text << id << '=' << part << ' ';
  text << "| " << commits.size() << " commits | " << movements.size << " movements " << showpos << movements.total
       << noshowpos;
  map<string, int> scans;
  for (const auto& record : loadDeviceSyncEventRecords(path, 1000)) ++scans[record.state + " " + record.resultStatus];
  text << " | scans:";
  for (const auto& [kind, count] : scans) text << ' ' << count << ' ' << kind;
  text << " | projects:";
  for (const auto& project : projects) {
    text << ' ' << project.id << " (" << project.boards << " boards, " << project.overrides.size() << " confirmed, "
         << (project.lastBuilt == 0 ? "not built" : "built");
    for (const auto& [key, value] : map<string, string>(project.enrichment.begin(), project.enrichment.end())) {
      if (const auto order = decodeBomOrder(value)) text << ", " << order->quantity << " ordered";
      else if (bomEnrichmentChosen(value)) text << ", chose " << bomEnrichmentPart(value);
    }
    text << ')';
  }
  return text.str();
}

}  // namespace inventatory_test
