// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Internal SQLite helpers shared by inventory persistence files.

#pragma once

#include "core/inventory/Inventory.h"
#include <sqlite3.h>

namespace inventatory {

struct SqliteApi {
  decltype(&::sqlite3_initialize) initialize = &::sqlite3_initialize;
  decltype(&::sqlite3_open_v2) open_v2 = &::sqlite3_open_v2;
  decltype(&::sqlite3_db_config) db_config = &::sqlite3_db_config;
  decltype(&::sqlite3_close) close = &::sqlite3_close;
  decltype(&::sqlite3_exec) exec = &::sqlite3_exec;
  decltype(&::sqlite3_errmsg) errmsg = &::sqlite3_errmsg;
  decltype(&::sqlite3_prepare_v2) prepare_v2 = &::sqlite3_prepare_v2;
  decltype(&::sqlite3_step) step = &::sqlite3_step;
  decltype(&::sqlite3_finalize) finalize = &::sqlite3_finalize;
  decltype(&::sqlite3_reset) reset = &::sqlite3_reset;
  decltype(&::sqlite3_clear_bindings) clear_bindings = &::sqlite3_clear_bindings;
  decltype(&::sqlite3_bind_text) bind_text = &::sqlite3_bind_text;
  decltype(&::sqlite3_bind_int) bind_int = &::sqlite3_bind_int;
  decltype(&::sqlite3_bind_int64) bind_int64 = &::sqlite3_bind_int64;
  decltype(&::sqlite3_bind_null) bind_null = &::sqlite3_bind_null;
  decltype(&::sqlite3_column_int) column_int = &::sqlite3_column_int;
  decltype(&::sqlite3_column_int64) column_int64 = &::sqlite3_column_int64;
  decltype(&::sqlite3_column_type) column_type = &::sqlite3_column_type;
  decltype(&::sqlite3_column_text) column_text = &::sqlite3_column_text;
  decltype(&::sqlite3_column_bytes) column_bytes = &::sqlite3_column_bytes;
  decltype(&::sqlite3_changes) changes = &::sqlite3_changes;
  decltype(&::sqlite3_busy_timeout) busy_timeout = &::sqlite3_busy_timeout;
  decltype(&::sqlite3_backup_init) backup_init = &::sqlite3_backup_init;
  decltype(&::sqlite3_backup_step) backup_step = &::sqlite3_backup_step;
  decltype(&::sqlite3_backup_finish) backup_finish = &::sqlite3_backup_finish;
  decltype(&::sqlite3_free) free = &::sqlite3_free;

  bool load();
};

SqliteApi& sqliteApi();

// Each wrapper owns one handle and closes it in its destructor, so it must not be copied: a copy
// would close the same handle twice. Moving is also off; no caller hands a handle on.
struct SqliteConnection {
  sqlite3* db = nullptr;
  SqliteConnection() = default;
  ~SqliteConnection();
  SqliteConnection(const SqliteConnection&) = delete;
  SqliteConnection& operator=(const SqliteConnection&) = delete;
};

struct SqliteStatement {
  sqlite3_stmt* stmt = nullptr;
  SqliteStatement() = default;
  ~SqliteStatement();
  SqliteStatement(const SqliteStatement&) = delete;
  SqliteStatement& operator=(const SqliteStatement&) = delete;
};

string sqliteText(sqlite3_stmt* stmt, int column);
bool openDatabase(const filesystem::path& path, SqliteConnection& connection, bool create = true);
bool openDatabaseReadOnly(const filesystem::path& path, SqliteConnection& connection);
// Creates a consistent snapshot without modifying the source. The destination must not exist.
// Validate the closed snapshot with validateInventoryDatabase() before publishing it.
bool createSqliteSnapshot(const filesystem::path& sourcePath, const filesystem::path& destinationPath,
                          string* error = nullptr);
bool execSql(SqliteConnection& connection, const string& sql);
bool tableExists(SqliteConnection& connection, const string& tableName);
bool tableColumnExists(SqliteConnection& connection, const string& tableName, const string& columnName);

// Shared versioned schema. ensureInventoryDatabaseSchema() upgrades an older database in place.
// Read-only validation accepts an older database unchanged, so old backups stay restorable.
constexpr int kInventoryOldestSchemaVersion = 1;
constexpr int kInventoryVendorSourcesSchemaVersion = 2;
constexpr int kInventoryHistoryRowsSchemaVersion = 3;
constexpr int kInventoryDatabaseSchemaVersion = kInventoryHistoryRowsSchemaVersion;
// ensureInventoryDatabaseSchema() is the cheap structural check. Row-value checks scan whole
// tables: validateInventoryDataValues() runs on workspace load, validateInventoryDatabase() on
// restore, backup or switch.
bool ensureInventoryDatabaseSchema(SqliteConnection& connection, string* error = nullptr);
bool validateInventoryDataValues(SqliteConnection& connection, string* error = nullptr);
bool validateInventoryDatabase(SqliteConnection& connection, string* error = nullptr);

// sqlite3_column_int()/column_int64() silently coerce and truncate. Loaders use these checked
// conversions so malformed databases cannot wrap into application-sized integers.
bool sqliteInt32(sqlite3_stmt* statement, int column, int& value);
bool sqliteUInt64(sqlite3_stmt* statement, int column, std::uint64_t& value);
bool sqliteSize(sqlite3_stmt* statement, int column, size_t& value);
bool sqliteTime(sqlite3_stmt* statement, int column, time_t& value);

}  // namespace inventatory
