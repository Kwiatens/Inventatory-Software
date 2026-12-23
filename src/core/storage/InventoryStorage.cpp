// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventory store persistence and database-backed item loading.

#include "core/inventory/InventoryInternals.h"
#include "core/text/AsciiText.h"
#include "core/storage/InventoryStorageInternal.h"
#include "core/storage/InventorySqlite.h"
#include "core/history/InventoryVersionInternal.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <limits>
#include <utility>

namespace inventatory {

using namespace std;


vector<InventoryItem>& InventoryStore::items() {
  return items_;
}

vector<InventatoryRack>& InventoryStore::racks() { return racks_; }

const vector<InventatoryRack>& InventoryStore::racks() const { return racks_; }

const vector<InventoryItem>& InventoryStore::items() const {
  return items_;
}

namespace {

// True when normalization changed anything that is persisted for an item or a rack.
bool storeContentChanged(const vector<InventoryItem>& beforeItems, const vector<InventatoryRack>& beforeRacks,
                         const vector<InventoryItem>& afterItems, const vector<InventatoryRack>& afterRacks) {
  return !equal(beforeItems.begin(), beforeItems.end(), afterItems.begin(), afterItems.end(), sameItemRecord) ||
         !equal(beforeRacks.begin(), beforeRacks.end(), afterRacks.begin(), afterRacks.end(), sameRackRecord);
}

// Gives the space left by an upgrade back to the disk. Safe to skip: when it fails, for example
// because the disk is full or another process reads the file, the next start tries again.
void shrinkDatabase(SqliteConnection& connection) {
  const auto pragma = [&](const char* sql) {
    SqliteStatement statement;
    if (sqliteApi().prepare_v2(connection.db, sql, -1, &statement.stmt, nullptr) != SQLITE_OK ||
        sqliteApi().step(statement.stmt) != SQLITE_ROW) return sqlite3_int64(0);
    return sqliteApi().column_int64(statement.stmt, 0);
  };
  const auto unused = pragma("PRAGMA freelist_count");
  if (unused * pragma("PRAGMA page_size") < 1024 * 1024 || unused * 2 < pragma("PRAGMA page_count")) return;
  execSql(connection, "VACUUM");
}

}  // namespace

bool readInventory(SqliteConnection& connection, InventoryStore& store, string* error) {
  if (!validateInventoryDataValues(connection, error) || !validateInventoryCommitHistory(connection, error)) return false;
  InventoryStore loaded;
  bool valid = loadRacks(connection, loaded.racks()) && loadItemsFromInventatoryTable(connection, loaded.items());
  if (valid) {
    auto items = loaded.items();
    ensureInventoryIdentifiers(items);
    valid = validateInventoryIdentifiers(items, loaded.racks());
  }
  if (!valid) {
    if (error != nullptr) *error = "The stored parts or racks are not valid";
    return false;
  }
  store = move(loaded);
  return true;
}

bool InventoryStore::load(const filesystem::path& path, bool* normalized) {
  if (normalized != nullptr) *normalized = false;
  SqliteConnection connection;
  if (!openDatabase(path, connection)) {
    return false;
  }

  InventoryStore loadedStore;
  if (!ensureInventatoryTableSchema(connection) || !execSql(connection, "BEGIN") ||
      !readInventory(connection, loadedStore)) {
    return false;
  }

  const auto storedItems = normalized != nullptr ? loadedStore.items() : vector<InventoryItem>();
  const auto storedRacks = normalized != nullptr ? loadedStore.racks() : vector<InventatoryRack>();
  ensureInventoryIdentifiers(loadedStore.items());
  reconcileRackAssignments(loadedStore);
  if (normalized != nullptr) {
    *normalized = storeContentChanged(storedItems, storedRacks, loadedStore.items(), loadedStore.racks());
  }
  InventoryRevision head;
  if (!readInventoryRevision(connection, head) || !execSql(connection, "COMMIT")) return false;
  revision = move(head);
  items_ = move(loadedStore.items());
  racks_ = move(loadedStore.racks());
  shrinkDatabase(connection);
  return true;
}

bool InventoryStore::save(const filesystem::path& path) const {
  auto items = items_;
  ensureInventoryIdentifiers(items);
  if (!validateInventoryIdentifiers(items, racks_)) return false;

  SqliteConnection connection;
  if (!openDatabase(path, connection)) {
    return false;
  }

  return writeItemsToInventatoryTable(connection, items, racks_);
}

bool InventoryStore::saveWithMovements(const filesystem::path& path,
                                       const vector<InventoryMovement>& movements) const {
  auto items = items_;
  ensureInventoryIdentifiers(items);
  if (!validateInventoryIdentifiers(items, racks_)) return false;
  SqliteConnection connection;
  if (!openDatabase(path, connection)) return false;
  return writeItemsToInventatoryTable(connection, items, racks_, nullptr, &movements);
}

bool InventoryStore::saveWithCommit(const filesystem::path& path, const InventoryStore& previous,
                                    const InventoryCommitDraft& draft, const vector<InventoryMovement>& movements,
                                    const DeviceEventCommit* deviceEvent, InventoryCommit* committed,
                                    InventoryWriteFailure* failure) const {
  if (failure) *failure = InventoryWriteFailure::Storage;
  auto items = items_;
  ensureInventoryIdentifiers(items);
  InventoryStore normalized;
  normalized.items() = items;
  normalized.racks() = racks_;
  if (!validateInventoryIdentifiers(normalized.items(), normalized.racks())) return false;
  InventoryStore normalizedPrevious = previous;
  ensureInventoryIdentifiers(normalizedPrevious.items());
  if (!validateInventoryIdentifiers(normalizedPrevious.items(), normalizedPrevious.racks())) return false;
  const auto changes = inventoryCommitDiff(normalizedPrevious, normalized);
  InventoryCommitDraft enriched = draft;
  countChangedEntities(changes, enriched.changedItemCount, enriched.changedRackCount);
  if (trim(enriched.message).empty()) {
    enriched.message = defaultInventoryCommitMessage(enriched.source, enriched.reference, enriched.changedItemCount,
                                                     enriched.changedRackCount);
  }

  const bool shouldCommit = !changes.empty() || draft.checkpoint;
  SqliteConnection connection;
  const bool guarded = !previous.revision.id.empty();
  if (!openDatabase(path, connection, !guarded)) return false;
  if (guarded) sqliteApi().busy_timeout(connection.db, 50);
  const bool ok = writeItemsToInventatoryTable(connection, items, racks_, deviceEvent, &movements,
                                               shouldCommit ? &enriched : nullptr, committed, true,
                                               &normalizedPrevious.items(), &normalizedPrevious.racks(),
                                               guarded ? &previous : nullptr, failure);
  if (ok && failure) *failure = InventoryWriteFailure::None;
  return ok;
}

vector<InventoryMovement> loadInventoryMovements(const filesystem::path& path, size_t limit) {
  if (limit == 0) return {};
  error_code filesystemError;
  if (!filesystem::is_regular_file(path, filesystemError) || filesystemError) return {};
  SqliteConnection connection;
  if (!openDatabase(path, connection) || !tableExists(connection, "inventatory_stock_movements")) return {};

  SqliteStatement statement;
  const char* sql = R"SQL(
    SELECT movement_id, item_id, item_name, source, reference,
           quantity_before, delta, quantity_after, occurred_at
    FROM inventatory_stock_movements
    ORDER BY occurred_at DESC, movement_id DESC
    LIMIT ?
  )SQL";
  if (sqliteApi().prepare_v2(connection.db, sql, -1, &statement.stmt, nullptr) != SQLITE_OK) return {};
  const auto boundedLimit = min(limit, static_cast<size_t>(numeric_limits<int>::max()));
  sqliteApi().bind_int(statement.stmt, 1, static_cast<int>(boundedLimit));

  vector<InventoryMovement> movements;
  int stepResult = SQLITE_OK;
  while ((stepResult = sqliteApi().step(statement.stmt)) == SQLITE_ROW) {
    InventoryMovement movement;
    movement.id = sqliteText(statement.stmt, 0);
    movement.itemId = sqliteText(statement.stmt, 1);
    movement.itemName = sqliteText(statement.stmt, 2);
    movement.source = sqliteText(statement.stmt, 3);
    movement.reference = sqliteText(statement.stmt, 4);
    if (!sqliteInt32(statement.stmt, 5, movement.quantityBefore) || !sqliteInt32(statement.stmt, 6, movement.delta) ||
        !sqliteInt32(statement.stmt, 7, movement.quantityAfter) || !sqliteTime(statement.stmt, 8, movement.occurredAt)) {
      return {};
    }
    movements.push_back(move(movement));
  }
  return stepResult == SQLITE_DONE ? movements : vector<InventoryMovement>();
}

InventoryItem* InventoryStore::findById(const string& id) {
  const auto it = find_if(items_.begin(), items_.end(), [&](const InventoryItem& item) {
    return item.id == id;
  });
  return it == items_.end() ? nullptr : &(*it);
}

const InventoryItem* InventoryStore::findById(const string& id) const {
  const auto it = find_if(items_.begin(), items_.end(), [&](const InventoryItem& item) {
    return item.id == id;
  });
  return it == items_.end() ? nullptr : &(*it);
}

namespace {

bool equalsInsensitiveAscii(const string& value, const string& loweredNeedle) {
  if (value.size() != loweredNeedle.size()) return false;
  for (size_t index = 0; index < value.size(); ++index) {
    if (asciiToLower(static_cast<unsigned char>(value[index])) != static_cast<unsigned char>(loweredNeedle[index])) {
      return false;
    }
  }
  return true;
}

string withoutTrailingSlashes(string value) {
  while (!value.empty() && value.back() == '/') value.pop_back();
  return value;
}

// A URL matches only as the whole stored URL. A generic code must never match as a substring.
bool urlMatchesScannedCode(const string& url, const string& loweredNeedle) {
  if (loweredNeedle.rfind("http://", 0) != 0 && loweredNeedle.rfind("https://", 0) != 0) return false;
  return !url.empty() && withoutTrailingSlashes(toLower(url)) == withoutTrailingSlashes(loweredNeedle);
}

bool itemMatchesScannedCode(const InventoryItem& item, const string& needle) {
  return equalsInsensitiveAscii(item.id, needle) || equalsInsensitiveAscii(item.inventatoryId, needle) ||
         equalsInsensitiveAscii(item.sku, needle) || equalsInsensitiveAscii(item.machineCode, needle) ||
         equalsInsensitiveAscii(item.digikeyPartNumber, needle) || urlMatchesScannedCode(item.productUrl, needle) ||
         urlMatchesScannedCode(item.datasheetUrl, needle);
}

}  // namespace

InventoryItem* InventoryStore::findByCode(const string& code) {
  const auto needle = toLower(trim(code));
  const auto it = find_if(items_.begin(), items_.end(),
                          [&](const InventoryItem& item) { return itemMatchesScannedCode(item, needle); });
  return it == items_.end() ? nullptr : &(*it);
}

const InventoryItem* InventoryStore::findByCode(const string& code) const {
  const auto needle = toLower(trim(code));
  const auto it = find_if(items_.begin(), items_.end(),
                          [&](const InventoryItem& item) { return itemMatchesScannedCode(item, needle); });
  return it == items_.end() ? nullptr : &(*it);
}

InventoryItem* InventoryStore::findByMachineCode(const string& machineCode) {
  const auto needle = normalizeMachineCode(machineCode);
  if (needle.empty()) {
    return nullptr;
  }

  const auto it = find_if(items_.begin(), items_.end(), [&](const InventoryItem& item) {
    return normalizeMachineCode(item.machineCode) == needle;
  });
  return it == items_.end() ? nullptr : &(*it);
}

const InventoryItem* InventoryStore::findByMachineCode(const string& machineCode) const {
  const auto needle = normalizeMachineCode(machineCode);
  if (needle.empty()) {
    return nullptr;
  }

  const auto it = find_if(items_.begin(), items_.end(), [&](const InventoryItem& item) {
    return normalizeMachineCode(item.machineCode) == needle;
  });
  return it == items_.end() ? nullptr : &(*it);
}

}  // namespace inventatory
