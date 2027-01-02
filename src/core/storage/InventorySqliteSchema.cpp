// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/storage/InventorySqlite.h"
#include "core/history/InventoryVersionInternal.h"
#include "core/history/InventoryVersionRows.h"
#include "core/storage/InventoryStorageInternal.h"

#include <limits>
#include <vector>

namespace inventatory {

using namespace std;

namespace {
void setSqlError(SqliteConnection& connection, string* error, const string& fallback) {
  if (error == nullptr) return;
  const char* message = connection.db == nullptr ? nullptr : sqliteApi().errmsg(connection.db);
  // errmsg() may say "not an error" after a helper finalized; keep the operation's message.
  *error = message == nullptr || *message == '\0' || string(message) == "not an error" ? fallback : message;
}

bool queryInt64(SqliteConnection& connection, const string& sql, sqlite3_int64& value) {
  SqliteStatement statement;
  if (sqliteApi().prepare_v2(connection.db, sql.c_str(), -1, &statement.stmt, nullptr) != SQLITE_OK) return false;
  if (sqliteApi().step(statement.stmt) != SQLITE_ROW || sqliteApi().column_type(statement.stmt, 0) != SQLITE_INTEGER) {
    return false;
  }
  value = sqliteApi().column_int64(statement.stmt, 0);
  return true;
}

bool queryString(SqliteConnection& connection, const string& sql, string& value) {
  SqliteStatement statement;
  if (sqliteApi().prepare_v2(connection.db, sql.c_str(), -1, &statement.stmt, nullptr) != SQLITE_OK) return false;
  if (sqliteApi().step(statement.stmt) != SQLITE_ROW || sqliteApi().column_type(statement.stmt, 0) != SQLITE_TEXT) {
    return false;
  }
  value = sqliteText(statement.stmt, 0);
  return true;
}

bool queryHasRows(SqliteConnection& connection, const string& sql, bool& hasRows) {
  SqliteStatement statement;
  hasRows = false;
  if (sqliteApi().prepare_v2(connection.db, sql.c_str(), -1, &statement.stmt, nullptr) != SQLITE_OK) return false;
  const int result = sqliteApi().step(statement.stmt);
  if (result == SQLITE_ROW) {
    hasRows = true;
    return true;
  }
  return result == SQLITE_DONE;
}

bool requireColumns(SqliteConnection& connection, const string& table, const vector<const char*>& columns,
                    string* error) {
  if (!tableExists(connection, table)) {
    setSqlError(connection, error, "Missing SQLite table: " + table);
    return false;
  }
  for (const char* column : columns) {
    if (!tableColumnExists(connection, table, column)) {
      setSqlError(connection, error, "Missing SQLite column: " + table + "." + column);
      return false;
    }
  }
  return true;
}
}  // namespace

namespace {

// What version 4 added. None of it is released yet, so it all shares the number.
struct AddedColumn {
  const char* table;
  const char* column;
  const char* type;
};
constexpr AddedColumn kVersion4Columns[] = {
    {"inventatory_items", "on_the_way", "INTEGER NOT NULL DEFAULT 0"},
    {"inventatory_items", "per_slot", "INTEGER NOT NULL DEFAULT 0"},
    {"inventatory_items", "more_slots", "TEXT NOT NULL DEFAULT ''"},
    {"inventatory_racks", "slot_width", "INTEGER NOT NULL DEFAULT 0"},
    {"inventatory_racks", "slot_depth", "INTEGER NOT NULL DEFAULT 0"},
    {"inventatory_racks", "slot_height", "INTEGER NOT NULL DEFAULT 0"},
};
// One row per part or rack a commit changed; see InventoryVersionRows.h.
bool createHistoryRows(SqliteConnection& connection) {
  return execSql(connection, R"SQL(
           CREATE TABLE IF NOT EXISTS inventatory_history_rows (
             entity_type TEXT NOT NULL, entity_id TEXT NOT NULL, sequence INTEGER NOT NULL, entity_data TEXT,
             PRIMARY KEY (entity_type, entity_id, sequence)
           )
         )SQL") &&
         execSql(connection,
                 "CREATE INDEX IF NOT EXISTS idx_inventatory_history_rows_sequence "
                 "ON inventatory_history_rows(sequence)");
}

bool createSchemaObjects(SqliteConnection& connection, string* error) {
  const char* const statements[] = {
      R"SQL(
        CREATE TABLE IF NOT EXISTS inventatory_items (
          id TEXT PRIMARY KEY, part_name TEXT NOT NULL, manufacturer TEXT NOT NULL, category TEXT NOT NULL,
          quantity INTEGER NOT NULL, reorder_threshold INTEGER NOT NULL, location TEXT NOT NULL,
          tags TEXT NOT NULL, parameters TEXT NOT NULL, notes TEXT NOT NULL,
          label_override TEXT NOT NULL DEFAULT '', vendor_provider TEXT NOT NULL DEFAULT '',
          vendor_product_number TEXT NOT NULL DEFAULT '', vendor_manufacturer_part_number TEXT NOT NULL DEFAULT '',
          vendor_category_id TEXT NOT NULL DEFAULT '', vendor_category_path TEXT NOT NULL DEFAULT '',
          vendor_title TEXT NOT NULL DEFAULT '', vendor_detailed_description TEXT NOT NULL DEFAULT '',
          vendor_parameters TEXT NOT NULL DEFAULT '', vendor_product_url TEXT NOT NULL DEFAULT '',
          vendor_locale TEXT NOT NULL DEFAULT '', digikey_part_number TEXT NOT NULL, datasheet_url TEXT NOT NULL,
          product_url TEXT NOT NULL, sync_status TEXT NOT NULL, sku TEXT NOT NULL, last_updated INTEGER NOT NULL,
          inventatory_id TEXT NOT NULL DEFAULT '', created_at INTEGER NOT NULL DEFAULT 0,
          machine_code TEXT NOT NULL DEFAULT '', rack_id TEXT NOT NULL DEFAULT '', rack_slot TEXT NOT NULL DEFAULT '',
          rack_assignment TEXT NOT NULL DEFAULT 'automatic', vendor_sources TEXT NOT NULL DEFAULT '',
          on_the_way INTEGER NOT NULL DEFAULT 0, per_slot INTEGER NOT NULL DEFAULT 0,
          more_slots TEXT NOT NULL DEFAULT ''
        )
      )SQL",
      R"SQL(
        CREATE TABLE IF NOT EXISTS inventatory_racks (
          id TEXT PRIMARY KEY, code TEXT NOT NULL UNIQUE, component_type TEXT NOT NULL,
          rows_count INTEGER NOT NULL DEFAULT 5, columns_count INTEGER NOT NULL DEFAULT 5,
          created_at INTEGER NOT NULL DEFAULT 0, slot_width INTEGER NOT NULL DEFAULT 0,
          slot_depth INTEGER NOT NULL DEFAULT 0, slot_height INTEGER NOT NULL DEFAULT 0
        )
      )SQL",
      R"SQL(
        CREATE TABLE IF NOT EXISTS inventatory_stock_movements (
          movement_id TEXT PRIMARY KEY, item_id TEXT NOT NULL, item_name TEXT NOT NULL,
          source TEXT NOT NULL, reference TEXT NOT NULL DEFAULT '', quantity_before INTEGER NOT NULL,
          delta INTEGER NOT NULL, quantity_after INTEGER NOT NULL, occurred_at INTEGER NOT NULL
        )
      )SQL",
      R"SQL(
        CREATE TABLE IF NOT EXISTS inventatory_device_events (
          event_id TEXT PRIMARY KEY, device_id TEXT NOT NULL, event_type TEXT NOT NULL, event_code TEXT NOT NULL,
          event_value INTEGER NOT NULL, state TEXT NOT NULL DEFAULT 'received', result_id TEXT NOT NULL DEFAULT '',
          result_status TEXT NOT NULL DEFAULT '', result_existing INTEGER NOT NULL DEFAULT 0,
          result_item_name TEXT NOT NULL DEFAULT '', result_requested_delta INTEGER NOT NULL DEFAULT 0,
          result_applied_delta INTEGER NOT NULL DEFAULT 0, result_quantity INTEGER NOT NULL DEFAULT 0,
          result_location TEXT NOT NULL DEFAULT '', result_code TEXT NOT NULL DEFAULT '',
          result_message TEXT NOT NULL DEFAULT '', result_acknowledged INTEGER NOT NULL DEFAULT 0,
          received_at INTEGER NOT NULL DEFAULT 0, completed_at INTEGER NOT NULL DEFAULT 0
        )
      )SQL",
      R"SQL(
        CREATE TABLE IF NOT EXISTS inventatory_inventory_history (
          timestamp INTEGER NOT NULL, item_count INTEGER NOT NULL, total_units INTEGER NOT NULL,
          low_stock_count INTEGER NOT NULL, out_of_stock_count INTEGER NOT NULL, data_error_count INTEGER NOT NULL
        )
      )SQL",
      R"SQL(
        CREATE TABLE IF NOT EXISTS inventatory_inventory_commits (
          commit_id TEXT PRIMARY KEY, sequence INTEGER NOT NULL UNIQUE, parent_id TEXT NOT NULL DEFAULT '',
          committed_at INTEGER NOT NULL, source TEXT NOT NULL, reference TEXT NOT NULL DEFAULT '', message TEXT NOT NULL,
          checkpoint INTEGER NOT NULL DEFAULT 0, corrective INTEGER NOT NULL DEFAULT 0,
          reverted_commit_id TEXT NOT NULL DEFAULT '', changed_item_count INTEGER NOT NULL DEFAULT 0,
          changed_rack_count INTEGER NOT NULL DEFAULT 0, snapshot_version INTEGER NOT NULL DEFAULT 1
        )
      )SQL",
      R"SQL(
        CREATE TABLE IF NOT EXISTS inventatory_bom_projects (
          id TEXT PRIMARY KEY, name TEXT NOT NULL, source_path TEXT NOT NULL, boards INTEGER NOT NULL DEFAULT 1,
          created_at INTEGER NOT NULL DEFAULT 0, last_opened INTEGER NOT NULL DEFAULT 0,
          last_built INTEGER NOT NULL DEFAULT 0, bom_text TEXT NOT NULL,
          overrides TEXT NOT NULL DEFAULT '', enrichment TEXT NOT NULL DEFAULT ''
        )
      )SQL",
  };
  if (!createHistoryRows(connection)) {
    setSqlError(connection, error, "Unable to create the Inventatory SQLite schema");
    return false;
  }
  for (const char* statement : statements) {
    if (!execSql(connection, statement)) {
      setSqlError(connection, error, "Unable to create the Inventatory SQLite schema");
      return false;
    }
  }
  return true;
}

bool createSchemaIndexes(SqliteConnection& connection, string* error) {
  const char* const statements[] = {
      "CREATE UNIQUE INDEX IF NOT EXISTS idx_inventatory_items_rack_slot ON inventatory_items(rack_id, rack_slot) WHERE rack_id <> '' AND rack_slot <> ''",
      "CREATE INDEX IF NOT EXISTS idx_inventatory_stock_movements_item_time ON inventatory_stock_movements(item_id, occurred_at DESC, movement_id DESC)",
      "CREATE INDEX IF NOT EXISTS idx_inventatory_device_events_delivery ON inventatory_device_events(device_id, state, result_acknowledged, completed_at)",
      "CREATE INDEX IF NOT EXISTS idx_inventatory_inventory_commits_sequence ON inventatory_inventory_commits(sequence DESC)",
  };
  for (const char* statement : statements) {
    if (!execSql(connection, statement)) {
      setSqlError(connection, error, "Unable to create Inventatory SQLite indexes");
      return false;
    }
  }
  return true;
}

bool validateDataValues(SqliteConnection& connection, string* error) {
  const auto intMin = to_string(numeric_limits<int>::min());
  const auto intMax = to_string(numeric_limits<int>::max());
  // NOLINTBEGIN(bugprone-suspicious-missing-comma): every entry is one long statement.
  const string checks[] = {
      "SELECT 1 FROM inventatory_items WHERE typeof(id)<>'text' OR trim(id)='' OR "
      "typeof(quantity)<>'integer' OR quantity < " +
          intMin + " OR quantity > " + intMax +
          " OR "
          "typeof(reorder_threshold)<>'integer' OR reorder_threshold < " +
          intMin + " OR reorder_threshold > " + intMax +
          " OR "
          "typeof(last_updated)<>'integer' OR last_updated < 0 OR typeof(created_at)<>'integer' OR created_at < 0 LIMIT 1",
      "SELECT 1 FROM inventatory_racks WHERE typeof(id)<>'text' OR trim(id)='' OR typeof(code)<>'text' OR trim(code)='' OR "
      "typeof(rows_count)<>'integer' OR typeof(columns_count)<>'integer' OR rows_count <= 0 OR columns_count <= 0 OR "
      "rows_count > 10000 OR columns_count > 10000 OR typeof(created_at)<>'integer' OR created_at < 0 LIMIT 1",
      "SELECT 1 FROM inventatory_stock_movements WHERE typeof(movement_id)<>'text' OR trim(movement_id)='' OR "
      "typeof(quantity_before)<>'integer' OR quantity_before < " +
          intMin + " OR quantity_before > " + intMax +
          " OR "
          "typeof(delta)<>'integer' OR delta < " +
          intMin + " OR delta > " + intMax +
          " OR "
          "typeof(quantity_after)<>'integer' OR quantity_after < " +
          intMin + " OR quantity_after > " + intMax +
          " OR "
          "typeof(occurred_at)<>'integer' OR occurred_at < 0 LIMIT 1",
      "SELECT 1 FROM inventatory_device_events WHERE typeof(event_id)<>'text' OR trim(event_id)='' OR "
      "typeof(device_id)<>'text' OR trim(device_id)='' OR typeof(event_value)<>'integer' OR event_value < " +
          intMin + " OR event_value > " + intMax +
          " OR "
          "typeof(result_existing)<>'integer' OR result_existing NOT IN (0, 1) OR "
          "typeof(result_requested_delta)<>'integer' OR result_requested_delta < " +
          intMin + " OR result_requested_delta > " + intMax +
          " OR "
          "typeof(result_applied_delta)<>'integer' OR result_applied_delta < " +
          intMin + " OR result_applied_delta > " + intMax +
          " OR "
          "typeof(result_quantity)<>'integer' OR result_quantity < " +
          intMin + " OR result_quantity > " + intMax +
          " OR "
          "typeof(result_acknowledged)<>'integer' OR result_acknowledged NOT IN (0, 1) OR "
          "typeof(received_at)<>'integer' OR received_at < 0 OR typeof(completed_at)<>'integer' OR completed_at < 0 LIMIT 1",
      "SELECT 1 FROM inventatory_inventory_commits WHERE typeof(commit_id)<>'text' OR trim(commit_id)='' OR "
      "typeof(sequence)<>'integer' OR sequence <= 0 OR typeof(committed_at)<>'integer' OR committed_at < 0 OR "
      "typeof(changed_item_count)<>'integer' OR changed_item_count < 0 OR "
      "typeof(changed_rack_count)<>'integer' OR changed_rack_count < 0 LIMIT 1",
      "SELECT 1 FROM inventatory_bom_projects WHERE typeof(id)<>'text' OR trim(id)='' OR "
      "typeof(boards)<>'integer' OR boards <= 0 OR typeof(created_at)<>'integer' OR created_at < 0 OR "
      "typeof(last_opened)<>'integer' OR last_opened < 0 OR typeof(last_built)<>'integer' OR last_built < 0 LIMIT 1",
      "SELECT 1 FROM inventatory_inventory_history WHERE typeof(timestamp)<>'integer' OR timestamp < 0 OR "
      "typeof(item_count)<>'integer' OR item_count < 0 OR typeof(total_units)<>'integer' OR total_units < 0 OR "
      "typeof(low_stock_count)<>'integer' OR low_stock_count < 0 OR typeof(out_of_stock_count)<>'integer' OR out_of_stock_count < 0 OR "
      "typeof(data_error_count)<>'integer' OR data_error_count < 0 LIMIT 1",
  };
  // NOLINTEND(bugprone-suspicious-missing-comma)
  for (const auto& check : checks) {
    bool hasRows = false;
    if (!queryHasRows(connection, check, hasRows)) {
      setSqlError(connection, error, "Unable to validate Inventatory SQLite data");
      return false;
    }
    if (hasRows) {
      setSqlError(connection, error, "Invalid value in the Inventatory SQLite database");
      return false;
    }
  }
  const string duplicateChecks[] = {
      "SELECT 1 FROM inventatory_items WHERE trim(inventatory_id)<>'' GROUP BY lower(trim(inventatory_id)) HAVING COUNT(*) > 1 LIMIT 1",
      "SELECT 1 FROM inventatory_items WHERE trim(machine_code)<>'' GROUP BY lower(trim(machine_code)) HAVING COUNT(*) > 1 LIMIT 1",
      "SELECT 1 FROM inventatory_racks GROUP BY lower(trim(id)) HAVING COUNT(*) > 1 LIMIT 1",
      "SELECT 1 FROM inventatory_racks GROUP BY lower(trim(code)) HAVING COUNT(*) > 1 LIMIT 1",
      "SELECT 1 FROM inventatory_bom_projects GROUP BY lower(trim(id)) HAVING COUNT(*) > 1 LIMIT 1",
  };
  for (const auto& check : duplicateChecks) {
    bool hasRows = false;
    if (!queryHasRows(connection, check, hasRows)) {
      setSqlError(connection, error, "Unable to validate Inventatory SQLite identifiers");
      return false;
    }
    if (hasRows) {
      setSqlError(connection, error, "Duplicate identifier in the Inventatory SQLite database");
      return false;
    }
  }
  return true;
}

bool readIntegrityOk(SqliteConnection& connection, string* error) {
  string result;
  if (!queryString(connection, "PRAGMA integrity_check", result) || result != "ok") {
    setSqlError(connection, error, "SQLite integrity check failed");
    return false;
  }
  return true;
}

// Columns added in a later version are required only once the database reports that version.
bool validateCurrentSchema(SqliteConnection& connection, string* error, int schemaVersion) {
  struct RequiredColumns {
    const char* table;
    vector<const char*> columns;
  };
  const RequiredColumns required[] = {
      {"inventatory_items",
       {"id", "part_name", "manufacturer", "category", "quantity", "reorder_threshold", "location", "tags",
        "parameters", "notes", "digikey_part_number", "datasheet_url", "product_url", "sync_status", "sku",
        "last_updated"}},
      {"inventatory_racks", {"id", "code", "component_type"}},
      {"inventatory_stock_movements",
       {"movement_id", "item_id", "item_name", "source", "quantity_before", "delta", "quantity_after", "occurred_at"}},
      {"inventatory_device_events", {"event_id", "device_id", "event_type", "event_code", "event_value", "state"}},
      {"inventatory_inventory_history",
       {"timestamp", "item_count", "total_units", "low_stock_count", "out_of_stock_count", "data_error_count"}},
      {"inventatory_inventory_commits", {"commit_id", "sequence", "parent_id", "committed_at", "source", "message"}},
      {"inventatory_bom_projects", {"id", "name", "source_path", "bom_text"}},
      {"inventatory_racks", {"rows_count", "columns_count", "created_at"}},
      {"inventatory_stock_movements", {"reference"}},
      {"inventatory_device_events",
       {"result_id", "result_status", "result_existing", "result_item_name", "result_requested_delta",
        "result_applied_delta", "result_quantity", "result_location", "result_code", "result_message",
        "result_acknowledged", "received_at", "completed_at"}},
      {"inventatory_inventory_commits",
       {"reference", "checkpoint", "corrective", "reverted_commit_id", "changed_item_count", "changed_rack_count",
        "snapshot_version"}},
      {"inventatory_bom_projects", {"boards", "created_at", "last_opened", "last_built", "overrides", "enrichment"}},
  };
  for (const auto& entry : required) {
    if (!requireColumns(connection, entry.table, entry.columns, error)) return false;
  }
  if (schemaVersion >= kInventoryHistoryRowsSchemaVersion) {
    if (!requireColumns(connection, "inventatory_history_rows", {"entity_type", "entity_id", "sequence", "entity_data"},
                        error)) {
      return false;
    }
  } else if (!requireColumns(connection, "inventatory_inventory_commit_items", {"commit_id", "item_id", "item_data"},
                             error) ||
             !requireColumns(connection, "inventatory_inventory_commit_racks", {"commit_id", "rack_id", "rack_data"},
                             error)) {
    return false;
  }
  // Inventatory creates no triggers or views. One in a restored file would run hidden SQL on
  // every change, so the file is refused.
  bool hasSchemaCode = false;
  if (!queryHasRows(connection, "SELECT 1 FROM sqlite_master WHERE type IN ('trigger', 'view') LIMIT 1",
                    hasSchemaCode) ||
      hasSchemaCode) {
    setSqlError(connection, error, "Inventatory SQLite database contains unexpected triggers or views");
    return false;
  }
  const char* const itemColumns[] = {
      "label_override",
      "vendor_provider",
      "vendor_product_number",
      "vendor_manufacturer_part_number",
      "vendor_category_id",
      "vendor_category_path",
      "vendor_title",
      "vendor_detailed_description",
      "vendor_parameters",
      "vendor_product_url",
      "vendor_locale",
      "inventatory_id",
      "created_at",
      "machine_code",
      "rack_id",
      "rack_slot",
      "rack_assignment",
  };
  for (const char* column : itemColumns) {
    if (!tableColumnExists(connection, "inventatory_items", column)) {
      setSqlError(connection, error, "Incomplete Inventatory SQLite item schema");
      return false;
    }
  }
  if (schemaVersion >= kInventoryVendorSourcesSchemaVersion &&
      !tableColumnExists(connection, "inventatory_items", "vendor_sources")) {
    setSqlError(connection, error, "Incomplete Inventatory SQLite item schema");
    return false;
  }
  if (schemaVersion >= kInventoryStockColumnsSchemaVersion) {
    for (const auto& [table, column, type] : kVersion4Columns) {
      if (!tableColumnExists(connection, table, column)) {
        setSqlError(connection, error, "Incomplete Inventatory SQLite item schema");
        return false;
      }
    }
  }
  return true;
}

// Upgrades an older database in place, in one transaction; on failure it rolls back and the file
// stays as it was. Version 2 added vendor_sources. Version 3 keeps only what each commit changed. Version 4 added
// the pieces on the way, extra slots and slot sizes.
bool upgradeSchema(SqliteConnection& connection, int version, string* error) {
  if (!execSql(connection, "BEGIN IMMEDIATE TRANSACTION")) {
    setSqlError(connection, error, "Unable to begin the Inventatory SQLite schema upgrade");
    return false;
  }
  const auto fail = [&]() {
    execSql(connection, "ROLLBACK");
    return false;
  };
  // Another window may have upgraded the file while this one waited for the write lock.
  sqlite3_int64 lockedVersion = 0;
  if (!queryInt64(connection, "PRAGMA user_version", lockedVersion) || lockedVersion != version) {
    fail();
    return lockedVersion == kInventoryDatabaseSchemaVersion &&
           validateCurrentSchema(connection, error, kInventoryDatabaseSchemaVersion);
  }
  // The old history is checked in full first. Converting follows the commits, so a snapshot whose
  // commit is missing would otherwise be dropped without a word.
  if (!validateCurrentSchema(connection, error, version) || !validateInventoryCommitHistory(connection, error)) {
    return fail();
  }
  if (version < kInventoryVendorSourcesSchemaVersion &&
      !execSql(connection, "ALTER TABLE inventatory_items ADD COLUMN vendor_sources TEXT NOT NULL DEFAULT ''")) {
    setSqlError(connection, error, "Unable to upgrade the Inventatory SQLite item schema");
    return fail();
  }
  if (version < kInventoryHistoryRowsSchemaVersion &&
      (!createHistoryRows(connection) || !convertSnapshotsToHistoryRows(connection))) {
    setSqlError(connection, error, "Unable to upgrade the Inventatory SQLite history");
    return fail();
  }
  for (const auto& [table, column, type] : kVersion4Columns) {
    if (!execSql(connection, string("ALTER TABLE ") + table + " ADD COLUMN " + column + " " + type)) {
      setSqlError(connection, error, "Unable to upgrade the Inventatory SQLite item schema");
      return fail();
    }
  }
  // An older build cannot open the result, so it is kept only if this one can.
  InventoryStore upgraded;
  if (!execSql(connection, "PRAGMA user_version = " + to_string(kInventoryDatabaseSchemaVersion)) ||
      !validateCurrentSchema(connection, error, kInventoryDatabaseSchemaVersion) ||
      !readInventory(connection, upgraded, error)) {
    return fail();
  }
  if (!execSql(connection, "COMMIT")) {
    setSqlError(connection, error, "Unable to commit the Inventatory SQLite schema upgrade");
    return fail();
  }
  return true;
}
// Shown after "This backup can't be restored: ".
constexpr const char* kNewerVersion = "it's from a newer Inventatory, so update first";

}  // namespace

bool inventoryIsNewer(const filesystem::path& path) {
  SqliteConnection connection;
  sqlite3_int64 version = 0;
  return openDatabaseReadOnly(path, connection) && queryInt64(connection, "PRAGMA user_version", version) &&
         version > kInventoryDatabaseSchemaVersion;
}

bool ensureInventoryDatabaseSchema(SqliteConnection& connection, string* error) {
  if (connection.db == nullptr) {
    if (error != nullptr) *error = "SQLite connection is not open";
    return false;
  }
  sqlite3_int64 version = 0;
  if (!queryInt64(connection, "PRAGMA user_version", version)) {
    setSqlError(connection, error, "Unsupported Inventatory SQLite schema version");
    return false;
  }
  if (version > kInventoryDatabaseSchemaVersion) {
    if (error != nullptr) *error = kNewerVersion;
    return false;
  }
  if (version < 0) {
    setSqlError(connection, error, "Unsupported Inventatory SQLite schema version");
    return false;
  }
  bool hasUserTables = false;
  if (!queryHasRows(connection, "SELECT 1 FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%' LIMIT 1",
                    hasUserTables)) {
    setSqlError(connection, error, "Unable to inspect the Inventatory SQLite schema");
    return false;
  }
  if (hasUserTables) {
    if (version >= kInventoryOldestSchemaVersion && version < kInventoryDatabaseSchemaVersion) {
      return upgradeSchema(connection, static_cast<int>(version), error);
    }
    if (version != kInventoryDatabaseSchemaVersion ||
        !validateCurrentSchema(connection, error, kInventoryDatabaseSchemaVersion)) {
      if (error != nullptr && error->empty()) *error = "Unsupported or invalid Inventatory SQLite schema";
      return false;
    }
    return true;
  }
  if (version != 0) {
    setSqlError(connection, error, "Unsupported Inventatory SQLite schema version");
    return false;
  }
  if (!execSql(connection, "BEGIN IMMEDIATE TRANSACTION")) {
    setSqlError(connection, error, "Unable to begin SQLite schema initialization");
    return false;
  }
  const auto fail = [&]() {
    execSql(connection, "ROLLBACK");
    return false;
  };
  if (!createSchemaObjects(connection, error) || !createSchemaIndexes(connection, error) ||
      !execSql(connection, "PRAGMA user_version = " + to_string(kInventoryDatabaseSchemaVersion)) ||
      !validateInventoryDatabase(connection, error))
    return fail();
  if (!execSql(connection, "COMMIT")) {
    setSqlError(connection, error, "Unable to commit SQLite schema initialization");
    return fail();
  }
  return true;
}

bool validateInventoryDataValues(SqliteConnection& connection, string* error) {
  if (connection.db == nullptr) {
    if (error != nullptr) *error = "SQLite connection is not open";
    return false;
  }
  return validateDataValues(connection, error);
}

bool validateInventoryDatabase(SqliteConnection& connection, string* error) {
  if (connection.db == nullptr) {
    if (error != nullptr) *error = "SQLite connection is not open";
    return false;
  }
  sqlite3_int64 version = 0;
  const bool known = queryInt64(connection, "PRAGMA user_version", version);
  if (known && version > kInventoryDatabaseSchemaVersion) {
    if (error != nullptr) *error = kNewerVersion;
    return false;
  }
  if (!known || version < kInventoryOldestSchemaVersion) {
    setSqlError(connection, error, "Unsupported Inventatory SQLite schema version");
    return false;
  }
  // An older database is validated as-is; it is upgraded only on a read-write open.
  if (!validateCurrentSchema(connection, error, static_cast<int>(version)) || !validateDataValues(connection, error) ||
      !readIntegrityOk(connection, error)) {
    return false;
  }
  return validateInventoryCommitHistory(connection, error);
}

}  // namespace inventatory
