// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory tests - history stored as changes, and the upgrade from full snapshots.

#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"
#include "support/TestSupport.h"

#include "core/history/InventoryVersionInternal.h"
#include "core/history/InventoryVersionRows.h"
#include "core/inventory/Inventory.h"
#include "core/storage/InventorySqlite.h"

#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace std;
using namespace inventatory;
using namespace inventatory_test;

namespace {

filesystem::path freshDatabase(const string& name) {
  const auto path = testTempRoot() / ("inventatory-" + name + ".db");
  error_code ignored;
  filesystem::remove(path, ignored);
  return path;
}

int64_t scalar(const filesystem::path& path, const string& sql) {
  SqliteConnection connection;
  assert(openDatabase(path, connection));
  SqliteStatement statement;
  assert(sqliteApi().prepare_v2(connection.db, sql.c_str(), -1, &statement.stmt, nullptr) == SQLITE_OK);
  assert(sqliteApi().step(statement.stmt) == SQLITE_ROW);
  return sqliteApi().column_int64(statement.stmt, 0);
}

void run(const filesystem::path& path, const string& sql) {
  SqliteConnection connection;
  assert(openDatabase(path, connection));
  assert(execSql(connection, sql));
}

InventoryItem part(const string& id, int quantity) {
  InventoryItem item;
  item.id = id;
  item.partName = "Part " + id;
  item.category = "Resistors";
  item.quantity = quantity;
  item.lastUpdated = item.createdAt = 1710000000;
  item.notes = string(500, 'n');  // so a repeated part would show in the file size
  item.rackAssignment = RackAssignmentMode::Unassigned;  // or loading would place it in the rack
  return item;
}

// A saved workspace that commits each change on top of the last, as the app does.
struct Workspace {
  filesystem::path path;
  InventoryStore saved;

  Workspace(const string& name, int parts) : path(freshDatabase(name)) {
    for (int index = 0; index < parts; ++index) saved.items().push_back(part("p" + to_string(index), 10));
    InventatoryRack rack;
    rack.id = "rack-1";
    rack.code = "R1";
    rack.componentType = "Resistors";
    rack.rows = rack.columns = 5;
    saved.racks().push_back(rack);
    ensureInventoryIdentifiers(saved.items());
    assert(saved.save(path));
    assert(ensureInventoryCommitHistory(path, saved));
    assert(saved.load(path));
  }

  InventoryCommit commit(const function<void(InventoryStore&)>& change, const string& checkpoint = {}) {
    auto next = saved;
    change(next);
    InventoryCommitDraft draft;
    draft.checkpoint = !checkpoint.empty();
    draft.message = checkpoint;
    InventoryCommit committed;
    assert(next.saveWithCommit(path, saved, draft, {}, nullptr, &committed));
    assert(!committed.id.empty());
    assert(saved.load(path));
    assert(!inventoryHasChanges(next, saved));
    return committed;
  }
};

InventoryItem& item(InventoryStore& store, const string& id) {
  auto* found = store.findById(id);
  assert(found != nullptr);
  return *found;
}

void placeInRack(InventoryItem& target, const string& slot) {
  target.rackId = slot.empty() ? "" : "rack-1";
  target.rackSlot = slot;
  target.rackAssignment = slot.empty() ? RackAssignmentMode::Unassigned : RackAssignmentMode::Manual;
}

// A history with every kind of change: edits, a new part, a removed part that comes back, rack
// changes and a checkpoint.
Workspace variedHistory(const string& name) {
  Workspace workspace(name, 4);
  workspace.commit([](InventoryStore& store) { item(store, "p1").quantity = 7; });
  workspace.commit([](InventoryStore& store) {
    auto added = part("p9", 3);
    store.items().push_back(added);
    ensureInventoryIdentifiers(store.items());
    placeInRack(item(store, "p0"), "A1");
    placeInRack(item(store, "p1"), "A2");
  });
  InventoryItem removed;
  workspace.commit([&](InventoryStore& store) {
    removed = item(store, "p2");
    store.items().erase(store.items().begin() + (&item(store, "p2") - store.items().data()));
  });
  workspace.commit([](InventoryStore&) {}, "Before assembly");
  workspace.commit([&](InventoryStore& store) {
    store.items().push_back(removed);
    store.racks().front().rows = 8;
  });
  workspace.commit([](InventoryStore& store) { item(store, "p9").quantity = 0; });
  return workspace;
}

// The serialized inventory at every commit, and the details History shows for it.
map<string, HistoryState> everyCommit(const filesystem::path& path) {
  vector<InventoryCommit> commits;
  assert(loadInventoryCommits(path, commits));
  map<string, HistoryState> states;
  for (const auto& commit : commits) {
    InventoryCommitDetail detail;
    assert(loadInventoryCommit(path, commit.id, detail));
    for (const auto& entry : detail.snapshot.items()) states[commit.id].items[entry.id] = serializeItem(entry);
    for (const auto& entry : detail.snapshot.racks()) states[commit.id].racks[entry.id] = serializeRackSnapshot(entry);
  }
  return states;
}

bool sameStates(const map<string, HistoryState>& left, const map<string, HistoryState>& right) {
  if (left.size() != right.size()) return false;
  for (const auto& [id, state] : left) {
    const auto other = right.find(id);
    if (other == right.end() || state.items != other->second.items || state.racks != other->second.racks) return false;
  }
  return true;
}

void testCommitStoresOnlyWhatChanged() {
  Workspace workspace("history-rows", 300);
  const auto rows = [&] { return scalar(workspace.path, "SELECT COUNT(*) FROM inventatory_history_rows"); };
  assert(rows() == 301);  // every part and the rack, once
  const auto sizeBefore = filesystem::file_size(workspace.path);

  for (int edit = 0; edit < 20; ++edit) {
    workspace.commit([&](InventoryStore& store) { item(store, "p" + to_string(edit)).quantity += 1; });
  }
  assert(rows() == 321);
  // A copy of the inventory per commit would add more than 3 MB here.
  assert(filesystem::file_size(workspace.path) - sizeBefore < 100 * 1024);

  // A checkpoint names a moment and stores no part.
  workspace.commit([](InventoryStore&) {}, "Checkpoint");
  assert(rows() == 321);
}

void testHistoryRebuildsEveryCommit() {
  const auto workspace = variedHistory("history-rebuild");
  vector<InventoryCommit> commits;
  assert(loadInventoryCommits(workspace.path, commits));
  assert(commits.size() == 7);
  const auto at = [&](size_t sequence) {
    InventoryCommitDetail detail;
    assert(loadInventoryCommit(workspace.path, commits[commits.size() - sequence].id, detail));
    assert(detail.commit.sequence == sequence);
    assert(detail.hasParent == (sequence > 1));
    return detail;
  };
  assert(at(1).snapshot.items().size() == 4);
  assert(at(1).snapshot.findById("p1")->quantity == 10);
  assert(at(2).snapshot.findById("p1")->quantity == 7);
  assert(at(2).parentSnapshot.findById("p1")->quantity == 10);
  assert(at(3).snapshot.items().size() == 5);
  assert(at(3).snapshot.findById("p0")->rackSlot == "A1");
  assert(at(4).snapshot.findById("p2") == nullptr);
  assert(at(4).parentSnapshot.findById("p2") != nullptr);
  assert(at(5).changes.empty());
  assert(at(5).commit.checkpoint);
  assert(at(6).snapshot.findById("p2") != nullptr);
  assert(at(6).snapshot.racks().front().rows == 8);
  assert(at(6).commit.changedItemCount == 1);
  assert(at(6).commit.changedRackCount == 1);
  assert(!inventoryHasChanges(at(7).snapshot, workspace.saved));
}

void testTwoPartsTradeRackSlots() {
  Workspace workspace("history-slot-trade", 3);
  workspace.commit([](InventoryStore& store) {
    placeInRack(item(store, "p0"), "A1");
    placeInRack(item(store, "p1"), "A2");
  });
  workspace.commit([](InventoryStore& store) {
    placeInRack(item(store, "p0"), "A2");
    placeInRack(item(store, "p1"), "A1");
  });
  assert(item(workspace.saved, "p0").rackSlot == "A2");
  assert(item(workspace.saved, "p1").rackSlot == "A1");
  vector<InventoryCommit> commits;
  assert(loadInventoryCommits(workspace.path, commits));
  assert(commits.size() == 3);
}

void testUpgradeKeepsEveryCommit() {
  const auto workspace = variedHistory("history-upgrade");
  const auto expected = everyCommit(workspace.path);
  storeAsFullSnapshots(workspace.path);
  assert(scalar(workspace.path, "SELECT COUNT(*) FROM inventatory_inventory_commit_items") ==
         4 + 4 + 5 + 4 + 4 + 5 + 5);

  // A backup of the old format passes the check as it is, and the check does not touch it.
  {
    SqliteConnection connection;
    string error;
    assert(openDatabaseReadOnly(workspace.path, connection));
    assert(validateInventoryDatabase(connection, &error));
  }
  assert(scalar(workspace.path, "PRAGMA user_version") == 2);

  InventoryStore opened;
  assert(opened.load(workspace.path));
  assert(!inventoryHasChanges(opened, workspace.saved));
  assert(scalar(workspace.path, "PRAGMA user_version") == kInventoryDatabaseSchemaVersion);
  assert(scalar(workspace.path,
                "SELECT COUNT(*) FROM sqlite_master WHERE name LIKE '%commit_items' OR "
                "name LIKE '%commit_racks'") == 0);
  assert(sameStates(everyCommit(workspace.path), expected));

  // The next change lands on top as usual.
  auto next = opened;
  item(next, "p3").quantity = 99;
  assert(next.saveWithCommit(workspace.path, opened, {}));
  vector<InventoryCommit> commits;
  assert(loadInventoryCommits(workspace.path, commits));
  assert(commits.size() == 8);
}

// Version 3 has no count of pieces on the way. Its history must not look changed because of the new field.
void testAnUpgradeFromVersionThreeAddsNoChanges() {
  const auto workspace = variedHistory("history-upgrade-3");
  const auto expected = everyCommit(workspace.path);
  const auto rows = scalar(workspace.path, "SELECT COUNT(*) FROM inventatory_history_rows");
  {
    SqliteConnection connection;
    assert(openDatabase(workspace.path, connection));
    assert(execSql(connection, "ALTER TABLE inventatory_items DROP COLUMN on_the_way"));
    assert(execSql(connection, "PRAGMA user_version = 3"));
  }
  InventoryStore opened;
  assert(opened.load(workspace.path));
  assert(scalar(workspace.path, "PRAGMA user_version") == kInventoryDatabaseSchemaVersion);
  assert(sameStates(everyCommit(workspace.path), expected));

  auto next = opened;
  item(next, "p3").onTheWay = 20;
  assert(next.saveWithCommit(workspace.path, opened, {}));
  assert(scalar(workspace.path, "SELECT COUNT(*) FROM inventatory_history_rows") == rows + 1);  // only that part
  InventoryStore reloaded;
  assert(reloaded.load(workspace.path));
  assert(item(reloaded, "p3").onTheWay == 20);
}

void testRefusedUpgradeChangesNothing() {
  const auto workspace = variedHistory("history-upgrade-refused");
  storeAsFullSnapshots(workspace.path);
  const auto bytes = [](const filesystem::path& path) {
    ifstream input(path, ios::binary);
    return string(istreambuf_iterator<char>(input), {});
  };
  const char* const damages[] = {
      // A damaged part in the middle of the history, and counts that do not fit a snapshot.
      "UPDATE inventatory_inventory_commit_items SET item_data='damaged' WHERE item_id='p1' AND commit_id="
      "(SELECT commit_id FROM inventatory_inventory_commits WHERE sequence=3)",
      "UPDATE inventatory_inventory_commits SET changed_item_count=5 WHERE sequence=2",
      // Snapshots whose commit is gone. Following the commits would drop them unseen.
      "DELETE FROM inventatory_inventory_commits WHERE sequence=7",
      "DELETE FROM inventatory_inventory_commits",
      // A sound history beside parts the app cannot open.
      "UPDATE inventatory_items SET quantity='many' WHERE id='p0'",
      "UPDATE inventatory_items SET machine_code=(SELECT machine_code FROM inventatory_items WHERE id='p1') "
      "WHERE id='p3'",
  };
  const auto pristine = freshDatabase("history-upgrade-pristine");
  filesystem::copy_file(workspace.path, pristine);
  for (const auto* damage : damages) {
    filesystem::copy_file(pristine, workspace.path, filesystem::copy_options::overwrite_existing);
    run(workspace.path, damage);
    const auto before = bytes(workspace.path);
    InventoryStore opened;
    assert(!opened.load(workspace.path));
    assert(bytes(workspace.path) == before);
  }
}

// An upgrade frees most of an old file. Opening returns that space, also when a first try failed.
void testOpeningReturnsUnusedSpace() {
  const Workspace workspace("history-unused-space", 3);
  run(workspace.path,
      "CREATE TABLE leftover (data BLOB); INSERT INTO leftover VALUES (randomblob(3000000)); "
      "DROP TABLE leftover");
  assert(filesystem::file_size(workspace.path) > 3000000);
  InventoryStore opened;
  {
    SqliteConnection reader;
    assert(openDatabaseReadOnly(workspace.path, reader));
    assert(execSql(reader, "BEGIN; SELECT * FROM inventatory_items"));
    assert(opened.load(workspace.path));  // the space can wait, the inventory cannot
    assert(filesystem::file_size(workspace.path) > 3000000);
  }
  assert(opened.load(workspace.path));
  assert(filesystem::file_size(workspace.path) < 1000000);
  assert(!inventoryHasChanges(opened, workspace.saved));
}

void testDamagedHistoryRowsAreRefused() {
  const auto workspace = variedHistory("history-rows-damaged");
  const auto pristine = freshDatabase("history-rows-damaged-pristine");
  filesystem::copy_file(workspace.path, pristine);
  const char* const damages[] = {
      // A row that belongs to no commit.
      "UPDATE inventatory_history_rows SET sequence=99 WHERE sequence=7",
      // A part removed that was never there, and one of an unknown kind.
      "INSERT INTO inventatory_history_rows VALUES ('item', 'ghost', 3, NULL)",
      "INSERT INTO inventatory_history_rows VALUES ('drawer', 'd1', 3, 'x')",
      // A record under another part's ID.
      "UPDATE inventatory_history_rows SET entity_id='p8' WHERE entity_id='p9'",
      // Two parts in one rack slot, and a slot the rack does not have, both long before today.
      "UPDATE inventatory_history_rows SET entity_data=replace(entity_data, '\"A2\"', '\"A1\"') WHERE sequence=3",
      "UPDATE inventatory_history_rows SET entity_data=replace(entity_data, '\"A2\"', '\"Z9\"') WHERE sequence=3",
      // A rack that shrinks under the parts it holds.
      ("UPDATE inventatory_history_rows SET entity_data=replace(entity_data, char(9)||'8'||char(9), "
       "char(9)||'0'||char(9)) WHERE entity_type='rack' AND sequence=6"),
  };
  for (const auto* damage : damages) {
    filesystem::copy_file(pristine, workspace.path, filesystem::copy_options::overwrite_existing);
    run(workspace.path, damage);
    SqliteConnection connection;
    assert(openDatabaseReadOnly(workspace.path, connection));
    assert(!validateInventoryDatabase(connection));
    InventoryStore opened;
    assert(!opened.load(workspace.path));
  }
}

// Every stored history row and the upgrade depend on this text staying exactly the same. The
// expected text is written with std::quoted(), as every version before this one wrote it.
void testStoredPartTextIsUnchanged() {
  const string awkward = "a \"b\" \\ c\td;e=f|g, \xC5\x82";
  InventoryItem item = part(awkward, -3);
  item.reorderThreshold = 7;
  item.tags = {awkward, "", "plain"};
  item.parameters = {{awkward, awkward}, {"", ""}};
  item.rackAssignment = RackAssignmentMode::Manual;
  item.vendorMetadata = {"TME", awkward, "MPN", "12", {awkward, "x"}, awkward, "text", {{"k", awkward}}, "url", "pl"};
  item.vendorSources = {item.vendorMetadata, {"Mouser", "1", "", "", {}, "", "", {}, "", ""}};

  const auto vendorFields = [](const VendorProductMetadata& vendor) {
    ostringstream out;
    out << quoted(vendor.provider) << '\t' << quoted(vendor.providerProductNumber) << '\t'
        << quoted(vendor.manufacturerPartNumber) << '\t' << quoted(vendor.categoryId) << '\t'
        << quoted(serializeTagsForStorage(vendor.categoryPath)) << '\t' << quoted(vendor.title) << '\t'
        << quoted(vendor.detailedDescription) << '\t' << quoted(serializeParametersForStorage(vendor.parameters))
        << '\t' << quoted(vendor.productUrl) << '\t' << quoted(vendor.locale);
    return out.str();
  };
  ostringstream sources;
  sources << quoted(vendorFields(item.vendorSources[0])) << ' ' << quoted(vendorFields(item.vendorSources[1]));
  ostringstream expected;
  expected << quoted(item.id) << '\t' << quoted(item.partName) << '\t' << quoted(item.manufacturer) << '\t'
           << quoted(item.category) << '\t' << item.quantity << '\t' << item.reorderThreshold << '\t'
           << quoted(item.location) << '\t' << quoted(serializeTagsForStorage(item.tags)) << '\t'
           << quoted(serializeParametersForStorage(item.parameters)) << '\t' << quoted(item.notes) << '\t'
           << quoted(item.digikeyPartNumber) << '\t' << quoted(item.datasheetUrl) << '\t' << quoted(item.productUrl)
           << '\t' << quoted(item.syncStatus) << '\t' << quoted(item.sku) << '\t' << item.lastUpdated << '\t'
           << quoted(item.inventatoryId) << '\t' << item.createdAt << '\t' << quoted(item.machineCode) << '\t'
           << quoted(item.rackId) << '\t' << quoted(item.rackSlot) << '\t' << quoted("manual") << '\t'
           << quoted(item.labelOverride) << '\t' << vendorFields(item.vendorMetadata) << '\t' << quoted(sources.str());
  assert(serializeItem(item) == expected.str());

  InventoryItem restored;
  assert(deserializeItemStrict(serializeItem(item), restored));
  assert(serializeItem(restored) == serializeItem(item));
  assert(sameItemRecord(restored, item));
}

// The quick comparison must give the answer the stored text gives, for every field.
void testSamePartMeansSameStoredText() {
  const vector<function<void(InventoryItem&)>> edits = {
      [](auto& item) { item.id += "x"; },
      [](auto& item) { item.partName += "x"; },
      [](auto& item) { item.manufacturer += "x"; },
      [](auto& item) { item.category += "x"; },
      [](auto& item) { ++item.quantity; },
      [](auto& item) { ++item.reorderThreshold; },
      [](auto& item) { item.location += "x"; },
      [](auto& item) { item.tags.push_back("x"); },
      [](auto& item) { item.parameters.push_back({"a", "b"}); },
      [](auto& item) { item.notes += "x"; },
      [](auto& item) { item.digikeyPartNumber += "x"; },
      [](auto& item) { item.datasheetUrl += "x"; },
      [](auto& item) { item.productUrl += "x"; },
      [](auto& item) { item.syncStatus += "x"; },
      [](auto& item) { item.sku += "x"; },
      [](auto& item) { ++item.lastUpdated; },
      [](auto& item) { item.inventatoryId += "x"; },
      [](auto& item) { ++item.createdAt; },
      [](auto& item) { item.machineCode += "x"; },
      [](auto& item) { item.rackId += "x"; },
      [](auto& item) { item.rackSlot += "x"; },
      [](auto& item) { item.rackAssignment = RackAssignmentMode::Manual; },
      [](auto& item) { item.labelOverride += "x"; },
      [](auto& item) { item.vendorMetadata.locale += "x"; },
      [](auto& item) { item.vendorMetadata.parameters.push_back({"a", "b"}); },
      [](auto& item) { item.vendorSources.push_back({"TME", "1", "", "", {}, "", "", {}, "", ""}); },
  };
  const auto original = part("p", 1);
  assert(sameItemRecord(original, part("p", 1)));
  assert(sameItemFields(original, part("p", 1)));
  for (const auto& edit : edits) {
    auto changed = original;
    edit(changed);
    assert(!sameItemRecord(original, changed));
    assert(!sameItemFields(original, changed));
    assert(serializeItem(original) != serializeItem(changed));
  }
  // Stored alike, so not a change: a single empty tag is written like no tags.
  auto emptyTag = original;
  emptyTag.tags = {""};
  assert(sameItemRecord(original, emptyTag));
  assert(serializeItem(original) == serializeItem(emptyTag));
}

}  // namespace

namespace inventatory_test {

void registerHistoryTests(TestList& tests) {
  tests.add("history", "CommitStoresOnlyWhatChanged", testCommitStoresOnlyWhatChanged);
  tests.add("history", "HistoryRebuildsEveryCommit", testHistoryRebuildsEveryCommit);
  tests.add("history", "TwoPartsTradeRackSlots", testTwoPartsTradeRackSlots);
  tests.add("history", "UpgradeKeepsEveryCommit", testUpgradeKeepsEveryCommit);
  tests.add("history", "AnUpgradeFromVersionThreeAddsNoChanges", testAnUpgradeFromVersionThreeAddsNoChanges);
  tests.add("history", "RefusedUpgradeChangesNothing", testRefusedUpgradeChangesNothing);
  tests.add("history", "OpeningReturnsUnusedSpace", testOpeningReturnsUnusedSpace);
  tests.add("history", "DamagedHistoryRowsAreRefused", testDamagedHistoryRowsAreRefused);
  tests.add("history", "StoredPartTextIsUnchanged", testStoredPartTextIsUnchanged);
  tests.add("history", "SamePartMeansSameStoredText", testSamePartMeansSameStoredText);
}

}  // namespace inventatory_test
