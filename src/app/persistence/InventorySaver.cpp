// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "app/persistence/InventorySaver.h"

#include "core/history/InventoryChangeText.h"

#include <utility>
#include <vector>

namespace inventatory {

using namespace std;

InventorySaveStep saveInventoryChanges(const filesystem::path& inventoryPath, InventoryStore& live,
                                       const InventoryStore& saved, bool savedValid, const InventoryCommitDraft& draft,
                                       const BomProjectChanges* projects) {
  ensureInventoryIdentifiers(live.items());
  reconcileRackAssignments(live, savedValid ? &saved : nullptr);
  InventorySaveStep step;
  step.draft = draft;
  const auto movements = savedValid ? inventoryMovementDiff(saved, live, step.draft.source, step.draft.reference)
                                    : vector<InventoryMovement>();
  const auto changes = savedValid ? inventoryCommitDiff(saved, live) : vector<InventoryFieldChange>();
  if (trim(step.draft.message).empty()) {
    step.draft.message = inventoryCommitText(step.draft.source, step.draft.reference, changes);
  }
  if (trim(step.draft.message).empty()) {
    size_t changedItems = 0;
    size_t changedRacks = 0;
    countChangedEntities(changes, changedItems, changedRacks);
    step.draft.message = defaultInventoryCommitMessage(step.draft.source, step.draft.reference, changedItems,
                                                       changedRacks);
  }
  step.needsCommit = step.draft.checkpoint || !changes.empty();
  // A clean quit or a retry of a secondary settings file must never rewrite inventory.db.
  if (!step.needsCommit && movements.empty() && savedValid) {
    step.inventorySaved = true;
    live.revision = saved.revision;
  } else if (savedValid) {
    InventoryCommit created;
    step.inventorySaved = live.saveWithCommit(inventoryPath, saved, step.draft, movements, nullptr, &created,
                                              &step.failure, projects);
    step.projectsSaved = step.inventorySaved;
    if (step.inventorySaved) {
      live.revision = created.id.empty() ? saved.revision : InventoryRevision{created.id, created.sequence};
    }
  } else {
    step.inventorySaved = step.needsCommit ? live.saveWithCommit(inventoryPath, saved, step.draft, {}, nullptr, nullptr,
                                                                 nullptr, projects)
                                           : live.save(inventoryPath);
    step.projectsSaved = step.inventorySaved && step.needsCommit;
    if (!step.inventorySaved) step.failure = InventoryWriteFailure::Storage;
  }
  return step;
}

bool InventorySaver::hasUnsavedEdits(const InventoryStore& live) const {
  return saved_ && inventoryHasChanges(*saved_, live);
}

// An inventory from an older version is repaired when it opens. If the repair could not be saved, nothing
// says yet what the file holds, and the next change would be saved without its movement and its place in
// the history. So the repair goes into the file first.
bool InventorySaver::learnWhatIsSaved(const filesystem::path& inventoryPath) {
  error_code error;
  if (saved_ || !filesystem::exists(inventoryPath, error)) return !error;
  InventoryStore stored;
  bool repaired = false;
  if (!stored.load(inventoryPath, &repaired) || (repaired && !stored.save(inventoryPath))) return false;
  saved_ = move(stored);
  return true;
}

InventorySaveStep InventorySaver::save(const filesystem::path& inventoryPath, InventoryStore& live,
                                       InventoryCommitDraft draft, InventoryRetry::Time now,
                                       const BomProjectChanges* projects) {
  // An undo takes the build back, so it does not keep the mark.
  if (waiting_ && draft.builtProjectId.empty() && draft.source != "undo") {
    draft.builtProjectId = waiting_->builtProjectId;
    draft.builtAt = waiting_->builtAt;
  }
  static const InventoryStore unknown;
  InventorySaveStep step;
  if (learnWhatIsSaved(inventoryPath)) {
    step = saveInventoryChanges(inventoryPath, live, saved_ ? *saved_ : unknown, saved_.has_value(), draft, projects);
  } else {
    step.failure = InventoryWriteFailure::Storage;
    step.draft = draft;
  }
  if (step.inventorySaved) {
    waiting_.reset();
    retry_ = {};
    conflict_ = scansHeld_ = false;
    markSaved(live);
    return step;
  }
  // Only a lock or a full disk can clear by itself. Everything else waits for the user.
  const bool transient = step.failure == InventoryWriteFailure::Busy || step.failure == InventoryWriteFailure::Full;
  if (transient && draft.source == "manual" && saved_ && !saved_->revision.id.empty()) {
    retry_.failed(now);
  } else {
    retry_ = {};
  }
  conflict_ = step.failure == InventoryWriteFailure::Conflict;
  waiting_ = step.draft;
  return step;
}

bool InventorySaver::takeBack(InventoryBefore before, InventoryStore& live, InventoryRetry::Time now) {
  if (!canTakeBack(before)) return false;
  live = move(before.store);
  waiting_ = move(before.waiting);
  // The failure of the discarded change has stopped the timer of the older edit.
  if (!waiting_ || waiting_->source != "manual") retry_ = {};
  else if (!conflict_ && !retry_.active()) retry_.failed(now);
  return true;
}

InventorySaveStatus InventorySaver::status() const {
  if (conflict_) return InventorySaveStatus::Conflict;
  if (!retry_.active()) return InventorySaveStatus::Quiet;
  if (retry_.exhausted()) return InventorySaveStatus::GaveUp;
  return retry_.next == 0 ? InventorySaveStatus::Unsaved : InventorySaveStatus::Delayed;
}

}  // namespace inventatory
