// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/history/InventoryVersionInternal.h"
#include "core/history/InventoryVersionRows.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace inventatory {

using namespace std;

namespace {

bool rackHasSlot(const InventatoryRack& rack, const string& value) {
  const auto slot = toUpper(trim(value));
  if (slot.size() < 2 || !isalpha(static_cast<unsigned char>(slot.front()))) return false;
  size_t column = 0;
  for (size_t index = 1; index < slot.size(); ++index) {
    const auto character = static_cast<unsigned char>(slot[index]);
    if (!isdigit(character)) return false;
    const auto digit = static_cast<size_t>(character - '0');
    if (column > (numeric_limits<size_t>::max() - digit) / 10) return false;
    column = column * 10 + digit;
  }
  const auto row = static_cast<size_t>(slot.front() - 'A');
  return row < static_cast<size_t>(rack.rows) && column > 0 && column <= static_cast<size_t>(rack.columns);
}

}  // namespace

vector<string> rackSlotKeys(const InventoryItem& item) {
  vector<string> keys;
  const auto add = [&](const string& rackId, const string& slot) {
    const auto rack = toLower(trim(rackId));
    if (!rack.empty()) keys.push_back(rack + "\x1f" + toLower(trim(slot)));
  };
  add(item.rackId, item.rackSlot);
  for (const auto& held : item.moreSlots) add(held.rackId, held.slot);
  return keys;
}

const char* snapshotItemProblem(const InventoryItem& item, const RacksByKey& racks) {
  if (item.lastUpdated < 0 || item.createdAt < 0) return "Inventory commit snapshot has an invalid item timestamp";
  const bool hasRackId = !trim(item.rackId).empty();
  const bool hasRackSlot = !trim(item.rackSlot).empty();
  if (hasRackId != hasRackSlot) return "Inventory commit snapshot has a partial rack assignment";
  const auto exists = [&](const string& rackId, const string& slot) {
    const auto rack = racks.find(toLower(trim(rackId)));
    return rack != racks.end() && rackHasSlot(*rack->second, slot);
  };
  const bool extrasValid = all_of(item.moreSlots.begin(), item.moreSlots.end(),
                                  [&](const ExtraSlot& held) { return hasRackId && exists(held.rackId, held.slot); });
  if (!extrasValid || (hasRackId && !exists(item.rackId, item.rackSlot))) {
    return "Inventory commit snapshot has an invalid rack assignment";
  }
  return nullptr;
}

bool validateSnapshotSemantics(const InventoryStore& snapshot, string* error) {
  const auto fail = [&](const string& message) {
    if (error != nullptr) *error = message;
    return false;
  };
  if (!validateInventoryIdentifiers(snapshot.items(), snapshot.racks())) {
    return fail("Inventory commit snapshot has duplicate or invalid identifiers");
  }

  RacksByKey racksByKey;
  for (const auto& rack : snapshot.racks()) {
    if (rack.createdAt < 0) return fail("Inventory commit snapshot has an invalid rack timestamp");
    racksByKey[toLower(trim(rack.id))] = &rack;
  }
  unordered_set<string> occupiedSlots;
  for (const auto& item : snapshot.items()) {
    if (const char* problem = snapshotItemProblem(item, racksByKey)) return fail(problem);
    for (const auto& slot : rackSlotKeys(item)) {
      if (!occupiedSlots.insert(slot).second) return fail("Inventory commit snapshot has an occupied rack slot twice");
    }
  }
  return true;
}

namespace {

bool readCommitSummary(SqliteConnection& connection, const string& id, InventoryCommit& commit) {
  SqliteStatement statement;
  const char* sql = R"SQL(
    SELECT commit_id, parent_id, sequence, committed_at, source, reference, message,
           checkpoint, corrective, reverted_commit_id, changed_item_count, changed_rack_count, snapshot_version
    FROM inventatory_inventory_commits WHERE commit_id=?
  )SQL";
  if (sqliteApi().prepare_v2(connection.db, sql, -1, &statement.stmt, nullptr) != SQLITE_OK) return false;
  sqliteApi().bind_text(statement.stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
  if (sqliteApi().step(statement.stmt) != SQLITE_ROW) return false;
  if (sqliteApi().column_type(statement.stmt, 0) != SQLITE_TEXT ||
      sqliteApi().column_type(statement.stmt, 1) != SQLITE_TEXT ||
      sqliteApi().column_type(statement.stmt, 4) != SQLITE_TEXT ||
      sqliteApi().column_type(statement.stmt, 5) != SQLITE_TEXT ||
      sqliteApi().column_type(statement.stmt, 6) != SQLITE_TEXT ||
      sqliteApi().column_type(statement.stmt, 9) != SQLITE_TEXT)
    return false;
  commit.id = sqliteText(statement.stmt, 0);
  commit.parentId = sqliteText(statement.stmt, 1);
  if (!sqliteUInt64(statement.stmt, 2, commit.sequence) || commit.sequence == 0 ||
      !sqliteTime(statement.stmt, 3, commit.timestamp))
    return false;
  commit.source = sqliteText(statement.stmt, 4);
  commit.reference = sqliteText(statement.stmt, 5);
  commit.message = sqliteText(statement.stmt, 6);
  if (sqliteApi().column_type(statement.stmt, 7) != SQLITE_INTEGER ||
      sqliteApi().column_type(statement.stmt, 8) != SQLITE_INTEGER ||
      (sqliteApi().column_int64(statement.stmt, 7) != 0 && sqliteApi().column_int64(statement.stmt, 7) != 1) ||
      (sqliteApi().column_int64(statement.stmt, 8) != 0 && sqliteApi().column_int64(statement.stmt, 8) != 1) ||
      sqliteApi().column_type(statement.stmt, 12) != SQLITE_INTEGER ||
      sqliteApi().column_int64(statement.stmt, 12) != 1)
    return false;
  commit.checkpoint = sqliteApi().column_int(statement.stmt, 7) != 0;
  commit.corrective = sqliteApi().column_int(statement.stmt, 8) != 0;
  commit.revertedCommitId = sqliteText(statement.stmt, 9);
  if (!sqliteSize(statement.stmt, 10, commit.changedItemCount) ||
      !sqliteSize(statement.stmt, 11, commit.changedRackCount))
    return false;
  return true;
}

// Why `commit` disagrees with its parent's changes (`changes`), or nullptr when consistent.
const char* commitInconsistency(const InventoryCommit& commit, bool hasParent,
                                const vector<InventoryFieldChange>& changes) {
  if (!hasParent) {
    if (!commit.parentId.empty() || commit.changedItemCount != 0 || commit.changedRackCount != 0) {
      return "Initial inventory commit has an invalid parent or change count";
    }
  } else {
    size_t changedItems = 0;
    size_t changedRacks = 0;
    if (!countChangedEntities(changes, changedItems, changedRacks)) {
      return "Inventory commit contains an unknown change entity";
    }
    if (commit.changedItemCount != changedItems || commit.changedRackCount != changedRacks) {
      return "Inventory commit change counts do not match its snapshots";
    }
    if (changes.empty() && !commit.checkpoint) return "Inventory commit without changes is not a checkpoint";
  }
  if (commit.corrective && commit.revertedCommitId.empty()) {
    return "Corrective inventory commit is missing its reverted commit";
  }
  if (!commit.corrective && !commit.revertedCommitId.empty()) {
    return "Non-corrective inventory commit references a reverted commit";
  }
  return nullptr;
}

}  // namespace

bool readInventoryCommitSnapshot(SqliteConnection& connection, const string& id, InventoryStore& snapshot) {
  InventoryCommit commit;
  HistoryState state;
  return readCommitSummary(connection, id, commit) && readHistoryState(connection, commit.sequence, state) &&
         parseHistoryState(state, snapshot) && validateSnapshotSemantics(snapshot, nullptr);
}

bool validateInventoryCommitHistory(SqliteConnection& connection, string* error) {
  const auto fail = [&](const string& message) {
    if (error != nullptr) *error = message;
    return false;
  };
  if (connection.db == nullptr) return fail("SQLite connection is not open");
  // A database that was never opened for writing by this version still holds full snapshots.
  const bool legacy = !tableExists(connection, "inventatory_history_rows");

  // Orphaned rows are checked too: one surviving a restore would reappear when its commit
  // sequence or ID is reused.
  const vector<const char*> orphanQueries = !legacy ? vector<const char*>{
      "SELECT 1 FROM inventatory_history_rows r LEFT JOIN inventatory_inventory_commits c "
      "ON c.sequence=r.sequence WHERE c.sequence IS NULL LIMIT 1",
  } : vector<const char*>{
      "SELECT 1 FROM inventatory_inventory_commit_items i LEFT JOIN inventatory_inventory_commits c "
      "ON c.commit_id=i.commit_id WHERE c.commit_id IS NULL LIMIT 1",
      "SELECT 1 FROM inventatory_inventory_commit_racks r LEFT JOIN inventatory_inventory_commits c "
      "ON c.commit_id=r.commit_id WHERE c.commit_id IS NULL LIMIT 1",
  };
  for (const auto* query : orphanQueries) {
    SqliteStatement orphanStatement;
    if (sqliteApi().prepare_v2(connection.db, query, -1, &orphanStatement.stmt, nullptr) != SQLITE_OK) {
      return fail("Unable to validate inventory commit relationships");
    }
    const auto orphanStep = sqliteApi().step(orphanStatement.stmt);
    if (orphanStep == SQLITE_ROW) {
      return fail("Inventory commit snapshot has an orphaned row");
    }
    if (orphanStep != SQLITE_DONE) return fail("Unable to validate inventory commit relationships");
  }

  SqliteStatement statement;
  if (sqliteApi().prepare_v2(connection.db, "SELECT commit_id FROM inventatory_inventory_commits ORDER BY sequence ASC",
                             -1, &statement.stmt, nullptr) != SQLITE_OK) {
    return fail("Unable to read inventory commit history");
  }

  // Commits are checked as they stream, keeping only the state they have led to in memory.
  unordered_set<string> commitIds;
  vector<string> revertedCommitIds;
  InventoryCommit previousCommit;
  HistoryState legacySnapshot;
  HistoryReplay replay;
  size_t commitCount = 0;
  int stepResult = SQLITE_OK;
  while ((stepResult = sqliteApi().step(statement.stmt)) == SQLITE_ROW) {
    if (sqliteApi().column_type(statement.stmt, 0) != SQLITE_TEXT) {
      return fail("Inventory commit has a non-text identifier");
    }
    const auto id = sqliteText(statement.stmt, 0);
    if (id.empty() || !commitIds.insert(id).second) return fail("Inventory commit identifiers are not unique");
    InventoryCommit commit;
    if (!readCommitSummary(connection, id, commit) || commit.id != id) {
      return fail("Inventory commit summary is malformed");
    }
    vector<HistoryRow> rows;
    if (legacy) {
      HistoryState snapshot;
      if (!readLegacySnapshot(connection, id, snapshot)) return fail("Inventory commit snapshot is malformed");
      rows = historyRowsBetween(legacySnapshot, snapshot);
      legacySnapshot = move(snapshot);
    } else if (!readHistoryRows(connection, commit.sequence, rows)) {
      return fail("Inventory commit snapshot is malformed");
    }
    vector<InventoryFieldChange> changes;
    string snapshotError;
    if (!replay.apply(rows, changes, snapshotError)) return fail(snapshotError);

    if (commit.sequence != commitCount + 1) return fail("Inventory commit sequence is not contiguous");
    if (commitCount != 0 && commit.parentId != previousCommit.id) {
      return fail("Inventory commit parent does not match sequence");
    }
    if (const char* inconsistency = commitInconsistency(commit, commitCount != 0, changes)) {
      return fail(inconsistency);
    }
    if (!commit.revertedCommitId.empty()) revertedCommitIds.push_back(commit.revertedCommitId);

    ++commitCount;
    previousCommit = move(commit);
  }
  if (stepResult != SQLITE_DONE) return fail("Unable to read inventory commit history");

  // A corrective commit may only name a commit that exists anywhere in the history.
  for (const auto& revertedId : revertedCommitIds) {
    if (commitIds.count(revertedId) == 0) return fail("Inventory commit references a missing reverted commit");
  }
  return true;
}

bool ensureInventoryCommitHistory(const filesystem::path& path, const InventoryStore& current) {
  SqliteConnection connection;
  if (!openDatabase(path, connection) || !ensureInventoryCommitSchema(connection)) return false;

  // Take the write lock before checking for a baseline, so two writers cannot both create one.
  if (!execSql(connection, "BEGIN IMMEDIATE TRANSACTION")) return false;

  SqliteStatement countStatement;
  if (sqliteApi().prepare_v2(connection.db, "SELECT COUNT(*) FROM inventatory_inventory_commits", -1,
                             &countStatement.stmt, nullptr) != SQLITE_OK) {
    execSql(connection, "ROLLBACK");
    return false;
  }
  if (sqliteApi().step(countStatement.stmt) != SQLITE_ROW ||
      sqliteApi().column_type(countStatement.stmt, 0) != SQLITE_INTEGER) {
    execSql(connection, "ROLLBACK");
    return false;
  }
  if (sqliteApi().column_int64(countStatement.stmt, 0) > 0) {
    if (!execSql(connection, "COMMIT")) {
      execSql(connection, "ROLLBACK");
      return false;
    }
    return true;
  }

  InventoryCommitDraft draft;
  draft.source = "system";
  draft.message = "Initial inventory";
  InventoryStore normalized = current;
  ensureInventoryIdentifiers(normalized.items());
  InventoryCommit committed;
  if (!writeInventoryCommit(connection, normalized.items(), normalized.racks(), draft, committed) ||
      !execSql(connection, "COMMIT")) {
    execSql(connection, "ROLLBACK");
    return false;
  }
  return true;
}

bool loadInventoryCommits(const filesystem::path& path, vector<InventoryCommit>& commits, bool validateHistory) {
  commits.clear();
  SqliteConnection connection;
  if (!openDatabase(path, connection) || !ensureInventoryCommitSchema(connection)) return false;
  if (validateHistory && !validateInventoryCommitHistory(connection, nullptr)) return false;
  SqliteStatement statement;
  const char* sql = R"SQL(
    SELECT commit_id, parent_id, sequence, committed_at, source, reference, message,
           checkpoint, corrective, reverted_commit_id, changed_item_count, changed_rack_count
    FROM inventatory_inventory_commits ORDER BY sequence DESC
  )SQL";
  if (sqliteApi().prepare_v2(connection.db, sql, -1, &statement.stmt, nullptr) != SQLITE_OK) return false;
  int stepResult = SQLITE_OK;
  while ((stepResult = sqliteApi().step(statement.stmt)) == SQLITE_ROW) {
    InventoryCommit commit;
    commit.id = sqliteText(statement.stmt, 0);
    commit.parentId = sqliteText(statement.stmt, 1);
    if (!sqliteUInt64(statement.stmt, 2, commit.sequence) || commit.sequence == 0 ||
        !sqliteTime(statement.stmt, 3, commit.timestamp))
      return false;
    commit.source = sqliteText(statement.stmt, 4);
    commit.reference = sqliteText(statement.stmt, 5);
    commit.message = sqliteText(statement.stmt, 6);
    commit.checkpoint = sqliteApi().column_int(statement.stmt, 7) != 0;
    commit.corrective = sqliteApi().column_int(statement.stmt, 8) != 0;
    commit.revertedCommitId = sqliteText(statement.stmt, 9);
    if (!sqliteSize(statement.stmt, 10, commit.changedItemCount) ||
        !sqliteSize(statement.stmt, 11, commit.changedRackCount))
      return false;
    commits.push_back(move(commit));
  }
  return stepResult == SQLITE_DONE;
}

bool loadInventoryCommit(const filesystem::path& path, const string& id, InventoryCommitDetail& detail) {
  detail = {};
  SqliteConnection connection;
  HistoryState state;
  vector<HistoryRow> rows;
  if (!openDatabase(path, connection) || !ensureInventoryCommitSchema(connection) ||
      !readCommitSummary(connection, id, detail.commit) ||
      !readHistoryState(connection, detail.commit.sequence - 1, state) ||
      !readHistoryRows(connection, detail.commit.sequence, rows) || !parseHistoryState(state, detail.parentSnapshot) ||
      !validateSnapshotSemantics(detail.parentSnapshot, nullptr) ||
      !parseHistoryStep(detail.parentSnapshot, rows, detail.snapshot) ||
      !validateSnapshotSemantics(detail.snapshot, nullptr)) {
    return false;
  }
  if (!detail.commit.parentId.empty()) {
    InventoryCommit parent;
    if (!readCommitSummary(connection, detail.commit.parentId, parent) ||
        parent.sequence + 1 != detail.commit.sequence) {
      return false;
    }
    detail.hasParent = true;
  }
  detail.changes = inventoryCommitDiff(detail.parentSnapshot, detail.snapshot);
  return (detail.hasParent || detail.commit.sequence == 1) &&
         commitInconsistency(detail.commit, detail.hasParent, detail.changes) == nullptr;
}

const InventoryCommit* latestUndoableInventoryCommit(const vector<InventoryCommit>& commits) {
  // Newest first. An undo is never undone, as that would re-apply its change. The commit each undo
  // names is skipped, so repeated Ctrl+Z steps further back. Reversing or restoring in the History
  // page names a commit too, but it is a change like any other: skipping it would pair the inventory
  // with a commit it does not come from, and bring back what the user has just reversed.
  unordered_set<string> undone;
  for (const auto& commit : commits) {
    if (commit.source == "undo") {
      undone.insert(commit.revertedCommitId);
      continue;
    }
    if (commit.checkpoint || commit.parentId.empty() || undone.count(commit.id) != 0) continue;
    if (commit.changedItemCount == 0 && commit.changedRackCount == 0) continue;
    return &commit;
  }
  return nullptr;
}

namespace {

constexpr const char* kFingerprintMark = " #";

// Where the fingerprint starts, or npos for a plain file name. A name may hold the mark itself.
size_t fingerprintMark(const string& reference) {
  const auto mark = reference.rfind(kFingerprintMark);
  if (mark == string::npos || reference.size() - mark != 18U ||
      reference.find_first_not_of("0123456789abcdef", mark + 2) != string::npos) {
    return string::npos;
  }
  return mark;
}

}  // namespace

string importReference(const string& fileName, const string& fingerprint) {
  return fingerprint.empty() ? fileName : fileName + kFingerprintMark + fingerprint;
}

string importFileName(const string& reference) { return reference.substr(0, fingerprintMark(reference)); }

string importFingerprint(const string& reference) {
  const auto mark = fingerprintMark(reference);
  return mark == string::npos ? string() : reference.substr(mark + 2);
}

unordered_set<string> commitsInEffect(const vector<InventoryCommit>& commits) {
  unordered_map<string, uint64_t> sequences;
  for (const auto& commit : commits) sequences.emplace(commit.id, commit.sequence);
  unordered_set<string> inEffect;
  unordered_set<string> undone;
  uint64_t restoredTo = numeric_limits<uint64_t>::max();
  for (const auto& commit : commits) {
    // What came between a snapshot and its restore is gone, also when it took something back.
    if (commit.sequence > restoredTo || undone.count(commit.id) != 0) continue;
    if (commit.source != "undo" && commit.source != "revert") {
      inEffect.insert(commit.id);
    } else if (commit.message.rfind("Restored", 0) != 0) {
      undone.insert(commit.revertedCommitId);
    } else if (const auto target = sequences.find(commit.revertedCommitId); target != sequences.end()) {
      restoredTo = min(restoredTo, target->second);
    }
  }
  return inEffect;
}

vector<const InventoryCommit*> earlierImports(const vector<InventoryCommit>& commits, const string& reference) {
  vector<const InventoryCommit*> imports;
  const auto fingerprint = importFingerprint(reference);
  const auto inEffect = commitsInEffect(commits);
  for (const auto& commit : commits) {  // newest first
    if (commit.source != "import" || inEffect.count(commit.id) == 0) continue;
    const auto other = importFingerprint(commit.reference);
    const bool same = !fingerprint.empty() && !other.empty()
                          ? fingerprint == other
                          : importFileName(reference) == importFileName(commit.reference);
    if (same) imports.push_back(&commit);
  }
  return imports;
}

}  // namespace inventatory
