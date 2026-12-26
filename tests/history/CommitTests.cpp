// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Commits, movements, undo and revert.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include "core/bom/BomProjectStore.h"
#include "core/history/InventoryChangeText.h"
#include "core/history/InventoryVersionInternal.h"
#include "core/inventory/Inventory.h"
#include "core/storage/InventorySqlite.h"
#include "ui/shared/UiFocus.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

void testInventoryCommitHistory() {
  const auto path = testTempRoot() / "inventatory-inventory-commit-history-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  InventoryStore baseline;
  InventoryItem item;
  item.id = "vc-item";
  item.partName = "Versioned resistor";
  item.manufacturer = "Acme";
  item.category = "Resistors";
  item.quantity = 10;
  item.lastUpdated = 1710000000;
  item.tags = {"smd", "production"};
  item.parameters = {{"Resistance", "10k"}};
  item.vendorMetadata.provider = "digikey";
  item.vendorMetadata.categoryPath = {"Resistors", "Chip Resistor"};
  baseline.items().push_back(item);

  InventoryItem removed;
  removed.id = "vc-removed";
  removed.partName = "Removed part";
  removed.quantity = 2;
  removed.lastUpdated = 1710000000;
  baseline.items().push_back(removed);

  InventatoryRack rack;
  rack.id = "vc-rack";
  rack.code = "R1";
  rack.componentType = "Resistors";
  rack.rows = 4;
  rack.columns = 6;
  baseline.racks().push_back(rack);

  ensureInventoryIdentifiers(baseline.items());
  reconcileRackAssignments(baseline);
  assert(baseline.save(path));
  assert(ensureInventoryCommitHistory(path, baseline));
  vector<InventoryCommit> commits;
  assert(loadInventoryCommits(path, commits));
  assert(commits.size() == 1);
  assert(commits.front().sequence == 1);
  assert(commits.front().parentId.empty());
  assert(commits.front().message == "Initial inventory");

  // Snapshots must reject trailing records rather than silently drop metadata.
  {
    const auto serialized = serializeItem(item);
    InventoryItem restored;
    assert(deserializeItemStrict(serialized, restored));
    assert(restored.parameters.size() == item.parameters.size());
    assert(restored.parameters[0].name == item.parameters[0].name);
    assert(restored.parameters[0].value == item.parameters[0].value);
    assert(restored.vendorMetadata.categoryPath == item.vendorMetadata.categoryPath);
    assert(!deserializeItemStrict(serialized + " trailing", restored));
    auto legacySerialized = serialized;
    size_t prefix = 0;
    while ((prefix = legacySerialized.find("v1:", prefix)) != string::npos) {
      legacySerialized.replace(prefix, 3, "v2:");
      prefix += 3;
    }
    assert(deserializeItemStrict(legacySerialized, restored));
    assert(restored.parameters.size() == item.parameters.size());
    assert(restored.parameters[0].name == item.parameters[0].name);
    assert(restored.parameters[0].value == item.parameters[0].value);
  }

  InventoryCommitDraft noOpDraft;
  noOpDraft.source = "manual";
  noOpDraft.message = "Should not be written";
  InventoryCommit noOpCommit;
  assert(baseline.saveWithCommit(path, baseline, noOpDraft, {}, nullptr, &noOpCommit));
  assert(noOpCommit.id.empty());
  assert(loadInventoryCommits(path, commits));
  assert(commits.size() == 1);

  InventoryStore changed = baseline;
  changed.items().front().quantity = 14;
  changed.items().front().notes = "Placed on the production line";
  changed.items().front().tags.push_back("priority");
  changed.items().front().parameters.push_back({"Tolerance", "1%"});
  changed.items().front().vendorMetadata.categoryPath.push_back("Precision");
  changed.items().front().rackId = rack.id;
  changed.items().front().rackSlot = "A1";
  changed.items().front().rackAssignment = RackAssignmentMode::Manual;
  changed.items().erase(changed.items().begin() + 1);
  InventoryItem added;
  added.id = "vc-added";
  added.partName = "Added capacitor";
  added.quantity = 6;
  added.lastUpdated = 1710000000;
  changed.items().push_back(added);
  ensureInventoryIdentifiers(changed.items());
  reconcileRackAssignments(changed);
  changed.racks().front().componentType = "Precision resistors";
  changed.racks().front().rows = 5;

  const auto changes = inventoryCommitDiff(baseline, changed);
  assert(!changes.empty());
  assert(any_of(changes.begin(), changes.end(), [](const InventoryFieldChange& change) {
    return change.entityType == "item" && change.entityId == "vc-item" && change.field == "quantity" &&
           change.before == "10" && change.after == "14";
  }));
  assert(any_of(changes.begin(), changes.end(), [](const InventoryFieldChange& change) {
    return change.entityType == "item" && change.entityId == "vc-item" && change.field == "tags";
  }));
  assert(any_of(changes.begin(), changes.end(), [](const InventoryFieldChange& change) {
    return change.entityType == "item" && change.entityId == "vc-removed" && change.field == "record";
  }));
  assert(any_of(changes.begin(), changes.end(), [](const InventoryFieldChange& change) {
    return change.entityType == "rack" && change.entityId == "vc-rack" && change.field == "rows";
  }));

  InventoryCommitDraft changeDraft;
  changeDraft.source = "import";
  changeDraft.reference = "order-42";
  InventoryCommit changedCommit;
  assert(changed.saveWithCommit(path, baseline, changeDraft, {}, nullptr, &changedCommit));
  assert(changedCommit.sequence == 2);
  assert(changedCommit.parentId == commits.front().id);
  assert(changedCommit.changedItemCount == 3);
  assert(changedCommit.changedRackCount == 1);
  assert(changedCommit.message.find("Imported inventory [order-42]") != string::npos);
  assert(changedCommit.message.find("3 parts, 1 rack") != string::npos);

  InventoryCommitDetail detail;
  assert(loadInventoryCommit(path, changedCommit.id, detail));
  assert(detail.hasParent);
  assert(inventoryCommitDiff(detail.snapshot, changed).empty());
  assert(inventoryCommitDiff(detail.parentSnapshot, baseline).empty());

  InventoryStore reversed;
  string conflict;
  assert(prepareInventoryCommitReverse(detail, changed, reversed, conflict));
  assert(inventoryCommitDiff(reversed, baseline).empty());

  InventoryStore conflicting = changed;
  conflicting.items().front().notes = "Changed later";
  InventoryStore untouched;
  assert(!prepareInventoryCommitReverse(detail, conflicting, untouched, conflict));
  assert(conflict == "Part Versioned resistor changed after the selected commit");
  assert(inventoryCommitDiff(conflicting, changed).size() == 1);

  InventoryCommitDraft correctiveDraft;
  correctiveDraft.source = "revert";
  correctiveDraft.corrective = true;
  correctiveDraft.revertedCommitId = changedCommit.id;
  correctiveDraft.message = "Reversed changes from commit #2";
  InventoryCommit reverseCommit;
  assert(reversed.saveWithCommit(path, changed, correctiveDraft, {}, nullptr, &reverseCommit));
  assert(reverseCommit.corrective);
  assert(reverseCommit.revertedCommitId == changedCommit.id);
  assert(reverseCommit.sequence == 3);

  InventoryStore later = baseline;
  later.items().front().location = "Production shelf";
  InventoryCommitDraft laterDraft;
  laterDraft.source = "manual";
  laterDraft.message = "Updated location";
  assert(later.saveWithCommit(path, baseline, laterDraft));
  InventoryCommitDetail selectedDetail;
  assert(loadInventoryCommit(path, changedCommit.id, selectedDetail));
  InventoryCommitDraft restoreDraft;
  restoreDraft.source = "revert";
  restoreDraft.corrective = true;
  restoreDraft.revertedCommitId = changedCommit.id;
  restoreDraft.message = "Restored snapshot from commit #2";
  InventoryCommit restoreCommit;
  assert(selectedDetail.snapshot.saveWithCommit(path, later, restoreDraft, {}, nullptr, &restoreCommit));
  InventoryStore restored;
  assert(restored.load(path));
  assert(inventoryCommitDiff(restored, selectedDetail.snapshot).empty());

  InventoryCommitDraft checkpointDraft;
  checkpointDraft.source = "checkpoint";
  checkpointDraft.checkpoint = true;
  checkpointDraft.message = "Before assembly";
  InventoryCommit checkpoint;
  assert(restored.saveWithCommit(path, restored, checkpointDraft, {}, nullptr, &checkpoint));
  assert(checkpoint.checkpoint);
  assert(checkpoint.changedItemCount == 0);
  assert(checkpoint.changedRackCount == 0);
  assert(loadInventoryCommits(path, commits));
  assert(commits.size() == 6);
  assert(commits.front().sequence == 6);
  assert(commits.front().checkpoint);
  assert(commits.back().sequence == 1);

  filesystem::remove(path, cleanupError);
  assert(!cleanupError);
}

// Commits are checked as the history streams. Everything a full pass rejects must still fail,
// and an untouched history must still load.
void testInventoryHistoryValidation() {
  const auto path = testTempRoot() / "inventatory-history-validation-test.db";
  const auto pristine = testTempRoot() / "inventatory-history-validation-pristine.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  filesystem::remove(pristine, cleanupError);

  InventoryStore store;
  for (int index = 0; index < 3; ++index) {
    InventoryItem item;
    item.id = "hv-item-" + to_string(index);
    item.partName = "History part " + to_string(index);
    item.category = "Resistors";
    item.quantity = 10 + index;
    item.lastUpdated = 1710000000;
    store.items().push_back(item);
  }
  ensureInventoryIdentifiers(store.items());
  assert(store.save(path));
  assert(ensureInventoryCommitHistory(path, store));

  vector<string> commitIds;
  const auto commitChange = [&](int itemIndex, int quantity, bool corrective) {
    InventoryStore next = store;
    next.items()[static_cast<size_t>(itemIndex)].quantity = quantity;
    InventoryCommitDraft draft;
    draft.source = corrective ? "revert" : "manual";
    draft.message = "Change " + to_string(quantity);
    if (corrective) {
      draft.corrective = true;
      draft.revertedCommitId = commitIds.front();
    }
    InventoryCommit committed;
    assert(next.saveWithCommit(path, store, draft, {}, nullptr, &committed));
    assert(!committed.id.empty());
    commitIds.push_back(committed.id);
    store = next;
  };
  {
    vector<InventoryCommit> initial;
    assert(loadInventoryCommits(path, initial));
    assert(initial.size() == 1);
    commitIds.push_back(initial.front().id);
  }
  commitChange(0, 20, false);
  commitChange(1, 30, false);
  commitChange(2, 40, true);
  commitChange(0, 50, false);
  assert(commitIds.size() == 5);

  vector<InventoryCommit> commits;
  assert(loadInventoryCommits(path, commits));
  assert(commits.size() == 5);
  vector<InventoryCommit> unchecked;
  assert(loadInventoryCommits(path, unchecked, false));
  assert(unchecked.size() == 5);
  assert(unchecked.front().id == commits.front().id);
  assert(unchecked.back().id == commits.back().id);
  InventoryStore reloaded;
  assert(reloaded.load(path));
  filesystem::copy_file(path, pristine, filesystem::copy_options::overwrite_existing);

  const auto tampered = [&](const string& sql, bool expectedValid) {
    filesystem::copy_file(pristine, path, filesystem::copy_options::overwrite_existing);
    {
      SqliteConnection connection;
      assert(openDatabase(path, connection));
      if (!sql.empty()) assert(execSql(connection, sql));
    }
    vector<InventoryCommit> loaded;
    const bool valid = loadInventoryCommits(path, loaded);
    InventoryStore workspace;
    assert(valid == expectedValid);
    assert(workspace.load(path) == expectedValid);
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    assert(validateInventoryDatabase(connection, nullptr) == expectedValid);
    return loaded;
  };
  const auto commitIdAt = [&](size_t index) { return "'" + commitIds[index] + "'"; };

  tampered("", true);
  // Change counts that do not match the snapshots.
  tampered("UPDATE inventatory_inventory_commits SET changed_item_count = changed_item_count + 1 WHERE commit_id=" +
               commitIdAt(2),
           false);
  // A gap in the sequence, and a parent that is not the previous commit.
  tampered("UPDATE inventatory_inventory_commits SET sequence = 9 WHERE commit_id=" + commitIdAt(4), false);
  tampered("UPDATE inventatory_inventory_commits SET parent_id=" + commitIdAt(0) + " WHERE commit_id=" + commitIdAt(3),
           false);
  // The first commit must not claim a parent or changes.
  tampered("UPDATE inventatory_inventory_commits SET changed_item_count = 1 WHERE commit_id=" + commitIdAt(0), false);
  // A snapshot that lost a row no longer matches its recorded counts.
  tampered("DELETE FROM inventatory_history_rows WHERE sequence=3 AND entity_id='hv-item-1'", false);
  // An orphaned snapshot row.
  tampered("INSERT INTO inventatory_history_rows SELECT entity_type, entity_id, 6, entity_data "
           "FROM inventatory_history_rows WHERE sequence=1",
           false);
  // Corrective flags must agree with the reverted commit, which must exist.
  tampered("UPDATE inventatory_inventory_commits SET reverted_commit_id='missing-commit' WHERE commit_id=" +
               commitIdAt(3),
           false);
  tampered("UPDATE inventatory_inventory_commits SET corrective=0 WHERE commit_id=" + commitIdAt(3), false);
  tampered("UPDATE inventatory_inventory_commits SET reverted_commit_id=" + commitIdAt(0) + " WHERE commit_id=" +
               commitIdAt(2),
           false);
  // Counts that claim a commit changed nothing although its snapshot differs from its parent.
  tampered("UPDATE inventatory_inventory_commits SET changed_item_count = 0 WHERE commit_id=" + commitIdAt(1), false);

  // A planted trigger or view would run hidden SQL on later changes, so the file is refused.
  for (const string planted : {"CREATE TRIGGER planted AFTER UPDATE ON inventatory_items BEGIN "
                               "DELETE FROM inventatory_racks; END",
                               "CREATE VIEW planted AS SELECT id FROM inventatory_items"}) {
    filesystem::copy_file(pristine, path, filesystem::copy_options::overwrite_existing);
    {
      SqliteConnection connection;
      assert(openDatabase(path, connection));
      assert(execSql(connection, planted));
    }
    InventoryStore workspace;
    assert(!workspace.load(path));
    SqliteConnection connection;
    assert(openDatabaseReadOnly(path, connection));
    string error;
    assert(!validateInventoryDatabase(connection, &error));
    assert(error.find("triggers or views") != string::npos);
  }

  // Skipping the full pass trusts older commits but still reads the commit list.
  {
    filesystem::copy_file(pristine, path, filesystem::copy_options::overwrite_existing);
    {
      SqliteConnection connection;
      assert(openDatabase(path, connection));
      assert(execSql(connection, "UPDATE inventatory_inventory_commits SET changed_item_count = 7 WHERE commit_id=" +
                                     commitIdAt(1)));
    }
    vector<InventoryCommit> loaded;
    assert(!loadInventoryCommits(path, loaded));
    assert(loadInventoryCommits(path, loaded, false));
    assert(loaded.size() == 5);
    // The newest commit is still checked on its own.
    InventoryCommitDetail newest;
    assert(loadInventoryCommit(path, loaded.front().id, newest));
  }

  filesystem::remove(path, cleanupError);
  filesystem::remove(pristine, cleanupError);
}

// Neither a reversal nor the commit writer may store a snapshot that validation would reject;
// that would make the whole database unloadable.
void testLatestUndoableInventoryCommit() {
  // Newest first, as the history lists them. Commit 1 is the initial inventory with no parent.
  const auto commit = [](const string& id, const string& parent, uint64_t sequence, const string& reverted = {},
                         size_t changed = 1) {
    InventoryCommit result;
    result.id = id;
    result.parentId = parent;
    result.sequence = sequence;
    result.revertedCommitId = reverted;
    result.corrective = !reverted.empty();
    result.source = reverted.empty() ? "manual" : "undo";
    result.changedItemCount = changed;
    return result;
  };
  const auto initial = commit("c1", "", 1, {}, 0);

  // A build (c2), a move (c3), and an undo of the move (c4). The next undo must reverse the build,
  // not c4, which would put the move back.
  const vector<InventoryCommit> afterFirstUndo = {commit("c4", "c3", 4, "c3"), commit("c3", "c2", 3),
                                                  commit("c2", "c1", 2, {}, 4), initial};
  const auto* target = latestUndoableInventoryCommit(afterFirstUndo);
  assert(target != nullptr);
  assert(target->id == "c2");

  // Undoing the build too leaves nothing: the initial inventory has no parent to restore.
  const vector<InventoryCommit> afterSecondUndo = {commit("c5", "c4", 5, "c2"), commit("c4", "c3", 4, "c3"),
                                                   commit("c3", "c2", 3), commit("c2", "c1", 2, {}, 4), initial};
  assert(latestUndoableInventoryCommit(afterSecondUndo) == nullptr);

  // A change made after an undo is undone next; the undone history stays skipped.
  const vector<InventoryCommit> newChange = {commit("c6", "c5", 6), commit("c5", "c4", 5, "c2"),
                                             commit("c4", "c3", 4, "c3"), commit("c3", "c2", 3),
                                             commit("c2", "c1", 2, {}, 4), initial};
  target = latestUndoableInventoryCommit(newChange);
  assert(target != nullptr);
  assert(target->id == "c6");

  // A commit that changed nothing is not an undo target, and an empty history has nothing to undo.
  const vector<InventoryCommit> noChanges = {commit("c2", "c1", 2, {}, 0), initial};
  assert(latestUndoableInventoryCommit(noChanges) == nullptr);
  assert(latestUndoableInventoryCommit({}) == nullptr);
}

void testInventoryCommitSnapshotsStayValid() {
  const auto path = testTempRoot() / "inventatory-commit-snapshot-validity-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  InventoryStore store;
  InventatoryRack rack;
  rack.id = "sv-rack";
  rack.code = "R5";
  rack.componentType = "Resistors";
  rack.rows = 2;
  rack.columns = 2;
  store.racks().push_back(rack);
  InventoryItem part;
  part.id = "sv-item-a";
  part.partName = "Racked resistor";
  part.category = "Resistors";
  part.quantity = 3;
  part.lastUpdated = 1710000000;
  part.rackId = rack.id;
  part.rackSlot = "A1";
  part.rackAssignment = RackAssignmentMode::Manual;
  store.items().push_back(part);
  ensureInventoryIdentifiers(store.items());
  assert(store.save(path));
  assert(ensureInventoryCommitHistory(path, store));

  const auto commit = [&](const InventoryStore& next, const string& message) {
    InventoryCommitDraft draft;
    draft.source = "manual";
    draft.message = message;
    InventoryCommit committed;
    assert(next.saveWithCommit(path, store, draft, {}, nullptr, &committed));
    assert(!committed.id.empty());
    store = next;
    return committed;
  };

  // C1 deletes the part, C2 deletes the now empty rack.
  InventoryStore withoutPart = store;
  withoutPart.items().clear();
  const auto deletePart = commit(withoutPart, "Delete part");
  InventoryStore withoutRack = store;
  withoutRack.racks().clear();
  commit(withoutRack, "Delete rack");

  InventoryCommitDetail detail;
  assert(loadInventoryCommit(path, deletePart.id, detail));
  InventoryStore reversed;
  string conflict;
  // Restoring the part would point it at a rack that no longer exists.
  assert(!prepareInventoryCommitReverse(detail, store, reversed, conflict));
  assert(conflict == "Later changes conflict with this commit; Inventory commit snapshot has an invalid rack assignment");

  // Re-adding the rack leaves the slot free again, so the reversal is valid.
  InventoryStore withRack = store;
  withRack.racks().push_back(rack);
  commit(withRack, "Re-add rack");
  assert(prepareInventoryCommitReverse(detail, store, reversed, conflict));
  assert(validateSnapshotSemantics(reversed, nullptr));

  // A different part taking the slot in the meantime blocks the reversal.
  InventoryStore occupied = store;
  InventoryItem other = part;
  other.id = "sv-item-b";
  other.partName = "Other resistor";
  other.inventatoryId.clear();
  other.machineCode.clear();
  occupied.items().push_back(other);
  ensureInventoryIdentifiers(occupied.items());
  commit(occupied, "Other part takes the slot");
  conflict.clear();
  assert(!prepareInventoryCommitReverse(detail, store, reversed, conflict));
  assert(conflict == "Later changes conflict with this commit; Inventory commit snapshot has duplicate or invalid identifiers");

  // The commit writer refuses an invalid snapshot and leaves the database usable.
  vector<InventoryCommit> before;
  assert(loadInventoryCommits(path, before));
  InventoryStore dangling = store;
  dangling.items().front().rackId = "missing-rack";
  InventoryCommitDraft draft;
  draft.source = "manual";
  draft.message = "Dangling rack";
  InventoryCommit refused;
  assert(!dangling.saveWithCommit(path, store, draft, {}, nullptr, &refused));
  assert(refused.id.empty());
  vector<InventoryCommit> after;
  assert(loadInventoryCommits(path, after));
  assert(after.size() == before.size());
  InventoryStore reloaded;
  assert(reloaded.load(path));
  assert(inventoryCommitDiff(reloaded, store).empty());

  filesystem::remove(path, cleanupError);
}

// Values that render alike once joined for display must still count as different edits.
void testInventoryCommitDiffSeparatesAmbiguousValues() {
  InventoryStore before;
  InventoryItem item;
  item.id = "ambiguous-item";
  item.partName = "Ambiguous";
  item.tags = {"a,b"};
  item.parameters = {{"a", "b=c"}};
  item.vendorMetadata.categoryPath = {"x;y"};
  before.items().push_back(item);

  InventoryStore after = before;
  after.items().front().tags = {"a", "b"};
  auto changes = inventoryCommitDiff(before, after);
  assert(changes.size() == 1);
  assert(changes.front().field == "tags");

  after = before;
  after.items().front().parameters = {{"a=b", "c"}};
  changes = inventoryCommitDiff(before, after);
  assert(changes.size() == 1);
  assert(changes.front().field == "parameters");

  after = before;
  after.items().front().vendorMetadata.categoryPath = {"x", "y"};
  changes = inventoryCommitDiff(before, after);
  assert(changes.size() == 1);
  assert(changes.front().field == "vendor category path");

  // Identical values, and ordinary values, are unchanged and render as before.
  const auto identical = before;
  assert(inventoryCommitDiff(before, identical).empty());
  after = before;
  after.items().front().tags = {"smd", "production"};
  after.items().front().parameters = {{"Resistance", "10k"}};
  changes = inventoryCommitDiff(before, after);
  const auto tagChange = find_if(changes.begin(), changes.end(),
                                 [](const InventoryFieldChange& change) { return change.field == "tags"; });
  assert(tagChange != changes.end());
  assert(tagChange->after == "smd,production");
  const auto parameterChange = find_if(changes.begin(), changes.end(), [](const InventoryFieldChange& change) {
    return change.field == "parameters";
  });
  assert(parameterChange != changes.end());
  assert(parameterChange->after == "Resistance=10k");
}

void testDefaultInventoryCommitMessage() {
  const string dot = " \xC2\xB7 ";  // the middle dot the history list shows
  const pair<const char*, const char*> sources[] = {
      {"import", "Imported inventory"},         {"stocktake", "Completed stocktake"},
      {"bom_build", "Built project inventory"}, {"scanner", "Recorded scanner event"},
      {"digikey", "Applied DigiKey enrichment"}, {"tme", "Applied TME enrichment"},
      {"mouser", "Applied Mouser enrichment"},   {"undo", "Undid inventory commit"},
      {"revert", "Corrected inventory history"}, {"checkpoint", "Inventory checkpoint"},
      {"manual", "Updated inventory"},           {"", "Updated inventory"},
      {"something-new", "Updated inventory"}};
  for (const auto& [source, operation] : sources) {
    assert(defaultInventoryCommitMessage(source, "", 2, 3) == string(operation) + dot + "2 parts, 3 racks");
  }
  assert(defaultInventoryCommitMessage("scanner", "r1-7", 1, 0) == "Recorded scanner event [r1-7]" + dot + "1 part, 0 racks");
  assert(defaultInventoryCommitMessage("import", "bom.csv", 0, 1) == "Imported inventory [bom.csv]" + dot + "0 parts, 1 rack");
  assert(defaultInventoryCommitMessage("checkpoint", "", 0, 0) == "Inventory checkpoint" + dot + "0 parts, 0 racks");

  // A save without a message gets this text, with counts against the caller's baseline. The stored
  // counts come from the stored parent (InventoryVersion.cpp) and win if the two differ.
  const auto path = testTempRoot() / "inventatory-default-commit-message.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  InventoryStore first;
  first.items().push_back(mergeTestItem("message-a", "Part A", 1));
  ensureInventoryIdentifiers(first.items());
  assert(first.save(path));
  assert(ensureInventoryCommitHistory(path, first));
  auto second = first;
  second.items()[0].quantity = 2;
  InventoryCommitDraft draft;
  draft.source = "stocktake";
  draft.reference = "count-1";
  InventoryCommit committed;
  assert(second.saveWithCommit(path, first, draft, {}, nullptr, &committed));
  assert(committed.message == "Completed stocktake [count-1]" + dot + "1 part, 0 racks");
  assert(committed.changedItemCount == 1);
  assert(committed.changedRackCount == 0);
  filesystem::remove(path, cleanupError);
}

// The history has one line for each change, and that line has to say which part and what happened to it.
void testCommitTextNamesTheChange() {
  auto resistor = mergeTestItem("res", "10k 0603", 120);
  auto led = mergeTestItem("led", "Red LED", 5);
  InventoryStore before;
  before.items() = {resistor, led};
  const auto text = [&](const vector<InventoryItem>& items, const string& source = "manual", const string& reference = "") {
    InventoryStore after;
    after.items() = items;
    return inventoryCommitText(source, reference, inventoryCommitDiff(before, after));
  };
  auto fewer = resistor;
  fewer.quantity = 117;
  fewer.lastUpdated += 60;
  assert(text({fewer, led}) == "10k 0603 from 120 to 117");
  assert(text({fewer, led}, "stocktake", "id") == "10k 0603 from 120 to 117");
  assert(text({fewer, led}, "scanner", "id") == "10k 0603 from 120 to 117");
  assert(text({led}) == "Deleted 10k 0603");
  assert(text({resistor, led, mergeTestItem("new", "Fuse", 1)}, "import", "order.csv #0123456789abcdef") ==
         "Added Fuse, order.csv");
  auto moved = resistor;
  moved.location = "Drawer 4";
  assert(text({moved, led}) == "Moved 10k 0603");
  auto edited = resistor;
  edited.notes = "bent legs";
  assert(text({edited, led}) == "Changed 10k 0603");
  edited.quantity = 1;
  assert(text({edited, led}) == "Changed 10k 0603");
  auto fewerLeds = led;
  fewerLeds.quantity = 4;
  assert(text({fewer, fewerLeds}) == "Changed the count of 2 parts");
  assert(text({fewer}) == "Changed 2 parts");
  assert(text({}) == "Deleted 2 parts");
  assert(text({resistor, led}).empty());

  InventoryStore withBox = before;
  withBox.racks().push_back({});
  withBox.racks().back().id = "box";
  withBox.racks().back().code = "Blue box";
  assert(inventoryChangeText(inventoryCommitDiff(before, withBox)) == "New storage Blue box");
  assert(inventoryChangeText(inventoryCommitDiff(withBox, before)) == "Deleted storage Blue box");
}

void testEarlierImportOfTheSameOrder() {
  const auto order = importReference("order.csv", "0123456789abcdef");
  assert(importFileName(order) == "order.csv");
  assert(importFileName("list #1.csv") == "list #1.csv");
  assert(importFileName("list #0123456789abcdef.csv") == "list #0123456789abcdef.csv");
  assert(importReference("order.csv", "") == "order.csv");

  const auto commit = [](uint64_t sequence, const string& source, const string& reference, const string& reverted = "",
                         const string& message = "") {
    InventoryCommit made;
    made.id = "c" + to_string(sequence);
    made.sequence = sequence;
    made.source = source;
    made.reference = reference;
    made.revertedCommitId = reverted;
    made.message = message;
    return made;
  };
  const auto other = importReference("order.csv", "ffffffffffffffff");
  const auto renamed = importReference("order (1).csv", "0123456789abcdef");
  // Newest first, as the history lists them.
  assert(earlierImports({}, order).empty());
  assert(earlierImports({commit(2, "import", order)}, order).front()->id == "c2");
  assert(earlierImports({commit(2, "import", order)}, renamed).front()->id == "c2");
  assert(earlierImports({commit(2, "import", other)}, order).empty());  // the same name, another order
  assert(earlierImports({commit(2, "manual", order)}, order).empty());
  // An older version kept the name only.
  assert(earlierImports({commit(2, "import", "order.csv")}, order).front()->id == "c2");
  assert(earlierImports({commit(2, "import", "order.csv")}, renamed).empty());
  // Undone, or from after the snapshot that was restored.
  assert(earlierImports({commit(3, "undo", "", "c2"), commit(2, "import", order)}, order).empty());
  assert(earlierImports({commit(3, "revert", "", "c2", "Reversed changes from commit #2"), commit(2, "import", order)},
                       order).empty());
  const vector<InventoryCommit> restored = {commit(4, "revert", "", "c2", "Restored snapshot from commit #2"),
                                            commit(3, "import", order), commit(2, "import", other)};
  assert(earlierImports(restored, order).empty());
  assert(earlierImports(restored, other).front()->id == "c2");
  // The import was undone, and the restore goes back to before that.
  assert(earlierImports({commit(4, "revert", "", "c2", "Restored snapshot from commit #2"), commit(3, "undo", "", "c2"),
                        commit(2, "import", order)}, order).front()->id == "c2");
  // The undo of the restore brings the import back.
  auto undoneRestore = restored;
  undoneRestore.insert(undoneRestore.begin(), commit(5, "undo", "", "c4"));
  assert(earlierImports(undoneRestore, order).front()->id == "c3");
}

void testMovementDiffBetweenStores() {
  InventoryStore before;
  InventoryItem existing;
  existing.id = "movement-existing";
  existing.partName = "Existing movement item";
  existing.quantity = 5;
  before.items().push_back(existing);
  InventoryItem removed;
  removed.id = "movement-removed";
  removed.partName = "Removed movement item";
  removed.quantity = 4;
  before.items().push_back(removed);

  InventoryStore after = before;
  after.items().front().partName = "Renamed movement item";
  after.items().front().quantity = 8;
  after.items().erase(after.items().begin() + 1);
  InventoryItem added;
  added.id = "movement-added";
  added.partName = "Added movement item";
  added.quantity = 2;
  after.items().push_back(added);

  const auto movements = inventoryMovementDiff(before, after, "import", "order-42", 1710000200);
  assert(movements.size() == 3);
  const auto findMovement = [&](const string& id) -> const InventoryMovement* {
    for (const auto& movement : movements) {
      if (movement.itemId == id) return &movement;
    }
    return nullptr;
  };
  const auto* changed = findMovement("movement-existing");
  assert(changed != nullptr);
  assert(changed->itemName == "Renamed movement item");
  assert(changed->quantityBefore == 5);
  assert(changed->delta == 3);
  assert(changed->quantityAfter == 8);
  assert(changed->source == "import");
  assert(changed->reference == "order-42");
  const auto* addedMovement = findMovement("movement-added");
  assert(addedMovement != nullptr);
  assert(addedMovement->quantityBefore == 0);
  assert(addedMovement->delta == 2);
  assert(addedMovement->quantityAfter == 2);
  const auto* removedMovement = findMovement("movement-removed");
  assert(removedMovement != nullptr);
  assert(removedMovement->quantityBefore == 4);
  assert(removedMovement->delta == -4);
  assert(removedMovement->quantityAfter == 0);

  InventoryStore metadataOnly = after;
  metadataOnly.items().front().notes = "metadata changed";
  assert(inventoryMovementDiff(after, metadataOnly, "manual").empty());

  const auto databasePath = testTempRoot() / "inventatory-stock-movements-test.db";
  error_code cleanupError;
  filesystem::remove(databasePath, cleanupError);
  assert(before.save(databasePath));
  assert(after.saveWithCommit(databasePath, before, {}, movements));
  const auto loadedMovements = loadInventoryMovements(databasePath, 10);
  assert(loadedMovements.size() == 3);
  assert(loadedMovements.front().occurredAt == 1710000200);
  assert(loadInventoryMovements(databasePath, 2).size() == 2);
  filesystem::remove(databasePath, cleanupError);
}

// Each invalid snapshot is refused with its own message, so a corrupt commit is reported precisely.
void testSnapshotSemanticsRejectInvalidSnapshots() {
  const auto makeStore = [] {
    InventoryStore store;
    InventatoryRack rack;
    rack.id = "sem-rack";
    rack.code = "R7";
    rack.componentType = "Resistors";
    rack.rows = 2;
    rack.columns = 2;
    rack.createdAt = 1710000000;
    store.racks().push_back(rack);
    for (const char* id : {"sem-a", "sem-b"}) {
      InventoryItem item;
      item.id = id;
      item.partName = string("Part ") + id;
      item.category = "Resistors";
      item.quantity = 1;
      item.lastUpdated = 1710000000;
      store.items().push_back(item);
    }
    store.items()[0].rackId = "sem-rack";
    store.items()[0].rackSlot = "A1";
    ensureInventoryIdentifiers(store.items());
    return store;
  };
  const auto rejected = [](const InventoryStore& store, const string& expectedMessage) {
    string error;
    assert(!validateSnapshotSemantics(store, &error));
    assert(error.find(expectedMessage) != string::npos);
    assert(!validateSnapshotSemantics(store, nullptr));  // A null error sink is allowed.
  };

  string error;
  const auto valid = makeStore();
  assert(validateSnapshotSemantics(valid, &error));
  assert(error.empty());

  auto duplicateIds = makeStore();
  duplicateIds.items()[1].inventatoryId = duplicateIds.items()[0].inventatoryId;
  rejected(duplicateIds, "duplicate or invalid identifiers");

  auto badRackTime = makeStore();
  badRackTime.racks()[0].createdAt = -1;
  rejected(badRackTime, "invalid rack timestamp");

  auto badItemTime = makeStore();
  badItemTime.items()[1].lastUpdated = -1;
  rejected(badItemTime, "invalid item timestamp");
  auto badCreatedTime = makeStore();
  badCreatedTime.items()[1].createdAt = -1;
  rejected(badCreatedTime, "invalid item timestamp");

  auto rackWithoutSlot = makeStore();
  rackWithoutSlot.items()[0].rackSlot.clear();
  rejected(rackWithoutSlot, "partial rack assignment");
  auto slotWithoutRack = makeStore();
  slotWithoutRack.items()[1].rackSlot = "B2";
  rejected(slotWithoutRack, "partial rack assignment");

  auto missingRack = makeStore();
  missingRack.items()[0].rackId = "deleted-rack";
  rejected(missingRack, "invalid rack assignment");
  // The rack is 2 by 2, so only A1..B2 exist; a slot is a letter then a number.
  for (const char* slot : {"C1", "A3", "A0", "1A", "A", "AA", "A-1", "B99999999999999999999999"}) {
    auto outOfRange = makeStore();
    outOfRange.items()[0].rackSlot = slot;
    rejected(outOfRange, "invalid rack assignment");
  }

  auto sameSlotTwice = makeStore();
  sameSlotTwice.items()[1].rackId = "sem-rack";
  sameSlotTwice.items()[1].rackSlot = "A1";
  rejected(sameSlotTwice, "occupied rack slot twice");
  // Case and surrounding blanks do not make a different slot.
  sameSlotTwice.items()[1].rackSlot = " a1 ";
  rejected(sameSlotTwice, "occupied rack slot twice");
  // A different free slot, spelled loosely, is fine.
  sameSlotTwice.items()[1].rackSlot = " b2 ";
  assert(validateSnapshotSemantics(sameSlotTwice, &error));
}

// Each save replaces the history table; loading returns points oldest first, field for field.
void testInventoryHistoryPersistenceRoundTrip() {
  const auto database = testTempRoot() / "inventatory-history-persistence.db";
  error_code cleanupError;
  filesystem::remove(database, cleanupError);

  const auto samePoint = [](const InventoryHistoryPoint& left, const InventoryHistoryPoint& right) {
    return left.timestamp == right.timestamp && left.itemCount == right.itemCount &&
           left.totalUnits == right.totalUnits && left.lowStockCount == right.lowStockCount &&
           left.outOfStockCount == right.outOfStockCount && left.dataErrorCount == right.dataErrorCount;
  };

  vector<InventoryHistoryPoint> written;
  for (size_t index = 0; index < 3; ++index) {
    InventoryHistoryPoint point;
    point.timestamp = static_cast<time_t>(1710000000ULL + 3600ULL * index);
    point.itemCount = 10 + index;
    point.totalUnits = 100 + index;
    point.lowStockCount = 2 + index;
    point.outOfStockCount = 1 + index;
    point.dataErrorCount = index;
    written.push_back(point);
  }
  assert(saveInventoryHistory(database, written));

  vector<InventoryHistoryPoint> loaded;
  assert(loadInventoryHistory(database, loaded));
  assert(loaded.size() == written.size());
  for (size_t index = 0; index < written.size(); ++index) assert(samePoint(loaded[index], written[index]));

  // Saving the points in reverse order must still load them oldest first.
  const vector<InventoryHistoryPoint> reversed(written.rbegin(), written.rend());
  assert(saveInventoryHistory(database, reversed));
  assert(loadInventoryHistory(database, loaded));
  assert(loaded.size() == written.size());
  for (size_t index = 0; index < written.size(); ++index) assert(samePoint(loaded[index], written[index]));

  // A second save replaces the first; it does not append to it.
  vector<InventoryHistoryPoint> replacement(1, written.front());
  replacement.front().itemCount = 99;
  assert(saveInventoryHistory(database, replacement));
  assert(loadInventoryHistory(database, loaded));
  assert(loaded.size() == 1);
  assert(loaded.front().itemCount == 99);
  filesystem::remove(database, cleanupError);
}

// A part was added, then ten more pieces arrived. Taking back the adding would take the ten away too.
void testAnAddedPartThatWasUsedSinceIsNotTakenBack() {
  const auto path = testTempRoot() / "reverse-added.db";
  InventoryStore first;
  first.items() = {mergeTestItem("led", "Red LED", 5)};
  ensureInventoryIdentifiers(first.items());
  reconcileRackAssignments(first);
  assert(first.save(path));
  assert(ensureInventoryCommitHistory(path, first));
  assert(first.load(path));
  auto added = first;
  added.items().push_back(mergeTestItem("fuse", "Fuse", 7));
  ensureInventoryIdentifiers(added.items());
  reconcileRackAssignments(added);
  InventoryCommit commit;
  assert(added.saveWithCommit(path, first, {}, {}, nullptr, &commit));
  InventoryCommitDetail detail;
  assert(loadInventoryCommit(path, commit.id, detail));

  InventoryStore reversed;
  string conflict;
  assert(prepareInventoryCommitReverse(detail, added, reversed, conflict));
  assert(reversed.items().size() == 1);
  auto used = added;
  used.findById("fuse")->quantity = 17;
  assert(!prepareInventoryCommitReverse(detail, used, reversed, conflict));
  assert(conflict.find("Fuse") != string::npos);
}

}  // namespace

void inventatory_test::registerCommitTests(TestList& tests) {
  tests.add("history", "InventoryCommitHistory", testInventoryCommitHistory);
  tests.add("history", "InventoryHistoryValidation", testInventoryHistoryValidation);
  tests.add("history", "InventoryCommitSnapshotsStayValid", testInventoryCommitSnapshotsStayValid);
  tests.add("history", "InventoryCommitDiffSeparatesAmbiguousValues", testInventoryCommitDiffSeparatesAmbiguousValues);
  tests.add("history", "LatestUndoableInventoryCommit", testLatestUndoableInventoryCommit);
  tests.add("history", "SnapshotSemanticsRejectInvalidSnapshots", testSnapshotSemanticsRejectInvalidSnapshots);
  tests.add("history", "DefaultInventoryCommitMessage", testDefaultInventoryCommitMessage);
  tests.add("history", "MovementDiffBetweenStores", testMovementDiffBetweenStores);
  tests.add("history", "InventoryHistoryPersistenceRoundTrip", testInventoryHistoryPersistenceRoundTrip);
  tests.add("history", "CommitTextNamesTheChange", testCommitTextNamesTheChange);
  tests.add("history", "EarlierImportOfTheSameOrder", testEarlierImportOfTheSameOrder);
  tests.add("history", "AnAddedPartThatWasUsedSinceIsNotTakenBack", testAnAddedPartThatWasUsedSinceIsNotTakenBack);
}
