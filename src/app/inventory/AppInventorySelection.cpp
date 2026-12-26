// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "app/common/AppActionSupport.h"

#include "core/bom/BomProjectProgress.h"
#include "app/workspace/FolderAccess.h"
#include "core/storage/InventorySqlite.h"
#include "ui/pages/history/HistoryPagePrivate.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <limits>
#include <string>
#include <unordered_set>
#include <utility>

namespace inventatory {

using namespace std;
using namespace app_actions;

bool App::undoLastInventoryChange() {
  if (inventorySaver_.hasUnsavedEdits(store_)) {
    setMessage("Save the current inventory before using Ctrl+Z", 4, UiMessageSeverity::Warning);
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
    setMessage("The latest inventory commit could not be loaded", 5, UiMessageSeverity::Error);
    return false;
  }
  if (asksAboutOldUndo(detail)) return false;
  InventoryCommitDraft draft;
  draft.source = "undo";
  draft.reference = targetId;
  draft.corrective = true;
  draft.revertedCommitId = targetId;
  draft.message = "Undone: " + history_page_detail::historyCommitWords(detail);
  string aboutOrders;
  const bool saved = saveOldState(move(detail.parentSnapshot), draft, aboutOrders);
  syncSelectionToFilter();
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
  setMessage("Undo \"" + ellipsize(history_page_detail::historyCommitWords(detail), 40) + "\" from " +
                 shortTimestampString(commit.timestamp) + "? Press Ctrl+Z again",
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
  if (!inventorySaver_.waiting() || !inventorySaver_.takeBack(move(before), store_, chrono::steady_clock::now())) return false;
  bomProjects_ = projectsBefore;
  unsavedBomProjects_ = unsavedBefore;
  const auto why = folderSaveProblem(dataPath_);
  setMessage("Nothing was changed, it could not be saved" + (why.empty() ? string() : ": " + why) + ". Try again", 8,
             UiMessageSeverity::Error);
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
    about += ". " + to_string(all.noRoom) + (all.noRoom == 1 ? " stays closed, its line has" : " stay closed, their lines have") +
             " another order";
  }
  return about;
}

string App::stockDateFilterName(StockDateFilter filter) const {
  switch (filter) {
    case StockDateFilter::All:
      return "All modification dates";
    case StockDateFilter::Today:
      return "Modified today";
    case StockDateFilter::Last7Days:
      return "Modified in the last 7 days";
    case StockDateFilter::Last30Days:
      return "Modified in the last 30 days";
    case StockDateFilter::OlderThan30Days:
      return "Modified over 30 days ago";
  }
  return "All modification dates";
}

bool App::stockDateFilterMatches(const InventoryItem& item) const {
  if (stockDateFilter_ == StockDateFilter::All) return true;
  if (item.lastUpdated == 0) return false;

  const auto age = difftime(time(nullptr), item.lastUpdated);
  constexpr double day = 24.0 * 60.0 * 60.0;
  switch (stockDateFilter_) {
    case StockDateFilter::Today:
      return age >= 0.0 && age < day;
    case StockDateFilter::Last7Days:
      return age >= 0.0 && age < 7.0 * day;
    case StockDateFilter::Last30Days:
      return age >= 0.0 && age < 30.0 * day;
    case StockDateFilter::OlderThan30Days:
      return age >= 30.0 * day;
    case StockDateFilter::All:
      return true;
  }
  return true;
}

string App::stockMatchSignature() const {
  string signature;
  signature.reserve(searchQuery_.size() + closestSearchQuery_.size() + 48);
  signature += closestSearchActive_ ? 'c' : 's';
  signature += to_string(static_cast<int>(stockDateFilter_));
  signature += ',';
  signature += to_string(settings_.lowStockThreshold);
  signature += ',';
  signature += to_string(store_.items().size());
  signature += ',';
  signature += to_string(store_.racks().size());
  signature += '|';
  signature += searchQuery_;
  signature += '|';
  signature += closestSearchQuery_;
  return signature;
}

// The matches are needed several times per redraw (list, detail pane, action buttons). Nothing
// mutates the store or the filters while a frame renders, so the first result serves the whole frame.
vector<InventorySearchMatch> App::stockSearchMatches() const {
  if (frameStockMatchesActive_) {
    if (!frameStockMatches_.has_value()) {
      frameStockMatches_ = computeStockSearchMatches();
      stockMatchCountSignature_ = stockMatchSignature();
      stockMatchCountCached_ = frameStockMatches_->size();
      stockMatchCountValid_ = true;
    }
    return *frameStockMatches_;
  }
  return computeStockSearchMatches();
}

// Scrolling only needs how many rows there are. The count from the last draw stays valid until a
// search input changes, and every key that changes one is followed by a draw that refreshes it.
size_t App::stockMatchCount() const {
  const auto signature = stockMatchSignature();
  if (stockMatchCountValid_ && signature == stockMatchCountSignature_) return stockMatchCountCached_;
  const auto count = computeStockSearchMatches().size();
  stockMatchCountSignature_ = signature;
  stockMatchCountCached_ = count;
  stockMatchCountValid_ = true;
  return count;
}

vector<InventorySearchMatch> App::computeStockSearchMatches() const {
  auto matches = closestSearchActive_
                     ? findClosestPhysicalValues(store_.items(), closestSearchQuery_)
                     : rankedFilterItems(store_.items(), searchQuery_, store_.racks(), settings_.lowStockThreshold);

  if (closestSearchActive_) return matches;

  matches.erase(remove_if(matches.begin(), matches.end(), [&](const InventorySearchMatch& match) {
                  return !stockDateFilterMatches(store_.items()[match.itemIndex]);
                }),
                matches.end());

  const bool valueRanked = any_of(matches.begin(), matches.end(), [](const InventorySearchMatch& match) {
    return match.hasPhysicalComparison;
  });
  const auto bandRank = [](PhysicalValueMatchBand band) {
    switch (band) {
      case PhysicalValueMatchBand::Exact: return 0;
      case PhysicalValueMatchBand::Workable: return 1;
      case PhysicalValueMatchBand::Possible: return 2;
      case PhysicalValueMatchBand::None: return 3;
    }
    return 3;
  };
  // Sort keys are built once per match; building them inside the comparator allocated strings on
  // every comparison.
  struct SortKey {
    string category;
    string name;
  };
  vector<SortKey> keys(store_.items().size());
  for (const auto& match : matches) {
    const auto& item = store_.items()[match.itemIndex];
    auto& key = keys[match.itemIndex];
    if (stockSortOrder_ != StockSortOrder::Quantity) key.category = toLower(displayCategory(item.category));
    key.name = toLower(item.partName);
  }
  const auto fallbackLess = [&](size_t lhs, size_t rhs) {
    const auto& left = store_.items()[lhs];
    const auto& right = store_.items()[rhs];
    if (stockSortOrder_ == StockSortOrder::Quantity && left.quantity != right.quantity) {
      return left.quantity > right.quantity;
    }
    if (stockSortOrder_ != StockSortOrder::Quantity) {
      const auto& leftCategory = keys[lhs].category;
      const auto& rightCategory = keys[rhs].category;
      if (leftCategory != rightCategory) {
        return stockSortOrder_ == StockSortOrder::Za ? leftCategory > rightCategory : leftCategory < rightCategory;
      }
    }
    const auto& leftName = keys[lhs].name;
    const auto& rightName = keys[rhs].name;
    if (leftName != rightName) {
      return stockSortOrder_ == StockSortOrder::Za ? leftName > rightName : leftName < rightName;
    }
    return left.id < right.id;
  };

  sort(matches.begin(), matches.end(), [&](const InventorySearchMatch& lhs, const InventorySearchMatch& rhs) {
    if (valueRanked) {
      const auto leftBand = bandRank(lhs.band);
      const auto rightBand = bandRank(rhs.band);
      if (leftBand != rightBand) return leftBand < rightBand;
      if (lhs.hasPhysicalComparison && rhs.hasPhysicalComparison &&
          lhs.relativeDifference != rhs.relativeDifference) {
        return lhs.relativeDifference < rhs.relativeDifference;
      }
    }
    return fallbackLess(lhs.itemIndex, rhs.itemIndex);
  });
  return matches;
}

vector<size_t> App::filteredIndices() const {
  vector<size_t> indices;
  const auto matches = stockSearchMatches();
  indices.reserve(matches.size());
  for (const auto& match : matches) indices.push_back(match.itemIndex);
  return indices;
}

size_t App::selectedIndex() const {
  const auto matches = stockSearchMatches();
  if (matches.empty()) {
    return numeric_limits<size_t>::max();
  }
  const auto position = closestSearchActive_ ? min(closestSelectedPosition_, matches.size() - 1)
                                             : min(selectedPosition_, matches.size() - 1);
  return matches[position].itemIndex;
}

InventoryItem* App::selectedItem() {
  const auto index = selectedIndex();
  if (index == numeric_limits<size_t>::max()) {
    return nullptr;
  }
  return &store_.items()[index];
}

const InventoryItem* App::selectedItem() const {
  const auto index = selectedIndex();
  if (index == numeric_limits<size_t>::max()) {
    return nullptr;
  }
  return &store_.items()[index];
}

void App::syncSelectionToFilter() {
  const auto matches = stockSearchMatches();
  if (matches.empty()) {
    if (closestSearchActive_) closestSelectedPosition_ = 0;
    else selectedPosition_ = 0;
    return;
  }
  if (closestSearchActive_) {
    if (closestSelectedPosition_ >= matches.size()) closestSelectedPosition_ = matches.size() - 1;
  } else if (selectedPosition_ >= matches.size()) {
    selectedPosition_ = matches.size() - 1;
  }
  dirty_ = true;
}

// The selection is a position in the filtered, sorted match list, so a part is found there by id.
// Unless keepView is set or the part is visible, the filters and sort are reset to show it.
bool App::selectStockItemById(const string& itemId, bool keepView) {
  const auto locate = [&]() -> optional<size_t> {
    const auto matches = stockSearchMatches();
    for (size_t position = 0; position < matches.size(); ++position) {
      if (store_.items()[matches[position].itemIndex].id == itemId) return position;
    }
    return nullopt;
  };
  auto position = keepView && !closestSearchActive_ ? locate() : nullopt;
  if (!position) {
    searchQuery_.clear();
    closestSearchActive_ = false;
    resetStockFilterState(stockDateFilter_, stockSortOrder_);
    position = locate();
  }
  if (!position) {
    syncSelectionToFilter();
    return false;
  }
  selectedPosition_ = *position;
  dirty_ = true;
  return true;
}

void App::keepStockSelection(const function<void()>& change) {
  const auto* selected = selectedItem();
  const auto itemId = selected == nullptr ? string() : selected->id;
  change();
  if (itemId.empty()) return;
  const auto matches = stockSearchMatches();
  for (size_t position = 0; position < matches.size(); ++position) {
    if (store_.items()[matches[position].itemIndex].id != itemId) continue;
    (closestSearchActive_ ? closestSelectedPosition_ : selectedPosition_) = position;
    return;
  }
  syncSelectionToFilter();
}

void App::moveSelection(int delta) {
  const auto count = stockMatchCount();
  if (count == 0) {
    if (closestSearchActive_) closestSelectedPosition_ = 0;
    else selectedPosition_ = 0;
    return;
  }

  const auto currentPosition = closestSearchActive_ ? closestSelectedPosition_ : selectedPosition_;
  const auto current = static_cast<int>(min(currentPosition, count - 1));
  const auto next = clamp(current + delta, 0, static_cast<int>(count - 1));
  if (closestSearchActive_) closestSelectedPosition_ = static_cast<size_t>(next);
  else selectedPosition_ = static_cast<size_t>(next);
  dirty_ = true;
}

bool App::deleteConfirmationActive() const {
  return !deleteConfirmationItemId_.empty();
}

void App::armDeleteConfirmation() {
  const auto* item = selectedItem();
  if (item == nullptr) {
    setMessage("No item selected", 2, UiMessageSeverity::Warning);
    return;
  }

  deleteConfirmationItemId_ = item->id;
  inputMode_ = InputMode::None;
  focusedTargetId_.clear();
  dirty_ = true;
}

void App::cancelDeleteConfirmation() {
  if (deleteConfirmationItemId_.empty()) {
    return;
  }

  deleteConfirmationItemId_.clear();
  dirty_ = true;
}

void App::confirmDeleteSelectedItem() {
  if (!deleteConfirmationActive()) {
    setMessage("Press Del first to arm delete", 2, UiMessageSeverity::Warning);
    return;
  }

  const auto it = find_if(store_.items().begin(), store_.items().end(), [&](const InventoryItem& item) {
    return item.id == deleteConfirmationItemId_;
  });
  if (it == store_.items().end()) {
    cancelDeleteConfirmation();
    setMessage("Item no longer available", 2, UiMessageSeverity::Warning);
    return;
  }

  const auto itemName = it->partName;
  store_.items().erase(it);
  cancelDeleteConfirmation();
  logActivity("delete", itemName + " deleted");
  saveState();
  syncSelectionToFilter();
  page_ = Page::Stock;
  setMessage(itemName + " deleted", 2, UiMessageSeverity::Success);
}

void App::openCurrentUrl(const string& url, const string& label) {
  if (trim(url).empty()) {
    setMessage("No " + label + " link stored for this item", 3);
    return;
  }
  if (openUrl(url)) {
    setMessage("Opened " + label + " link", 2);
  } else {
    setMessage("Unable to open " + label + " link", 3);
  }
}

}  // namespace inventatory
