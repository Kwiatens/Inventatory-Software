// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The history of the inventory: reading it, undoing the last change and taking back an older one.

#include "App.h"
#include "app/common/AppActionSupport.h"

#include "app/workspace/FolderAccess.h"
#include "core/bom/BomProjectProgress.h"
#include "core/storage/InventorySqlite.h"
#include "app/persistence/HistoryWords.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace inventatory {

using namespace std;
using namespace app_actions;

void App::refreshInventoryMovements() { inventoryMovements_ = loadInventoryMovements(inventoryPath_); }

void App::refreshInventoryCommits(bool afterOwnSave) {
  vector<InventoryCommit> loaded;
  InventoryCommitDetail newest;
  // After an own save the history was validated at load, and each later commit was derived from its parent in one
  // transaction. Reading the newest commit is all a full pass would add.
  if (!loadInventoryCommits(inventoryPath_, loaded, !afterOwnSave) ||
      (!loaded.empty() && !loadInventoryCommit(inventoryPath_, loaded.front().id, newest))) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ = "Your history can't be read: " + inventoryPath_.u8string();
    persistenceError_ = inventoryRecoveryDetail_ + ". It wasn't changed.";
    return;
  }
  inventoryCommits_ = move(loaded);
}

bool App::undoLastInventoryChange() {
  if (inventorySaver_.hasUnsavedEdits(store_)) {
    setMessage("Save your last change first, press R", 4, UiMessageSeverity::Warning);
    return false;
  }
  if (inventoryCommits_.empty()) refreshInventoryCommits();
  const auto* latest = latestUndoableInventoryCommit(inventoryCommits_);
  if (latest == nullptr) {
    setMessage("Nothing to undo", 3, UiMessageSeverity::Warning);
    return false;
  }
  // Copied before saving, since saving reloads the commit list and would dangle the pointer.
  const auto targetId = latest->id;

  InventoryCommitDetail detail;
  if (!loadInventoryCommit(inventoryPath_, targetId, detail) || !detail.hasParent) {
    setMessage("The last change couldn't be opened", 5, UiMessageSeverity::Error);
    return false;
  }
  if (asksAboutOldUndo(detail)) return false;
  InventoryCommitDraft draft;
  draft.source = "undo";
  draft.reference = targetId;
  draft.corrective = true;
  draft.revertedCommitId = targetId;
  draft.message = "Undone: " + historyCommitWords(detail);
  string aboutOrders;
  const bool saved = saveOldState(move(detail.parentSnapshot), draft, aboutOrders);
  syncRackSelection();
  // Stock changed, so the open BOM project is compared again.
  if (projects_.analysisValid) refreshBomAnalysis();
  if (saved) {
    setMessage(ellipsize(draft.message, 66) + aboutOrders, 6, UiMessageSeverity::Success);
  }
  return saved;
}

bool App::asksAboutOldUndo(const InventoryCommitDetail& detail) {
  constexpr time_t kRecent = 60 * 60;
  const auto now = chrono::steady_clock::now();
  const auto& commit = detail.commit;
  const bool asking = !oldUndoAsked_.empty() && now < oldUndoUntil_;
  if (asking && oldUndoAsked_ == commit.id) {
    oldUndoAsked_.clear();
    return false;
  }
  // A scan can arrive while the question is open. The answer was not about that scan.
  if (!asking && time(nullptr) - commit.timestamp <= kRecent) return false;
  oldUndoAsked_ = commit.id;
  oldUndoUntil_ = now + chrono::seconds(10);
  setMessage("Undo \"" + ellipsize(historyCommitWords(detail), 40) + "\" from " +
                 shortTimestampString(commit.timestamp) + "? Press u again",
             10, UiMessageSeverity::Warning);
  return true;
}

bool App::saveOldState(InventoryStore state, const InventoryCommitDraft& draft, string& aboutOrders) {
  const auto errorBefore = persistenceError_;
  auto before = inventorySaver_.before(move(store_));
  const auto projectsBefore = bomProjects_;
  const auto unsavedBefore = unsavedBomProjects_;
  store_ = move(state);
  aboutOrders = ordersFollow(draft);
  if (saveInventoryState(draft)) return true;
  if (!inventorySaver_.waiting() || !inventorySaver_.takeBack(move(before), store_, chrono::steady_clock::now()))
    return false;
  bomProjects_ = projectsBefore;
  unsavedBomProjects_ = unsavedBefore;
  const auto why = folderSaveProblem(dataPath_);
  setMessage("Nothing was changed, because it couldn't be saved" + (why.empty() ? string() : ": " + why) +
                 ". Try again",
             8, UiMessageSeverity::Error);
  persistenceError_ = errorBefore;  // Nothing of this waits, so there is nothing to retry.
  return false;
}

string App::ordersFollow(const InventoryCommitDraft& draft) {
  auto commits = inventoryCommits_;
  const auto before = commitsInEffect(commits);
  InventoryCommit next;
  next.sequence = commits.empty() ? 1 : commits.front().sequence + 1;
  next.source = draft.source;
  next.message = draft.message;
  next.revertedCommitId = draft.revertedCommitId;
  commits.insert(commits.begin(), next);
  const auto after = commitsInEffect(commits);

  unordered_set<string> counting;
  for (const auto& commit : inventoryCommits_) {
    if (after.count(commit.id) != 0) counting.insert(commit.parentId);
  }

  ReopenedOrders all;
  // Oldest first: a line has one order at a time, and of two deliveries that go, the first is the one that the
  // project was waiting for back then.
  for (const bool closing : {true, false}) {
    for (auto commit = inventoryCommits_.rbegin(); commit != inventoryCommits_.rend(); ++commit) {
      const bool counts = after.count(commit->id) != 0;
      if (counts != closing || counts == (before.count(commit->id) != 0)) continue;
      for (auto& project : bomProjects_) {
        ReopenedOrders reopened;
        const int closed = closing ? closeBomOrdersAgain(project, commit->parentId) : 0;
        if (!closing) reopened = reopenBomOrders(project, commit->parentId, counting);
        if (closed + reopened.opened > 0) unsavedBomProjects_.insert(project.id);
        all.opened += reopened.opened;
        all.noRoom += reopened.noRoom;
      }
    }
  }
  string about = all.opened == 0 ? "" : all.opened == 1 ? ". The order is open again" : ". The orders are open again";
  if (all.noRoom > 0) {
    about += ". " + to_string(all.noRoom) +
             (all.noRoom == 1 ? " stays closed, its line has" : " stay closed, their lines have") + " another order";
  }
  return about;
}

// Takes one change of the history back out of the stock. Nothing changes if anything later is in its way.
// For everything, the stock goes back to how it was right after that change.
bool App::takeBackCommit(const string& commitId, bool everything) {
  InventoryCommitDetail detail;
  if (!loadInventoryCommit(inventoryPath_, commitId, detail)) {
    setMessage("This change couldn't be opened", 5, UiMessageSeverity::Error);
    return false;
  }
  if (inventorySaver_.hasUnsavedEdits(store_)) {
    setMessage("Save your last change first, press R", 4, UiMessageSeverity::Warning);
    return false;
  }
  InventoryStore target;
  string conflict;
  if (everything) {
    target = detail.snapshot;
  } else if (!detail.hasParent || detail.changes.empty()) {
    setMessage("There is nothing in this change to take back", 4, UiMessageSeverity::Warning);
    return false;
  }
  if (!everything && !prepareInventoryCommitReverse(detail, store_, target, conflict)) {
    setMessage(conflict.empty() ? "Something that happened later is in the way" : conflict, 6,
               UiMessageSeverity::Warning);
    return false;
  }
  if (inventoryCommitDiff(store_, target).empty()) {
    setMessage(everything ? "Everything is like that already" : "Your stock is already without it", 4);
    return false;
  }

  InventoryCommitDraft draft;
  draft.source = "revert";
  draft.reference = detail.commit.id;
  draft.corrective = true;
  draft.revertedCommitId = detail.commit.id;
  // commitsInEffect() tells the two apart by the first word.
  draft.message = (everything ? "Restored snapshot from commit #" : "Reversed changes from commit #") +
                  to_string(detail.commit.sequence);
  string aboutOrders;
  const bool saved = saveOldState(move(target), draft, aboutOrders);
  syncRackSelection();
  if (projects_.analysisValid) refreshBomAnalysis();
  if (saved) setMessage((everything ? "Everything went back" : "Took it back") + aboutOrders, 6);
  return saved;
}

}  // namespace inventatory
