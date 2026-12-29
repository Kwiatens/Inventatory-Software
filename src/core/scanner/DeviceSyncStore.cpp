// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/scanner/InventatoryScanProtocol.h"

#include "core/inventory/InventoryInternals.h"
#include "core/inventory/SameNameParts.h"
#include "core/storage/InventorySqlite.h"
#include "core/storage/InventoryStorageInternal.h"

#include <algorithm>
#include <ctime>
#include <limits>

namespace inventatory {

using namespace std;

namespace {

int boundedSqliteLimit(size_t limit) {
  return static_cast<int>(min(limit, static_cast<size_t>(numeric_limits<int>::max())));
}

enum class StoredEventIdentity { Unused, Same, Different, Failed };

// Compares an event with the stored row of its id. A different scan under that id is refused:
// the device numbers its events, so accepting it would ack and lose the scan.
StoredEventIdentity storedEventIdentity(SqliteConnection& connection, const string& deviceId,
                                        const DeviceSyncEvent& event) {
  SqliteStatement statement;
  if (sqliteApi().prepare_v2(
          connection.db,
          "SELECT device_id, event_type, event_code, event_value FROM inventatory_device_events WHERE event_id=? LIMIT 1",
          -1, &statement.stmt, nullptr) != SQLITE_OK) {
    return StoredEventIdentity::Failed;
  }
  sqliteApi().bind_text(statement.stmt, 1, event.eventId.c_str(), -1, SQLITE_TRANSIENT);
  const auto step = sqliteApi().step(statement.stmt);
  if (step == SQLITE_DONE) return StoredEventIdentity::Unused;
  if (step != SQLITE_ROW || sqliteApi().column_type(statement.stmt, 0) != SQLITE_TEXT)
    return StoredEventIdentity::Failed;
  int storedValue = 0;
  if (!sqliteInt32(statement.stmt, 3, storedValue)) return StoredEventIdentity::Failed;
  const bool same = sqliteText(statement.stmt, 0) == deviceId && sqliteText(statement.stmt, 1) == event.type &&
                    sqliteText(statement.stmt, 2) == event.code && storedValue == event.value;
  return same ? StoredEventIdentity::Same : StoredEventIdentity::Different;
}

constexpr char kHeldScanMessage[] = "Check it in Inventatory";

bool insertEvent(SqliteConnection& connection, const string& deviceId, const DeviceSyncEvent& event, bool held) {
  SqliteStatement statement;
  const char* sql = R"SQL(
    INSERT OR IGNORE INTO inventatory_device_events
      (event_id, device_id, event_type, event_code, event_value, received_at, state, result_id, result_status,
       result_code, result_message, completed_at)
    VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)
  )SQL";
  if (sqliteApi().prepare_v2(connection.db, sql, -1, &statement.stmt, nullptr) != SQLITE_OK) return false;
  sqliteApi().bind_text(statement.stmt, 1, event.eventId.c_str(), -1, SQLITE_TRANSIENT);
  sqliteApi().bind_text(statement.stmt, 2, deviceId.c_str(), -1, SQLITE_TRANSIENT);
  sqliteApi().bind_text(statement.stmt, 3, event.type.c_str(), -1, SQLITE_TRANSIENT);
  sqliteApi().bind_text(statement.stmt, 4, event.code.c_str(), -1, SQLITE_TRANSIENT);
  sqliteApi().bind_int(statement.stmt, 5, event.value);
  const auto now = static_cast<sqlite3_int64>(time(nullptr));
  sqliteApi().bind_int64(statement.stmt, 6, now);
  const auto resultId = held ? "result-" + makeId() : string();
  sqliteApi().bind_text(statement.stmt, 7, held ? "completed" : "received", -1, SQLITE_TRANSIENT);
  sqliteApi().bind_text(statement.stmt, 8, resultId.c_str(), -1, SQLITE_TRANSIENT);
  sqliteApi().bind_text(statement.stmt, 9, held ? "failed" : "", -1, SQLITE_TRANSIENT);
  sqliteApi().bind_text(statement.stmt, 10, held ? kDeviceScanNeedsReview : "", -1, SQLITE_TRANSIENT);
  sqliteApi().bind_text(statement.stmt, 11, held ? kHeldScanMessage : "", -1, SQLITE_TRANSIENT);
  sqliteApi().bind_int64(statement.stmt, 12, held ? now : 0);
  return sqliteApi().step(statement.stmt) == SQLITE_DONE;
}

bool acknowledgeResult(SqliteConnection& connection, const string& deviceId, const string& resultId) {
  SqliteStatement statement;
  if (sqliteApi().prepare_v2(
          connection.db, "UPDATE inventatory_device_events SET result_acknowledged=1 WHERE device_id=? AND result_id=?",
          -1, &statement.stmt, nullptr) != SQLITE_OK)
    return false;
  sqliteApi().bind_text(statement.stmt, 1, deviceId.c_str(), -1, SQLITE_TRANSIENT);
  sqliteApi().bind_text(statement.stmt, 2, resultId.c_str(), -1, SQLITE_TRANSIENT);
  return sqliteApi().step(statement.stmt) == SQLITE_DONE;
}

bool loadReceivedEventDeviceId(SqliteConnection& connection, const string& eventId, string& deviceId) {
  SqliteStatement statement;
  const char* sql =
      "SELECT device_id FROM inventatory_device_events "
      "WHERE event_id=? AND state='received' LIMIT 1";
  if (sqliteApi().prepare_v2(connection.db, sql, -1, &statement.stmt, nullptr) != SQLITE_OK) return false;
  sqliteApi().bind_text(statement.stmt, 1, eventId.c_str(), -1, SQLITE_TRANSIENT);
  if (sqliteApi().step(statement.stmt) != SQLITE_ROW || sqliteApi().column_type(statement.stmt, 0) != SQLITE_TEXT)
    return false;
  deviceId = sqliteText(statement.stmt, 0);
  return !deviceId.empty();
}

vector<DeviceSyncResult> loadResults(SqliteConnection& connection, const string& deviceId, size_t limit) {
  vector<DeviceSyncResult> results;
  if (limit == 0) return results;
  SqliteStatement statement;
  const char* sql = R"SQL(
    SELECT result_id, event_id, device_id, result_status, result_existing, result_item_name,
           result_requested_delta, result_applied_delta, result_quantity, result_location,
           result_code, result_message
    FROM inventatory_device_events
    WHERE device_id=? AND state='completed' AND result_acknowledged=0
    ORDER BY completed_at, received_at, rowid LIMIT ?
  )SQL";
  if (sqliteApi().prepare_v2(connection.db, sql, -1, &statement.stmt, nullptr) != SQLITE_OK) return results;
  sqliteApi().bind_text(statement.stmt, 1, deviceId.c_str(), -1, SQLITE_TRANSIENT);
  sqliteApi().bind_int(statement.stmt, 2, boundedSqliteLimit(limit));
  int stepResult = SQLITE_OK;
  while ((stepResult = sqliteApi().step(statement.stmt)) == SQLITE_ROW) {
    DeviceSyncResult result;
    result.resultId = sqliteText(statement.stmt, 0);
    result.eventId = sqliteText(statement.stmt, 1);
    result.deviceId = sqliteText(statement.stmt, 2);
    result.status = sqliteText(statement.stmt, 3);
    int existing = 0;
    if (!sqliteInt32(statement.stmt, 4, existing) || !sqliteInt32(statement.stmt, 6, result.requestedDelta) ||
        !sqliteInt32(statement.stmt, 7, result.appliedDelta) || !sqliteInt32(statement.stmt, 8, result.quantity)) {
      return {};
    }
    result.existing = existing != 0;
    result.itemName = sqliteText(statement.stmt, 5);
    result.location = sqliteText(statement.stmt, 9);
    result.code = sqliteText(statement.stmt, 10);
    result.message = sqliteText(statement.stmt, 11);
    results.push_back(move(result));
  }
  if (stepResult != SQLITE_DONE) results.clear();
  return results;
}

// Reopening clears the result, so the scan runs as if it had just arrived.
constexpr char kReopenEvent[] =
    "UPDATE inventatory_device_events SET state='received', result_id='', result_status='', result_existing=0, "
    "result_item_name='', result_requested_delta=0, result_applied_delta=0, result_quantity=0, "
    "result_location='', result_code='', result_message='', result_acknowledged=0, completed_at=0";
// The row stays, so the R1 sending the same scan again does not bring it back.
constexpr char kDiscardEvent[] =
    "UPDATE inventatory_device_events SET result_status='discarded', result_acknowledged=1";

// Applies `update` to failed events and counts them: the held ones or the others, all or the one with `eventId`.
bool changeFailedEvents(const filesystem::path& databasePath, size_t& count, const char* update, bool held,
                        const string& eventId = {}) {
  count = 0;
  SqliteConnection connection;
  if (!openDatabase(databasePath, connection) || !ensureInventoryDatabaseSchema(connection)) return false;
  const auto sql = string(update) +
                   " WHERE state='completed' AND result_status='failed' AND (result_code=?1)=?2 "
                   "AND (?3='' OR event_id=?3)";
  SqliteStatement statement;
  if (sqliteApi().prepare_v2(connection.db, sql.c_str(), -1, &statement.stmt, nullptr) != SQLITE_OK) return false;
  sqliteApi().bind_text(statement.stmt, 1, kDeviceScanNeedsReview, -1, SQLITE_TRANSIENT);
  sqliteApi().bind_int(statement.stmt, 2, held ? 1 : 0);
  sqliteApi().bind_text(statement.stmt, 3, eventId.c_str(), -1, SQLITE_TRANSIENT);
  if (sqliteApi().step(statement.stmt) != SQLITE_DONE) return false;
  count = static_cast<size_t>(sqliteApi().changes(connection.db));
  return true;
}

}  // namespace

bool holdDeviceScansForReview(const filesystem::path& databasePath, DeviceScanHold hold) {
  SqliteConnection connection;
  // Created on first use: files in the current format are never given new tables when they are opened.
  if (!openDatabase(databasePath, connection) || !ensureInventoryDatabaseSchema(connection) ||
      !execSql(connection, "BEGIN IMMEDIATE TRANSACTION")) {
    return false;
  }
  bool ok = execSql(connection,
                    "CREATE TABLE IF NOT EXISTS inventatory_scanner_hold "
                    "(id INTEGER PRIMARY KEY CHECK (id = 1), since INTEGER NOT NULL)") &&
            execSql(connection, "INSERT OR REPLACE INTO inventatory_scanner_hold (id, since) VALUES (1, unixepoch())");
  if (ok && hold == DeviceScanHold::NewAndWaitingScans) {
    const auto sql = string(
                         "UPDATE inventatory_device_events SET state='completed', result_status='failed', "
                         "result_id='result-' || lower(hex(randomblob(12))), result_code='") +
                     kDeviceScanNeedsReview + "', result_message='" + kHeldScanMessage +
                     "', result_acknowledged=0, completed_at=unixepoch() WHERE state='received'";
    ok = execSql(connection, sql);
  }
  if (!ok || !execSql(connection, "COMMIT")) {
    execSql(connection, "ROLLBACK");
    return false;
  }
  return true;
}

bool acceptDeviceSyncEvents(const filesystem::path& databasePath, const DeviceSyncRequest& request,
                            DeviceSyncResponse& response, string& error) {
  response = {};
  response.requestId = request.requestId;
  SqliteConnection connection;
  if (!openDatabase(databasePath, connection) || !ensureInventoryDatabaseSchema(connection) ||
      !execSql(connection, "BEGIN IMMEDIATE TRANSACTION")) {
    error = "Unable to open the durable device inbox";
    return false;
  }

  // Event rows are never deleted: the row is what makes a scan sent again, however late, a repeat.
  bool ok = true;
  for (const auto& resultId : request.resultAcks) ok = acknowledgeResult(connection, request.deviceId, resultId) && ok;
  bool held = false;
  if (tableExists(connection, "inventatory_scanner_hold")) {
    SqliteStatement hold;
    ok = sqliteApi().prepare_v2(connection.db, "SELECT 1 FROM inventatory_scanner_hold LIMIT 1", -1, &hold.stmt,
                                nullptr) == SQLITE_OK &&
         ok;
    const auto step = ok ? sqliteApi().step(hold.stmt) : SQLITE_ERROR;
    held = step == SQLITE_ROW;
    ok = ok && (held || step == SQLITE_DONE);
  }
  if (held && request.queueDepth == 0 && request.events.empty()) {
    ok = execSql(connection, "DELETE FROM inventatory_scanner_hold") && ok;
  }
  bool headConflict = false;
  for (size_t index = 0; index < request.events.size(); ++index) {
    const auto& event = request.events[index];
    const auto identity = storedEventIdentity(connection, request.deviceId, event);
    if (identity == StoredEventIdentity::Different) {
      // A clash on the head event refuses the request. One further back ends the batch: the device
      // removes accepted scans from the front only, so one applied behind it would stay queued there.
      // The clash becomes the device's next head.
      headConflict = index == 0;
      break;
    }
    if (identity == StoredEventIdentity::Failed) ok = false;
    if (identity == StoredEventIdentity::Unused) ok = insertEvent(connection, request.deviceId, event, held) && ok;
    if (ok) response.acceptedEventIds.push_back(event.eventId);
  }
  // Count inside the same transaction as acceptance and acknowledgment. Only the first
  // few results travel in a reply, so their array length cannot tell the R1 its backlog.
  // The age covers only scans not applied yet: the R1 reads it as a stuck desktop, and it shows the
  // results of a long offline batch one at a time.
  if (ok && !headConflict) {
    SqliteStatement pending;
    const char* sql = R"SQL(
      SELECT min(count(*),65535),
        min(30,max(0,unixepoch()-coalesce(min(CASE WHEN state='received' THEN received_at END),unixepoch())))
      FROM inventatory_device_events WHERE device_id=? AND
        (state='received' OR (state='completed' AND result_acknowledged=0))
    )SQL";
    ok = sqliteApi().prepare_v2(connection.db, sql, -1, &pending.stmt, nullptr) == SQLITE_OK &&
         sqliteApi().bind_text(pending.stmt, 1, request.deviceId.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
         sqliteApi().step(pending.stmt) == SQLITE_ROW && sqliteInt32(pending.stmt, 0, response.pendingCount) &&
         sqliteInt32(pending.stmt, 1, response.pendingSeconds);
  }
  if (headConflict || !ok || !execSql(connection, "COMMIT")) {
    execSql(connection, "ROLLBACK");
    error = headConflict ? "Device event id is already used by a different scan" : "Unable to persist device events";
    return false;
  }
  response.results = loadResults(connection, request.deviceId, 4);
  return true;
}

vector<DeviceSyncEvent> loadPendingDeviceSyncEvents(const filesystem::path& databasePath, size_t limit) {
  vector<DeviceSyncEvent> events;
  SqliteConnection connection;
  if (!openDatabase(databasePath, connection) || !ensureInventoryDatabaseSchema(connection)) return events;
  if (limit == 0) return events;
  SqliteStatement statement;
  // received_at has one-second resolution; ties go by rowid, never by the device's event id.
  const char* sql = R"SQL(
    SELECT event_id, device_id, event_type, event_code, event_value
    FROM inventatory_device_events WHERE state='received' ORDER BY received_at, rowid LIMIT ?
  )SQL";
  if (sqliteApi().prepare_v2(connection.db, sql, -1, &statement.stmt, nullptr) != SQLITE_OK) return events;
  sqliteApi().bind_int(statement.stmt, 1, boundedSqliteLimit(limit));
  int stepResult = SQLITE_OK;
  while ((stepResult = sqliteApi().step(statement.stmt)) == SQLITE_ROW) {
    DeviceSyncEvent event;
    event.eventId = sqliteText(statement.stmt, 0);
    event.deviceId = sqliteText(statement.stmt, 1);
    event.type = sqliteText(statement.stmt, 2);
    event.code = sqliteText(statement.stmt, 3);
    if (!sqliteInt32(statement.stmt, 4, event.value)) return {};
    events.push_back(move(event));
  }
  if (stepResult != SQLITE_DONE) events.clear();
  return events;
}

vector<DeviceSyncEventRecord> loadDeviceSyncEventRecords(const filesystem::path& databasePath, size_t limit) {
  vector<DeviceSyncEventRecord> records;
  SqliteConnection connection;
  if (!openDatabase(databasePath, connection) || !ensureInventoryDatabaseSchema(connection)) return records;
  if (limit == 0) return records;
  SqliteStatement statement;
  const char* sql = R"SQL(
    SELECT event_id, device_id, event_type, event_code, event_value, state,
           result_status, result_code, result_message, received_at, completed_at, result_acknowledged
    FROM inventatory_device_events WHERE result_status<>'discarded'
    ORDER BY CASE WHEN state='received' THEN 0 WHEN result_status='failed' THEN 1 ELSE 2 END,
             received_at DESC, rowid DESC LIMIT ?
  )SQL";
  if (sqliteApi().prepare_v2(connection.db, sql, -1, &statement.stmt, nullptr) != SQLITE_OK) return records;
  sqliteApi().bind_int(statement.stmt, 1, boundedSqliteLimit(limit));
  int stepResult = SQLITE_OK;
  while ((stepResult = sqliteApi().step(statement.stmt)) == SQLITE_ROW) {
    DeviceSyncEventRecord record;
    record.event.eventId = sqliteText(statement.stmt, 0);
    record.deviceId = sqliteText(statement.stmt, 1);
    record.event.type = sqliteText(statement.stmt, 2);
    record.event.code = sqliteText(statement.stmt, 3);
    if (!sqliteInt32(statement.stmt, 4, record.event.value) || !sqliteTime(statement.stmt, 9, record.receivedAt) ||
        !sqliteTime(statement.stmt, 10, record.completedAt))
      return {};
    record.state = sqliteText(statement.stmt, 5);
    record.resultStatus = sqliteText(statement.stmt, 6);
    record.resultCode = sqliteText(statement.stmt, 7);
    record.resultMessage = sqliteText(statement.stmt, 8);
    int acknowledged = 0;
    if (!sqliteInt32(statement.stmt, 11, acknowledged)) return {};
    record.acknowledged = acknowledged != 0;
    records.push_back(move(record));
  }
  if (stepResult != SQLITE_DONE) records.clear();
  return records;
}

bool deviceSyncEventFailed(const DeviceSyncEventRecord& record) {
  return record.state == "completed" && record.resultStatus == "failed";
}

bool deviceSyncEventHeld(const DeviceSyncEventRecord& record) {
  return deviceSyncEventFailed(record) && record.resultCode == kDeviceScanNeedsReview;
}

bool retryFailedDeviceSyncEvents(const filesystem::path& databasePath, size_t& retriedCount) {
  return changeFailedEvents(databasePath, retriedCount, kReopenEvent, false);
}

bool discardFailedDeviceSyncEvents(const filesystem::path& databasePath, size_t& discardedCount) {
  return changeFailedEvents(databasePath, discardedCount, kDiscardEvent, false);
}

bool decideHeldDeviceScans(const filesystem::path& databasePath, HeldScanDecision decision, const string& eventId,
                           size_t& changedCount) {
  return changeFailedEvents(databasePath, changedCount,
                            decision == HeldScanDecision::Apply ? kReopenEvent : kDiscardEvent, true, eventId);
}

DeviceLookupResult lookupDeviceItem(const filesystem::path& databasePath, const DeviceLookupRequest& request) {
  DeviceLookupResult result;
  result.lookupId = request.lookupId;
  const auto code = trim(request.code);
  if (code.empty() || code.size() > 64) {
    result.status = "not_found";
    return result;
  }

  SqliteConnection connection;
  if (!openDatabase(databasePath, connection)) {
    result.status = "unavailable";
    return result;
  }

  // The name shown here is what the user confirms, so it must be the part the scan will change.
  // applyDeviceQuantity() resolves a number by machine code only; a vendor number made of digits
  // must not name another part.
  const auto machineCode = normalizeMachineCode(code);
  const char* sql = machineCode.empty() ? "SELECT id, part_name FROM inventatory_items "
                                          "WHERE digikey_part_number=?1 COLLATE NOCASE OR sku=?1 COLLATE NOCASE LIMIT 2"
                                        : "SELECT id, part_name FROM inventatory_items WHERE machine_code=?1 LIMIT 2";
  const auto& wanted = machineCode.empty() ? code : machineCode;
  string itemId;
  {
    SqliteStatement statement;
    if (sqliteApi().prepare_v2(connection.db, sql, -1, &statement.stmt, nullptr) != SQLITE_OK) {
      result.status = "unavailable";
      return result;
    }
    sqliteApi().bind_text(statement.stmt, 1, wanted.c_str(), -1, SQLITE_TRANSIENT);
    auto step = sqliteApi().step(statement.stmt);
    if (step == SQLITE_ROW) {
      itemId = sqliteText(statement.stmt, 0);
      result.itemName = sqliteText(statement.stmt, 1);
      step = sqliteApi().step(statement.stmt);
    }
    if (step != SQLITE_DONE || itemId.empty()) {
      // Nothing matched, two parts did, or the read failed: no name is safe to show.
      result.itemName.clear();
      result.status = step == SQLITE_DONE || step == SQLITE_ROW ? "not_found" : "unavailable";
      return result;
    }
  }
  result.status = "found";
  // Only this part and those sharing its name: the R1 waits 600 ms, less than loading a workspace with a
  // long history takes.
  vector<InventoryItem> items;
  vector<InventatoryRack> racks;
  if (loadItemsFromInventatoryTable(connection, items, itemId) && loadRacks(connection, racks)) {
    const auto item = find_if(items.begin(), items.end(), [&](const InventoryItem& row) { return row.id == itemId; });
    if (item != items.end()) result.itemName = deviceItemName(*item, sameNameDetail(*item, items, racks));
  }
  return result;
}

bool completeDeviceSyncEvent(InventoryStore& store, const filesystem::path& databasePath,
                             const DeviceSyncResult& result, const InventoryStore* previousStore) {
  // Finalize IDs on the snapshot that is committed and returned to the app. saveWithCommit()
  // normalizes only a private copy, so the live item would otherwise lack its IDs for auto-label.
  auto finalized = store;
  ensureInventoryIdentifiers(finalized.items());

  if (result.eventId.empty()) return false;
  string deviceId = result.deviceId;
  if (deviceId.empty()) {
    SqliteConnection identityConnection;
    if (!openDatabaseReadOnly(databasePath, identityConnection) || !validateInventoryDatabase(identityConnection) ||
        !loadReceivedEventDeviceId(identityConnection, result.eventId, deviceId)) {
      // Without an explicit device id, take it from the pending inbox row, so a completion
      // cannot match an arbitrary event id.
      return false;
    }
  }

  DeviceEventCommit commit;
  commit.eventId = result.eventId;
  commit.deviceId = deviceId;
  commit.resultId = result.resultId;
  commit.status = result.status;
  commit.existing = result.existing;
  commit.itemName = result.itemName;
  commit.requestedDelta = result.requestedDelta;
  commit.appliedDelta = result.appliedDelta;
  commit.quantity = result.quantity;
  commit.location = result.location;
  commit.code = result.code;
  commit.message = result.message;
  commit.completedAt = time(nullptr);
  InventoryStore persistedStore;
  if (previousStore == nullptr && !persistedStore.load(databasePath)) return false;
  const auto& movementBaseline = previousStore == nullptr ? persistedStore : *previousStore;
  const auto movements = inventoryMovementDiff(movementBaseline, finalized, "scanner", result.eventId,
                                               commit.completedAt);
  InventoryCommitDraft draft;
  draft.source = "scanner";
  draft.reference = result.eventId;
  draft.message = result.message.empty() ? "Scanner update" : result.message;
  InventoryCommit created;
  InventoryWriteFailure failure;
  if (!finalized.saveWithCommit(databasePath, movementBaseline, draft, movements, &commit, &created, &failure))
    return false;
  finalized.revision = created.id.empty() ? movementBaseline.revision : InventoryRevision{created.id, created.sequence};
  store = move(finalized);
  return true;
}

}  // namespace inventatory
