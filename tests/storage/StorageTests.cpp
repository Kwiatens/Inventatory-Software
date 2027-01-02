// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The database file and atomic writes.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/FileFixtures.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include "app/persistence/InventorySaver.h"
#include "core/bom/BomProjectStore.h"
#include "core/inventory/Inventory.h"
#include "core/scanner/InventatoryScanProtocol.h"
#include "core/storage/AtomicFile.h"
#include "core/storage/InventorySqlite.h"
#include "core/storage/PrivateFiles.h"

#ifndef _WIN32
#include <csignal>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/resource.h>
#endif
#ifdef __linux__
#include <cerrno>
#include <sys/syscall.h>
#include <sys/xattr.h>

namespace {
bool flushFails = false;
}
// Takes the place of the function of the C library in this program, so that a flush can fail.
extern "C" int fsync(int file) {
  if (!flushFails) return static_cast<int>(syscall(SYS_fsync, file));
  errno = EIO;
  return -1;
}
#endif

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

#ifndef _WIN32
void testAtomicFileLinks() {
  const auto root = testTempRoot() / ("inventatory-atomic-file-test-" + to_string(getpid()));
  error_code ignored;
  filesystem::remove_all(root, ignored);
  filesystem::create_directories(root / "real");
  filesystem::create_directories(root / "config");
  string error;

  // Plain replacement leaves exactly one file behind.
  assert(writeFileAtomically(root / "config" / "plain.conf", "first", &error));
  assert(writeFileAtomically(root / "config" / "plain.conf", "second", &error));
  assert(readTextFile(root / "config" / "plain.conf") == "second");
  size_t entries = 0;
  for (const auto& entry : filesystem::directory_iterator(root / "config")) {
    (void)entry;
    ++entries;
  }
  assert(entries == 1);
  assert(writeFileAtomically(root / "config" / "nested" / "deeper.conf", "created", &error));

  // A dotfile-managed symlink stays a link; its target gets the content.
  writeTextFile(root / "real" / "settings.conf", "old");
  filesystem::create_symlink("../real/settings.conf", root / "config" / "settings.conf");
  assert(writeFileAtomically(root / "config" / "settings.conf", "new", &error));
  assert(filesystem::is_symlink(root / "config" / "settings.conf"));
  assert(filesystem::read_symlink(root / "config" / "settings.conf") == filesystem::path("../real/settings.conf"));
  assert(readTextFile(root / "real" / "settings.conf") == "new");
  entries = 0;
  for (const auto& entry : filesystem::directory_iterator(root / "real")) {
    (void)entry;
    ++entries;
  }
  assert(entries == 1);

  // A link whose target does not exist yet creates the target.
  filesystem::create_symlink((root / "real" / "later.conf").string(), root / "config" / "later.conf");
  assert(writeFileAtomically(root / "config" / "later.conf", "created through link", &error));
  assert(filesystem::is_symlink(root / "config" / "later.conf"));
  assert(readTextFile(root / "real" / "later.conf") == "created through link");

  // A symlink cycle cannot be followed, so the write replaces the link itself.
  filesystem::create_symlink("loop-b.conf", root / "config" / "loop-a.conf");
  filesystem::create_symlink("loop-a.conf", root / "config" / "loop-b.conf");
  assert(writeFileAtomically(root / "config" / "loop-a.conf", "loop", &error));
  assert(readTextFile(root / "config" / "loop-a.conf") == "loop");

  // Sync helpers succeed on existing paths and report missing ones.
  assert(syncFile(root / "real" / "settings.conf", &error));
  assert(syncDirectory(root / "real", &error));
  assert(!syncFile(root / "real" / "missing.conf", &error));
  assert(!error.empty());
  assert(!syncDirectory(root / "real" / "missing-directory", &error));
  assert(!error.empty());
  filesystem::remove_all(root, ignored);
}
#endif

void testInventoryItemVendorSourcesRoundTrip() {
  // Sources must survive the snapshot record, including characters the field encoding escapes.
  // A record written before sources existed still reads, with none.
  InventoryItem item;
  item.id = "source-item";
  item.partName = "Source part";
  item.vendorMetadata.provider = "digikey";
  item.vendorMetadata.providerProductNumber = "P1-ND";

  VendorProductMetadata other;
  other.provider = "tme";
  other.providerProductNumber = "TME-SYM-1";
  other.manufacturerPartNumber = "MPN \"quoted\"\tTAB";
  other.categoryId = "cat;1";
  other.categoryPath = {"Connectors", "Header|pins"};
  other.title = "Header; 2.54mm";
  other.detailedDescription = "Line one\nLine two";
  other.parameters = {{"Number of Positions", "8"}, {"Pitch = 2.54", "a;b"}};
  other.productUrl = "https://example.invalid/p/1";
  other.locale = "pl";
  item.vendorSources = {other};

  const auto line = serializeItem(item);
  InventoryItem parsed;
  assert(deserializeItemStrict(line, parsed));
  assert(parsed.vendorSources.size() == 1);
  const auto& source = parsed.vendorSources.front();
  assert(source.provider == other.provider);
  assert(source.providerProductNumber == other.providerProductNumber);
  assert(source.manufacturerPartNumber == other.manufacturerPartNumber);
  assert(source.categoryId == other.categoryId);
  assert(source.categoryPath == other.categoryPath);
  assert(source.title == other.title);
  assert(source.detailedDescription == other.detailedDescription);
  assert(source.parameters.size() == 2);
  assert(source.parameters[1].name == "Pitch = 2.54");
  assert(source.parameters[1].value == "a;b");
  assert(source.productUrl == other.productUrl);
  assert(source.locale == other.locale);
  assert(serializeItem(parsed) == line);

  // Without sources the record ends in an empty quoted field. Dropping it gives the old layout,
  // which the strict reader must still accept.
  item.vendorSources.clear();
  const string emptyField = "\t\"\"";
  const auto current = serializeItem(item);
  assert(current.size() > emptyField.size());
  assert(current.compare(current.size() - emptyField.size(), emptyField.size(), emptyField) == 0);
  const auto legacy = current.substr(0, current.size() - emptyField.size());
  InventoryItem legacyParsed;
  assert(deserializeItemStrict(legacy, legacyParsed));
  assert(legacyParsed.vendorSources.empty());
  assert(legacyParsed.vendorMetadata.provider == "digikey");

  // Unknown trailing data fails the strict reader; the lenient reader ignores a damaged record.
  InventoryItem rejected;
  assert(!deserializeItemStrict(legacy + "\t\"junk\"", rejected));
  assert(deserializeVendorSourcesFromStorage("\"not a record\" ").empty());
}

void testSqliteUpgradesLegacyDatabase() {
  // A version 1 database gains the vendor_sources column and the history rows, and keeps its data. Read-only
  // validation leaves it at version 1; the first read-write open upgrades it.
  const auto path = testTempRoot() / "inventatory-legacy-upgrade-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  {
    InventoryStore store;
    InventoryItem resistor;
    resistor.id = "legacy-resistor";
    resistor.partName = "Legacy resistor";
    resistor.quantity = 12;
    resistor.vendorMetadata.provider = "digikey";
    resistor.vendorMetadata.providerProductNumber = "R1-ND";
    resistor.vendorMetadata.parameters = {{"Resistance", "10k"}};
    InventoryItem capacitor;
    capacitor.id = "legacy-capacitor";
    capacitor.partName = "Legacy capacitor";
    capacitor.quantity = 3;
    store.items().push_back(resistor);
    store.items().push_back(capacitor);
    // Commit so the file has a history snapshot to carry through the upgrade.
    InventoryStore empty;
    InventoryCommitDraft draft;
    draft.message = "Legacy fixture";
    InventoryCommit committed;
    assert(store.saveWithCommit(path, empty, draft, {}, nullptr, &committed));
    assert(!committed.id.empty());
  }
  const auto readUserVersion = [](SqliteConnection& connection) {
    SqliteStatement statement;
    assert(sqliteApi().prepare_v2(connection.db, "PRAGMA user_version", -1, &statement.stmt, nullptr) == SQLITE_OK);
    assert(sqliteApi().step(statement.stmt) == SQLITE_ROW);
    return sqliteApi().column_int64(statement.stmt, 0);
  };
  const auto scalarInt = [](SqliteConnection& connection, const char* sql) {
    SqliteStatement statement;
    assert(sqliteApi().prepare_v2(connection.db, sql, -1, &statement.stmt, nullptr) == SQLITE_OK);
    assert(sqliteApi().step(statement.stmt) == SQLITE_ROW);
    return sqliteApi().column_int64(statement.stmt, 0);
  };
  storeAsFullSnapshots(path);
  {
    // Rebuild the file in the version 1 layout: no vendor_sources column, no snapshot field.
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    assert(scalarInt(connection, "SELECT COUNT(*) FROM inventatory_inventory_commit_items") > 0);
    assert(execSql(
        connection,
        "UPDATE inventatory_inventory_commit_items SET item_data = substr(item_data, 1, length(item_data) - 3)"));
    assert(execSql(connection, "ALTER TABLE inventatory_items DROP COLUMN vendor_sources"));
    assert(execSql(connection, "PRAGMA user_version = 1"));
  }
  {
    // Read-only validation accepts the legacy layout and cannot change it.
    SqliteConnection connection;
    assert(openDatabaseReadOnly(path, connection));
    string error;
    assert(validateInventoryDatabase(connection, &error));
    assert(readUserVersion(connection) == 1);
    assert(!tableColumnExists(connection, "inventatory_items", "vendor_sources"));
  }
  {
    // The first read-write open upgrades the file. A second open changes nothing.
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    string error;
    assert(ensureInventoryDatabaseSchema(connection, &error));
    assert(readUserVersion(connection) == kInventoryDatabaseSchemaVersion);
    assert(tableColumnExists(connection, "inventatory_items", "vendor_sources"));
    assert(scalarInt(connection, "SELECT COUNT(*) FROM inventatory_items WHERE vendor_sources = ''") == 2);
    assert(ensureInventoryDatabaseSchema(connection, &error));
    assert(readUserVersion(connection) == kInventoryDatabaseSchemaVersion);
    assert(validateInventoryDatabase(connection, &error));
  }
  {
    InventoryStore reloaded;
    assert(reloaded.load(path));
    assert(reloaded.items().size() == 2);
    const InventoryItem* loaded = nullptr;
    for (const auto& item : reloaded.items()) {
      if (item.id == "legacy-resistor") loaded = &item;
    }
    assert(loaded != nullptr);
    assert(loaded->partName == "Legacy resistor");
    assert(loaded->quantity == 12);
    assert(loaded->vendorMetadata.provider == "digikey");
    assert(loaded->vendorMetadata.providerProductNumber == "R1-ND");
    assert(loaded->vendorMetadata.parameters.size() == 1);
    assert(loaded->vendorSources.empty());

    // A source attached after the upgrade is written to the new column and read back.
    for (auto& item : reloaded.items()) {
      if (item.id != "legacy-resistor") continue;
      VendorProductMetadata other;
      other.provider = "tme";
      other.providerProductNumber = "TME-SYM-1";
      item.vendorSources = {other};
    }
    assert(reloaded.save(path));
  }
  {
    InventoryStore again;
    assert(again.load(path));
    const InventoryItem* loaded = nullptr;
    for (const auto& item : again.items()) {
      if (item.id == "legacy-resistor") loaded = &item;
    }
    assert(loaded != nullptr);
    assert(loaded->vendorSources.size() == 1);
    assert(loaded->vendorSources.front().provider == "tme");
    assert(loaded->vendorSources.front().providerProductNumber == "TME-SYM-1");
    assert(loaded->vendorMetadata.provider == "digikey");
  }
  filesystem::remove(path, cleanupError);
}

void testSqliteRejectsIncompleteLegacyDatabase() {
  // An incomplete legacy database is refused without changes, and so is an unknown version.
  const auto path = testTempRoot() / "inventatory-legacy-incomplete-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  {
    InventoryStore store;
    InventoryItem item;
    item.id = "incomplete-item";
    item.partName = "Incomplete part";
    store.items().push_back(item);
    assert(store.save(path));
  }
  storeAsFullSnapshots(path);
  const auto readUserVersion = [](SqliteConnection& connection) {
    SqliteStatement statement;
    assert(sqliteApi().prepare_v2(connection.db, "PRAGMA user_version", -1, &statement.stmt, nullptr) == SQLITE_OK);
    assert(sqliteApi().step(statement.stmt) == SQLITE_ROW);
    return sqliteApi().column_int64(statement.stmt, 0);
  };
  {
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    assert(execSql(connection, "ALTER TABLE inventatory_items DROP COLUMN vendor_sources"));
    assert(execSql(connection, "ALTER TABLE inventatory_items DROP COLUMN rack_assignment"));
    assert(execSql(connection, "PRAGMA user_version = 1"));
  }
  {
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    string error;
    assert(!ensureInventoryDatabaseSchema(connection, &error));
    assert(readUserVersion(connection) == 1);
    assert(!tableColumnExists(connection, "inventatory_items", "vendor_sources"));
    assert(!validateInventoryDatabase(connection, &error));
    assert(readUserVersion(connection) == 1);
  }
  {
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    assert(execSql(connection, "PRAGMA user_version = 5"));  // from a newer app
    string error;
    assert(!ensureInventoryDatabaseSchema(connection, &error));
    assert(!validateInventoryDatabase(connection, &error));
    assert(readUserVersion(connection) == 5);
  }
  filesystem::remove(path, cleanupError);
}

void testSqliteSchemaValidation() {
  const auto unsupportedPath = testTempRoot() / "inventatory-unsupported-schema-test.db";
  const auto invalidPath = testTempRoot() / "inventatory-invalid-schema-test.db";
  error_code cleanupError;
  filesystem::remove(unsupportedPath, cleanupError);
  filesystem::remove(invalidPath, cleanupError);
  const auto readBytes = [](const filesystem::path& path) {
    ifstream input(path, ios::binary);
    return string((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
  };
  const auto readUserVersion = [](SqliteConnection& connection) {
    SqliteStatement statement;
    assert(sqliteApi().prepare_v2(connection.db, "PRAGMA user_version", -1, &statement.stmt, nullptr) == SQLITE_OK);
    assert(sqliteApi().step(statement.stmt) == SQLITE_ROW);
    assert(sqliteApi().column_type(statement.stmt, 0) == SQLITE_INTEGER);
    return sqliteApi().column_int64(statement.stmt, 0);
  };
  const auto readSchema = [](SqliteConnection& connection) {
    SqliteStatement statement;
    assert(sqliteApi().prepare_v2(connection.db,
                                  "SELECT name, sql FROM sqlite_master WHERE type IN ('table', 'index') ORDER BY name",
                                  -1, &statement.stmt, nullptr) == SQLITE_OK);
    string schema;
    int stepResult = SQLITE_OK;
    while ((stepResult = sqliteApi().step(statement.stmt)) == SQLITE_ROW) {
      if (!schema.empty()) schema += '|';
      schema += sqliteText(statement.stmt, 0) + ':' + sqliteText(statement.stmt, 1);
    }
    assert(stepResult == SQLITE_DONE);
    return schema;
  };

  {
    SqliteConnection connection;
    assert(openDatabase(unsupportedPath, connection));
    assert(execSql(connection, R"SQL(
      CREATE TABLE inventatory_items (
        id TEXT PRIMARY KEY, part_name TEXT NOT NULL, manufacturer TEXT NOT NULL, category TEXT NOT NULL,
        quantity INTEGER NOT NULL, reorder_threshold INTEGER NOT NULL, location TEXT NOT NULL,
        tags TEXT NOT NULL, parameters TEXT NOT NULL, notes TEXT NOT NULL,
        manufacturer_part_number TEXT NOT NULL, datasheet_url TEXT NOT NULL, enrichment_status TEXT NOT NULL,
        last_updated INTEGER NOT NULL
      );
    )SQL"));
  }
  {
    const auto beforeBytes = readBytes(unsupportedPath);
    SqliteConnection connection;
    assert(openDatabase(unsupportedPath, connection));
    const auto beforeVersion = readUserVersion(connection);
    const auto beforeSchema = readSchema(connection);
    string error;
    assert(!ensureInventoryDatabaseSchema(connection, &error));
    assert(readUserVersion(connection) == beforeVersion);
    assert(readSchema(connection) == beforeSchema);
    assert(!validateInventoryDatabase(connection, &error));
    assert(readBytes(unsupportedPath) == beforeBytes);
  }

  {
    // Entry points check only the schema; load, restore and backup must still reject a bad row.
    const auto valuesPath = testTempRoot() / "inventatory-data-values-test.db";
    filesystem::remove(valuesPath, cleanupError);
    {
      InventoryStore store;
      InventoryItem item;
      item.id = "values-item";
      item.partName = "Values part";
      item.quantity = 3;
      store.items().push_back(item);
      assert(store.save(valuesPath));
    }
    {
      SqliteConnection connection;
      assert(openDatabase(valuesPath, connection));
      assert(ensureInventoryDatabaseSchema(connection));
      assert(validateInventoryDataValues(connection));
      assert(execSql(connection, "UPDATE inventatory_items SET quantity='not-a-number'"));
      string error;
      assert(ensureInventoryDatabaseSchema(connection, &error));  // structure only, no table scans
      assert(!validateInventoryDataValues(connection, &error));
      assert(!validateInventoryDatabase(connection, &error));
    }
    InventoryStore reloaded;
    assert(!reloaded.load(valuesPath));
    filesystem::remove(valuesPath, cleanupError);
  }

  {
    // load() reports whether it had to repair stored rows, so the startup rewrite can be skipped
    // for a database that already matches memory.
    const auto normalizedPath = testTempRoot() / "inventatory-load-normalized-test.db";
    filesystem::remove(normalizedPath, cleanupError);
    {
      InventoryStore store;
      InventoryItem item;
      item.id = "normalized-item";
      item.partName = "Normalized part";
      item.category = "Resistors";
      item.quantity = 3;
      store.items().push_back(item);
      reconcileRackAssignments(store);  // the application stores reconciled rows
      assert(store.save(normalizedPath));
    }
    {
      InventoryStore store;
      bool normalized = true;
      assert(store.load(normalizedPath, &normalized));
      assert(!normalized);
    }
    {
      SqliteConnection connection;
      assert(openDatabase(normalizedPath, connection));
      assert(execSql(connection, "UPDATE inventatory_items SET inventatory_id='', machine_code=''"));
    }
    {
      InventoryStore store;
      bool normalized = false;
      assert(store.load(normalizedPath, &normalized));
      assert(normalized);
      assert(!store.items().front().inventatoryId.empty());
    }
    filesystem::remove(normalizedPath, cleanupError);
  }

  const auto duplicatePath = testTempRoot() / "inventatory-duplicate-identifiers-test.db";
  filesystem::remove(duplicatePath, cleanupError);
  {
    InventoryStore duplicate;
    duplicate.items().push_back(
        {"same-id", "First", "Acme",   "Resistors", 1, 0,  "", {}, {}, "", "",
         "",        "",      "synced", "",          0, "", 0,  "", "", "", RackAssignmentMode::Automatic,
         "",        {},      {}});
    duplicate.items().push_back(
        {"same-id", "Second", "Acme",   "Resistors", 1, 0,  "", {}, {}, "", "",
         "",        "",       "synced", "",          0, "", 0,  "", "", "", RackAssignmentMode::Automatic,
         "",        {},       {}});
    assert(!duplicate.save(duplicatePath));
  }
  filesystem::remove(duplicatePath, cleanupError);

  {
    const auto beforeBytes = readBytes(invalidPath);
    string invalidBytes;
    {
      SqliteConnection connection;
      assert(openDatabase(invalidPath, connection));
      assert(execSql(connection, "CREATE TABLE inventatory_items (id TEXT PRIMARY KEY)"));
      assert(execSql(connection, "INSERT INTO inventatory_items (id) VALUES ('preserved-row')"));
      invalidBytes = readBytes(invalidPath);
      const auto beforeVersion = readUserVersion(connection);
      const auto beforeSchema = readSchema(connection);
      string error;
      assert(!ensureInventoryDatabaseSchema(connection, &error));
      assert(readUserVersion(connection) == beforeVersion);
      assert(readSchema(connection) == beforeSchema);
    }
    assert(readBytes(invalidPath) == invalidBytes);
    assert(invalidBytes != beforeBytes);
    {
      SqliteConnection connection;
      assert(openDatabaseReadOnly(invalidPath, connection));
      SqliteStatement statement;
      assert(sqliteApi().prepare_v2(connection.db, "SELECT id FROM inventatory_items", -1, &statement.stmt, nullptr) ==
             SQLITE_OK);
      assert(sqliteApi().step(statement.stmt) == SQLITE_ROW);
      assert(sqliteText(statement.stmt, 0) == "preserved-row");
    }
  }
  {
    SqliteConnection connection;
    assert(openDatabaseReadOnly(invalidPath, connection));
    assert(readUserVersion(connection) == 0);
    string error;
    assert(!validateInventoryDatabase(connection, &error));
  }

  {
    const auto completionPath = testTempRoot() / "inventatory-device-event-completion-test.db";
    filesystem::remove(completionPath, cleanupError);
    InventoryStore original;
    InventoryItem item;
    item.id = "completion-item";
    item.partName = "Completion part";
    item.quantity = 1;
    original.items().push_back(item);
    assert(original.save(completionPath));

    DeviceSyncRequest request;
    request.protocolVersion = 1;
    request.requestId = "completion-sync";
    request.deviceId = "device-a";
    request.events = {{"completion-event", "inventory.adjust", "completion-item", 1, ""}};
    DeviceSyncResponse response;
    string error;
    assert(acceptDeviceSyncEvents(completionPath, request, response, error));
    const auto pendingCompletion = loadPendingDeviceSyncEvents(completionPath);
    assert(pendingCompletion.size() == 1);
    assert(pendingCompletion.front().deviceId == "device-a");

    vector<InventoryCommit> commits;
    assert(loadInventoryCommits(completionPath, commits));
    const auto initialCommitCount = commits.size();

    DeviceSyncResult mismatched;
    mismatched.resultId = "completion-result-wrong-device";
    mismatched.eventId = "completion-event";
    mismatched.deviceId = "device-b";
    mismatched.status = "completed";
    mismatched.requestedDelta = 1;
    mismatched.appliedDelta = 1;
    mismatched.quantity = 2;
    InventoryStore candidate = original;
    candidate.items().front().quantity = 2;
    assert(!completeDeviceSyncEvent(candidate, completionPath, mismatched, &original));
    assert(loadInventoryCommits(completionPath, commits));
    assert(commits.size() == initialCommitCount);
    assert(loadPendingDeviceSyncEvents(completionPath).size() == 1);

    DeviceSyncResult valid = mismatched;
    valid.resultId = "completion-result";
    valid.deviceId = "device-a";
    assert(completeDeviceSyncEvent(candidate, completionPath, valid, &original));
    assert(loadInventoryCommits(completionPath, commits));
    // The first versioned write records the original snapshot and the scanner change together.
    assert(commits.size() == initialCommitCount + 2);

    // A completed event cannot be applied twice, even with the correct device identity. The failed
    // update must roll back the snapshot and append no commit.
    assert(!completeDeviceSyncEvent(candidate, completionPath, valid, &original));
    assert(loadInventoryCommits(completionPath, commits));
    assert(commits.size() == initialCommitCount + 2);

    DeviceSyncResult nonexistent = valid;
    nonexistent.eventId = "no-such-event";
    nonexistent.resultId = "no-such-result";
    assert(!completeDeviceSyncEvent(candidate, completionPath, nonexistent, &original));
    assert(loadInventoryCommits(completionPath, commits));
    assert(commits.size() == initialCommitCount + 2);
    filesystem::remove(completionPath, cleanupError);
  }

  filesystem::remove(unsupportedPath, cleanupError);
  filesystem::remove(invalidPath, cleanupError);
}

// The SQLite wrappers close their handle in the destructor, so a copy would close it twice.
static_assert(!std::is_copy_constructible_v<SqliteConnection> && !std::is_copy_assignable_v<SqliteConnection>);

static_assert(!std::is_copy_constructible_v<SqliteStatement> && !std::is_copy_assignable_v<SqliteStatement>);

static_assert(std::is_default_constructible_v<SqliteConnection> && std::is_default_constructible_v<SqliteStatement>);

// Must test the pinned, statically linked SQLite, not an ambient sqlite3.dll.
void testPinnedSqliteLibrary() {
  assert(sqliteApi().load());
  assert(sqlite3_libversion_number() == 3053004);
}

void testItemSerializationRoundTrip() {
  InventoryItem item;
  item.id = "abc";
  item.partName = "Test Part";
  item.manufacturer = "Acme";
  item.category = "Test";
  item.quantity = 2;
  item.reorderThreshold = 1;
  item.location = "Bin 1";
  item.tags = {"alpha|beta", R"(path\\value)"};
  item.parameters = {{"Voltage=nominal", "5V; tolerance=1%"}, {"Package", R"(0805\\metric)"}};
  item.notes = "Roundtrip test";
  item.labelOverride = "Bench part";
  item.vendorMetadata.provider = "digikey";
  item.vendorMetadata.providerProductNumber = "123-ND";
  item.vendorMetadata.manufacturerPartNumber = "SKU-1";
  item.vendorMetadata.categoryId = "capacitors";
  item.vendorMetadata.categoryPath = {"Passive Components", "Capacitors"};
  item.vendorMetadata.title = "CAP CER 1UF";
  item.vendorMetadata.detailedDescription = "Ceramic capacitor";
  item.vendorMetadata.parameters = {{"Capacitance", "1uF"}};
  item.vendorMetadata.productUrl = "https://example.com/vendor-product";
  item.vendorMetadata.locale = "en";
  item.digikeyPartNumber = "123";
  item.datasheetUrl = "https://example.com/datasheet";
  item.productUrl = "https://example.com/product";
  item.syncStatus = "synced";
  item.sku = "SKU-1";
  item.lastUpdated = 1710000000;
  item.machineCode = "0002";

  const auto line = serializeItem(item);
  InventoryItem restored;
  assert(deserializeItemStrict(line, restored));
  assert(restored.partName == item.partName);
  assert(restored.parameters.size() == 2);
  assert(restored.tags.size() == 2);
  assert(restored.tags == item.tags);
  assert(restored.parameters[0].name == item.parameters[0].name);
  assert(restored.parameters[0].value == item.parameters[0].value);
  assert(restored.inventatoryId == item.inventatoryId);
  assert(restored.machineCode == item.machineCode);
  assert(restored.labelOverride == item.labelOverride);
  assert(restored.vendorMetadata.provider == item.vendorMetadata.provider);
  assert(restored.vendorMetadata.categoryPath == item.vendorMetadata.categoryPath);
  assert(restored.vendorMetadata.parameters.size() == 1);
  assert(restored.vendorMetadata.parameters.front().name == "Capacitance");
  assert(restored.vendorMetadata.parameters.front().value == "1uF");
}

void testIncompleteRackLoadIsNotWrittenBack() {
  // A failed rack read must keep the in-memory store and never write back the partial items.
  const auto databasePath = testTempRoot() / "inventatory-incomplete-load-test.db";
  error_code removeError;
  filesystem::remove(databasePath, removeError);

  InventoryStore persisted;
  persisted.items().push_back({"persisted-item",
                               "Persisted item",
                               "Acme",
                               "Resistors",
                               7,
                               0,
                               "",
                               {},
                               {},
                               "",
                               "",
                               "",
                               "",
                               "synced",
                               "",
                               0,
                               "",
                               0,
                               "",
                               "",
                               "",
                               RackAssignmentMode::Automatic,
                               "",
                               {},
                               {}});
  assert(persisted.save(databasePath));

  {
    SqliteConnection connection;
    assert(openDatabase(databasePath, connection));
    assert(execSql(connection, "DROP TABLE inventatory_racks; CREATE TABLE inventatory_racks (id TEXT PRIMARY KEY)"));
  }

  InventoryStore retained;
  retained.items().push_back(
      {"live-item", "Live item", "Acme",   "Capacitors", 3, 0,  "", {}, {}, "", "",
       "",          "",          "synced", "",           0, "", 0,  "", "", "", RackAssignmentMode::Automatic,
       "",          {},          {}});
  assert(!retained.load(databasePath));
  assert(retained.items().size() == 1);
  assert(retained.items().front().id == "live-item");

  {
    SqliteConnection verification;
    assert(openDatabase(databasePath, verification));
    SqliteStatement statement;
    assert(sqliteApi().prepare_v2(verification.db, "SELECT COUNT(*) FROM inventatory_items", -1, &statement.stmt,
                                  nullptr) == SQLITE_OK);
    assert(sqliteApi().step(statement.stmt) == SQLITE_ROW);
    assert(sqliteApi().column_int(statement.stmt, 0) == 1);
  }
  filesystem::remove(databasePath, removeError);
  assert(!removeError);
}

void testMachineCodeSqliteRoundTrip() {
  const auto tempPath = testTempRoot() / "inventatory-machine-code-roundtrip.db";
  InventoryStore store;
  InventoryItem item;
  item.id = "roundtrip-1";
  item.partName = "Roundtrip part";
  item.manufacturer = "Acme";
  item.category = "Diodes";
  item.quantity = 1;
  item.lastUpdated = 1710000000;
  item.machineCode = "0002";
  item.tags = {"lab|bench", R"(path\fixture)"};
  item.parameters = {{"Test=Point", "A;B=C"}};
  item.labelOverride = "Bench diode";
  item.vendorMetadata.provider = "digikey";
  item.vendorMetadata.categoryPath = {"Diodes"};
  item.vendorMetadata.title = "General purpose diode";
  item.vendorMetadata.parameters = {{"Reverse Voltage", "40V"}};
  store.items().push_back(item);

  assert(store.save(tempPath));
  InventoryStore loaded;
  assert(loaded.load(tempPath));
  assert(!loaded.items().empty());
  assert(loaded.items().front().machineCode == "0002");
  assert(loaded.items().front().tags == item.tags);
  assert(loaded.items().front().parameters.size() == 1);
  assert(loaded.items().front().parameters.front().name == "Test=Point");
  assert(loaded.items().front().parameters.front().value == "A;B=C");
  assert(loaded.items().front().labelOverride == "Bench diode");
  assert(loaded.items().front().vendorMetadata.provider == "digikey");
  assert(loaded.items().front().vendorMetadata.categoryPath == vector<string>({"Diodes"}));
  assert(loaded.items().front().vendorMetadata.parameters.size() == 1);
  filesystem::remove(tempPath);
}

void testEmbeddedNulItemNameIsStoredIntact() {
  const auto tempPath = testTempRoot() / "inventatory-embedded-nul-name.db";
  filesystem::remove(tempPath);
  InventoryStore store;
  InventoryItem item;
  item.id = "nul-name-1";
  item.partName = string("abc\0def", 7);
  item.quantity = 1;
  item.lastUpdated = 1710000000;
  store.items().push_back(item);
  assert(store.save(tempPath));

  // The item reader stops at a NUL, so check the stored bytes directly with length() and hex().
  {
    // Close the connection before removing the file; Windows cannot delete an open file.
    SqliteConnection connection;
    assert(openDatabaseReadOnly(tempPath, connection));
    SqliteStatement statement;
    assert(sqliteApi().prepare_v2(connection.db,
                                  "SELECT length(CAST(part_name AS BLOB)), hex(part_name) "
                                  "FROM inventatory_items WHERE id = ?",
                                  -1, &statement.stmt, nullptr) == SQLITE_OK);
    assert(sqliteApi().bind_text(statement.stmt, 1, "nul-name-1", -1, SQLITE_TRANSIENT) == SQLITE_OK);
    assert(sqliteApi().step(statement.stmt) == SQLITE_ROW);
    assert(sqliteApi().column_int64(statement.stmt, 0) == 7);
    assert(sqliteText(statement.stmt, 1) == "61626300646566");
  }
  filesystem::remove(tempPath);
}

void testDeviceEventInboxRecovery() {
  const auto path = testTempRoot() / "inventatory-device-event-recovery-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  InventoryStore store;
  InventoryItem item;
  item.id = "event-recovery-item";
  item.machineCode = "0007";
  item.partName = "Recovery part";
  item.quantity = 1;
  store.items().push_back(item);
  assert(store.save(path));

  DeviceSyncRequest request;
  request.protocolVersion = 1;
  request.requestId = "recovery-sync";
  request.deviceId = "r1-recovery";
  request.firmwareVersion = "0.1.0";
  request.mode = "ready";
  request.rssi = -40;
  request.queueDepth = 1;
  request.events = {{"recovery-event", "inventory.adjust", "9999", 1, ""}};
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(path, request, response, error));
  const auto pending = loadPendingDeviceSyncEvents(path);
  assert(pending.size() == 1);
  assert(pending.front().deviceId == "r1-recovery");

  DeviceSyncResult failed;
  failed.resultId = "recovery-event-result";
  failed.eventId = "recovery-event";
  failed.status = "failed";
  failed.code = "unknown_item";
  failed.message = "Unknown machine code";
  assert(completeDeviceSyncEvent(store, path, failed));
  const auto failedRecords = loadDeviceSyncEventRecords(path);
  assert(failedRecords.size() == 1);
  assert(failedRecords.front().resultStatus == "failed");

  size_t retried = 0;
  assert(retryFailedDeviceSyncEvents(path, retried));
  assert(retried == 1);
  assert(loadPendingDeviceSyncEvents(path).size() == 1);
  assert(completeDeviceSyncEvent(store, path, failed));
  size_t discarded = 0;
  assert(discardFailedDeviceSyncEvents(path, discarded));
  assert(discarded == 1);
  assert(loadDeviceSyncEventRecords(path).empty());
  filesystem::remove(path, cleanupError);
}

void testOpenDatabaseCreatesParentDirectories() {
  error_code cleanupError;
  const auto tempDir = testTempRoot() / ("inventatory-test-createdir-" + to_string(time(nullptr)));
  filesystem::remove_all(tempDir, cleanupError);
  const auto dbPath = tempDir / "nested" / "subfolder" / "inventory.db";
  assert(!filesystem::exists(dbPath.parent_path()));

  {
    SqliteConnection connection;
    assert(openDatabase(dbPath, connection));
    assert(connection.db != nullptr);
    assert(filesystem::is_directory(dbPath.parent_path()));
    assert(filesystem::is_regular_file(dbPath));
    assert(ensureInventoryDatabaseSchema(connection));
  }

  InventoryStore current;
  assert(ensureInventoryCommitHistory(dbPath, current));
  vector<InventoryCommit> commits;
  assert(loadInventoryCommits(dbPath, commits));
  assert(commits.size() == 1);
  assert(commits.front().message == "Initial inventory");

  filesystem::remove_all(tempDir, cleanupError);
}

// A failed atomic write keeps the prior file and leaves no temporary file behind.
void testWriteFileAtomicallyFailureKeepsPriorFile() {
  const auto root = testTempRoot() / "inventatory-atomic-failure";
  error_code cleanupError;
  filesystem::remove_all(root, cleanupError);
  filesystem::create_directories(root);
  const auto readWhole = [](const filesystem::path& path) {
    ifstream input(path, ios::binary);
    return string((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
  };

  const auto destination = root / "settings.conf";
  assert(writeFileAtomically(destination, "previous\n"));

  // A regular file where a folder is needed makes the write impossible.
  const auto blocking = root / "blocking";
  {
    ofstream output(blocking, ios::binary);
    output << "not a folder";
  }
  string error;
  assert(!writeFileAtomically(blocking / "child.conf", "new\n", &error));
  assert(!error.empty());
  assert(readWhole(blocking) == "not a folder");

  // A folder cannot be replaced by a file, and the failed replace must leave no temp file.
  const auto folder = root / "folder";
  filesystem::create_directories(folder);
  error.clear();
  assert(!writeFileAtomically(folder, "new\n", &error));
  assert(!error.empty());
  assert(filesystem::is_directory(folder));

  assert(readWhole(destination) == "previous\n");
  size_t entries = 0;
  for (const auto& entry : filesystem::directory_iterator(root)) {
    (void)entry;
    ++entries;
  }
  assert(entries == 3);  // settings.conf, blocking and folder; no temporary file
  filesystem::remove_all(root, cleanupError);
}

// Saving what a file already holds must not write to the disk; anything else must.
void testWriteFileAtomicallySkipsUnchangedFile() {
  const auto root = testTempRoot() / "inventatory-atomic-unchanged";
  error_code cleanupError;
  filesystem::remove_all(root, cleanupError);
  const auto file = root / "settings.conf";
  const auto writes = [&](string_view contents) {
    const auto longAgo = filesystem::last_write_time(file) - chrono::hours(1);
    filesystem::last_write_time(file, longAgo);
    assert(writeFileAtomically(file, contents));
    ifstream input(file, ios::binary);
    assert(string((istreambuf_iterator<char>(input)), istreambuf_iterator<char>()) == contents);
    return filesystem::last_write_time(file) != longAgo;
  };
  assert(writeFileAtomically(file, "one\n"));
  assert(!writes("one\n"));
  assert(writes("two\n"));  // same length
  assert(writes("three\n"));
  assert(writes(""));
  assert(!writes(""));
#ifndef _WIN32
  // A file others can read is replaced by a private one even when the text is the same.
  filesystem::permissions(file, filesystem::perms::others_read, filesystem::perm_options::add);
  assert(writes(""));
  assert((filesystem::status(file).permissions() & filesystem::perms::others_all) == filesystem::perms::none);
#endif
  filesystem::remove_all(root, cleanupError);
}

// A tool wrote a count into the database without adding to the history. The app still holds the count
// from before, and must not put it back.
void testASaveDoesNotReplaceWhatAnotherProgramWrote() {
  const auto path = testTempRoot() / "another-program.db";
  InventoryStore live;
  live.items() = {mergeTestItem("led", "Red LED", 5), mergeTestItem("fuse", "Fuse", 7)};
  ensureInventoryIdentifiers(live.items());
  reconcileRackAssignments(live);
  assert(live.save(path));
  assert(ensureInventoryCommitHistory(path, live));
  assert(live.load(path));
  InventorySaver saver;
  saver.markSaved(live);
  {
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    assert(execSql(connection, "UPDATE inventatory_items SET quantity=99 WHERE id='led'"));
  }
  live.findById("fuse")->quantity = 8;
  assert(!saver.save(path, live, {}, chrono::steady_clock::now()).inventorySaved);
  assert(saver.status() == InventorySaveStatus::Conflict);
  InventoryStore onDisk;
  assert(onDisk.load(path));
  assert(onDisk.findById("led")->quantity == 99);
  assert(onDisk.findById("fuse")->quantity == 7);
}

// The history says how many pieces came and went. A count that changes without its line there can never
// be explained later.
void testACountIsNotSavedWithoutItsMovement() {
  const auto path = testTempRoot() / "movement-refused.db";
  InventoryStore live;
  live.items() = {mergeTestItem("led", "Red LED", 5)};
  ensureInventoryIdentifiers(live.items());
  reconcileRackAssignments(live);
  assert(live.save(path));
  assert(ensureInventoryCommitHistory(path, live));
  assert(live.load(path));
  InventorySaver saver;
  saver.markSaved(live);
  live.findById("led")->quantity = 6;
  {
    const FailingStatement refused("INTO inventatory_stock_movements");
    assert(!saver.save(path, live, {}, chrono::steady_clock::now()).inventorySaved);
    assert(refused.happened());
  }
  InventoryStore onDisk;
  assert(onDisk.load(path));
  assert(onDisk.findById("led")->quantity == 5);
}

#ifndef _WIN32
// No file may grow beyond this many bytes while it exists, as on a disk that is nearly full.
class SmallDisk final {
 public:
  explicit SmallDisk(rlim_t bytes) {
    signal(SIGXFSZ, SIG_IGN);
    assert(getrlimit(RLIMIT_FSIZE, &before_) == 0);
    const rlimit small = {bytes, before_.rlim_max};
    assert(setrlimit(RLIMIT_FSIZE, &small) == 0);
  }
  ~SmallDisk() { setrlimit(RLIMIT_FSIZE, &before_); }
  SmallDisk(const SmallDisk&) = delete;
  SmallDisk& operator=(const SmallDisk&) = delete;

 private:
  rlimit before_{};
};

void testAFileThatIsCutShortDoesNotReplaceTheGoodOne() {
  const auto path = testTempRoot() / "cut-short.conf";
  string error;
  assert(writeFileAtomically(path, "the good one", &error));
  bool written = true;
  {
    const SmallDisk disk(1000);
    written = writeFileAtomically(path, string(5000, 'x'), &error);
  }
  assert(!written);
  assert(readTextFile(path) == "the good one");
}
#endif

#ifdef __linux__
// The disk took the bytes but could not write them down. After a power cut the file would be empty.
void testAFileThatIsNotFlushedDoesNotReplaceTheGoodOne() {
  const auto path = testTempRoot() / "not-flushed.conf";
  string error;
  assert(writeFileAtomically(path, "the good one", &error));
  flushFails = true;
  const bool written = writeFileAtomically(path, "the new one", &error);
  flushFails = false;
  assert(!written);
  assert(readTextFile(path) == "the good one");
}
#endif

#ifndef _WIN32
int accessOf(const filesystem::path& path) {
  struct stat status{};
  assert(lstat(path.c_str(), &status) == 0);
  return static_cast<int>(status.st_mode & 07777);
}

// On many systems every user of the computer may read a new file, unless the program that makes it says
// something else.
void testOtherUsersCannotReadNewFiles() {
  const auto root = testTempRoot() / "private-files";
  filesystem::create_directories(root);
  const mode_t before = umask(0);
  const TestCleanup putBack([before] { umask(before); });
  const auto database = root / "new" / "data" / "inventory.db";
  {
    InventoryStore store;
    store.items().push_back(mergeTestItem("led", "Red LED", 5));
    ensureInventoryIdentifiers(store.items());
    assert(store.save(database));
    // Held open in the middle of a change, so the journal of SQLite is there too.
    SqliteConnection connection;
    assert(openDatabase(database, connection));
    assert(execSql(connection, "BEGIN IMMEDIATE; CREATE TABLE later (id INTEGER); INSERT INTO later VALUES (1)"));
    int files = 0;
    for (const auto& entry : filesystem::directory_iterator(database.parent_path())) {
      setTestNote(entry.path().filename().u8string());
      assert(accessOf(entry.path()) == 0600);
      ++files;
    }
    assert(files >= 2);
    setTestNote("");
  }
  assert(writeFileAtomically(root / "new" / "settings" / "settings.conf", "text"));
  assert(accessOf(root / "new" / "settings" / "settings.conf") == 0600);
  for (const char* folder : {"new", "new/data", "new/settings"}) assert(accessOf(root / folder) == 0700);

  // A file that is shared already stays shared, and SQLite's journal follows it.
  filesystem::permissions(database, filesystem::perms(0660));
  SqliteConnection connection;
  assert(openDatabase(database, connection));
  assert(accessOf(database) == 0660);
}

#ifdef __linux__
// Lets user 12345 read and write, as `setfacl -m u:12345:rwx` does. False where the disk has no such lists.
bool shareWithOneUser(const filesystem::path& path) {
  struct Entry {
    uint16_t tag;
    uint16_t access;
    uint32_t id;
  };
  const uint32_t nobody = 0xffffffffU;
  const uint32_t version = 2;
  const Entry entries[] = {
      {0x01, 7, nobody}, {0x02, 7, 12345}, {0x04, 0, nobody}, {0x10, 7, nobody}, {0x20, 0, nobody}};
  string list(reinterpret_cast<const char*>(&version), sizeof(version));
  list.append(reinterpret_cast<const char*>(entries), sizeof(entries));
  return setxattr(path.c_str(), "system.posix_acl_access", list.data(), list.size(), 0) == 0;
}

string accessListOf(const filesystem::path& path) {
  char list[256];
  const ssize_t size = getxattr(path.c_str(), "system.posix_acl_access", list, sizeof(list));
  return size > 0 ? string(list, static_cast<size_t>(size)) : string();
}

// The group's bits of the mode mean something else here: with them alone, the whole group would get in.
void testAFolderSharedWithOneUserStaysSharedWithThatUser() {
  const auto root = testTempRoot() / "shared-with-one";
  const auto old = root / "old";
  const auto restored = root / "restored";
  filesystem::create_directories(old);
  filesystem::create_directories(restored);
  assert(chmod(restored.c_str(), 0700) == 0);
  if (!shareWithOneUser(old)) return;
  closeFolderToOthers(old);
  assert(accessOf(old) == 0770);
  copyAccess(old, restored);
  assert(!accessListOf(old).empty());
  assert(accessListOf(restored) == accessListOf(old));
}
#endif

void testAnOldFolderIsClosedToOthers() {
  const auto root = testTempRoot() / "old-folders";
  filesystem::create_directories(root);
  const auto closed = [&](int access) {
    const auto folder = root / to_string(access);
    filesystem::create_directory(folder);
    assert(chmod(folder.c_str(), static_cast<mode_t>(access)) == 0);
    closeFolderToOthers(folder);
    return accessOf(folder);
  };
  assert(closed(0755) == 0700);
  assert(closed(0700) == 0700);
  // Its group may write there, so somebody shares it.
  assert(closed(0775) == 0770);
  assert(closed(02770) == 02770);
  // The user put a link here and decides about the folder behind it.
  const auto elsewhere = root / "elsewhere";
  filesystem::create_directory(elsewhere);
  assert(chmod(elsewhere.c_str(), 0755) == 0);
  filesystem::create_directory_symlink(elsewhere, root / "link");
  closeFolderToOthers(root / "link");
  assert(accessOf(elsewhere) == 0755);
}

void testCreatingFoldersReportsWhatIsInTheWay() {
  const auto root = testTempRoot() / "create-folders";
  filesystem::create_directories(root);
  error_code error;
  assert(createPrivateDirectories(root / "a" / "b", error));
  assert(!error);
  assert(!createPrivateDirectories(root / "a" / "b", error));
  assert(!error);
  createPrivateDirectories(root / "c" / "", error);
  assert(!error);
  assert(filesystem::is_directory(root / "c"));
  ofstream(root / "file") << "text";
  assert(!createPrivateDirectories(root / "file" / "b", error));
  assert(error);
  assert(!createPrivateDirectories(root / "file", error));
  assert(error);
}
#endif

}  // namespace

void inventatory_test::registerStorageTests(TestList& tests) {
#ifndef _WIN32
  tests.add("storage", "AtomicFileLinks", testAtomicFileLinks);
#endif
  tests.add("storage", "PinnedSqliteLibrary", testPinnedSqliteLibrary);
  tests.add("storage", "SqliteSchemaValidation", testSqliteSchemaValidation);
  tests.add("storage", "SqliteUpgradesLegacyDatabase", testSqliteUpgradesLegacyDatabase);
  tests.add("storage", "SqliteRejectsIncompleteLegacyDatabase", testSqliteRejectsIncompleteLegacyDatabase);
  tests.add("storage", "InventoryItemVendorSourcesRoundTrip", testInventoryItemVendorSourcesRoundTrip);
  tests.add("storage", "ItemSerializationRoundTrip", testItemSerializationRoundTrip);
  tests.add("storage", "IncompleteRackLoadIsNotWrittenBack", testIncompleteRackLoadIsNotWrittenBack);
  tests.add("storage", "MachineCodeSqliteRoundTrip", testMachineCodeSqliteRoundTrip);
  tests.add("storage", "EmbeddedNulItemNameIsStoredIntact", testEmbeddedNulItemNameIsStoredIntact);
  tests.add("storage", "WriteFileAtomicallyFailureKeepsPriorFile", testWriteFileAtomicallyFailureKeepsPriorFile);
  tests.add("storage", "WriteFileAtomicallySkipsUnchangedFile", testWriteFileAtomicallySkipsUnchangedFile);
  tests.add("storage", "DeviceEventInboxRecovery", testDeviceEventInboxRecovery);
  tests.add("storage", "OpenDatabaseCreatesParentDirectories", testOpenDatabaseCreatesParentDirectories);
  tests.add("storage", "ASaveDoesNotReplaceWhatAnotherProgramWrote", testASaveDoesNotReplaceWhatAnotherProgramWrote);
  tests.add("storage", "ACountIsNotSavedWithoutItsMovement", testACountIsNotSavedWithoutItsMovement);
#ifndef _WIN32
  tests.add("storage", "OtherUsersCannotReadNewFiles", testOtherUsersCannotReadNewFiles);
  tests.add("storage", "AnOldFolderIsClosedToOthers", testAnOldFolderIsClosedToOthers);
#ifdef __linux__
  tests.add("storage", "AFolderSharedWithOneUserStaysSharedWithThatUser",
            testAFolderSharedWithOneUserStaysSharedWithThatUser);
#endif
  tests.add("storage", "CreatingFoldersReportsWhatIsInTheWay", testCreatingFoldersReportsWhatIsInTheWay);
  tests.add("storage", "AFileThatIsCutShortDoesNotReplaceTheGoodOne", testAFileThatIsCutShortDoesNotReplaceTheGoodOne);
#endif
#ifdef __linux__
  tests.add("storage", "AFileThatIsNotFlushedDoesNotReplaceTheGoodOne",
            testAFileThatIsNotFlushedDoesNotReplaceTheGoodOne);
#endif
}
