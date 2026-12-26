// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"

#include "core/parts/PartDescriptor.h"
#include "ui/shared/AppUiShared.h"
#include "ui/shared/NumericPrompt.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <ftxui/component/screen_interactive.hpp>

namespace inventatory {

using namespace std;

void App::beginStocktake() {
  if (stocktake_.active) {
    setMessage("Stocktake is already active", 2);
    return;
  }
  if (store_.items().empty()) {
    setMessage("Add inventory parts before starting a stocktake", 4);
    return;
  }
  closestSearchActive_ = false;
  closestSearchQuery_.clear();
  closestSelectedPosition_ = 0;
  searchQuery_.clear();
  stockDateFilter_ = StockDateFilter::All;
  stockSortOrder_ = StockSortOrder::Az;
  stocktake_ = {};
  stocktake_.active = true;
  stocktake_.sessionId = makeId();
  selectedPosition_ = 0;
  inputMode_ = InputMode::None;
  focusedTargetId_.clear();
  syncSelectionToFilter();
  setMessage("Count every part, then press s. Your stock changes only then", 6);
  dirty_ = true;
}

void App::beginStocktakeCount() {
  if (!stocktake_.active) return;
  stocktake_.askingToStop = false;
  const auto* item = selectedItem();
  if (item == nullptr) {
    setMessage("No part selected for counting", 2);
    return;
  }
  countPrompt_ = {item->id, item->quantity};
  inputBuffer_.clear();
  inputReplaceOnType_ = false;
  inputMode_ = InputMode::StocktakeCount;
  setMessage("How many are there? " + item->partName, 4);
  dirty_ = true;
}

void App::handleStocktakeCountKey(const KeyEvent& key) {
  if (key.type == KeyType::Character) {
    if (numeric_prompt::applyDigit(inputBuffer_, key.ch, inputReplaceOnType_, 10U)) dirty_ = true;
    return;
  }
  if (key.type == KeyType::Backspace) {
    numeric_prompt::applyBackspace(inputBuffer_, inputReplaceOnType_);
    dirty_ = true;
    return;
  }
  if (key.type == KeyType::Escape) {
    inputBuffer_.clear();
    inputMode_ = InputMode::None;
    setMessage("Physical count cancelled", 2);
    return;
  }
  if (key.type != KeyType::Enter) return;

  if (inputBuffer_.empty()) {
    setMessage("Enter a whole number from 0 to 2147483647", 4);
    return;
  }
  long long parsed = -1;
  try {
    size_t consumed = 0;
    parsed = stoll(inputBuffer_, &consumed);
    if (consumed != inputBuffer_.size() || parsed < 0 || parsed > numeric_limits<int>::max()) parsed = -1;
  } catch (...) {
    parsed = -1;
  }
  if (parsed < 0) {
    setMessage("Count must be a whole number from 0 to 2147483647", 4);
    return;
  }

  const auto* item = store_.findById(countPrompt_.itemId);
  if (item == nullptr) {
    inputBuffer_.clear();
    inputMode_ = InputMode::None;
    setMessage("The selected part is no longer available", 3);
    return;
  }
  stocktake_.counts[item->id] = {static_cast<int>(parsed), countPrompt_.inStock};
  inputBuffer_.clear();
  inputMode_ = InputMode::None;
  const auto itemName = item->partName;
  moveSelection(1);
  setMessage(itemName + " counted as " + to_string(parsed), 3);
  dirty_ = true;
}

void App::leaveStocktake() {
  if (!stocktake_.active) return;
  if (stocktake_.counts.empty()) {
    cancelStocktake();
    return;
  }
  stocktake_.askingToStop = true;
  const auto counts = stocktake_.counts.size();
  setMessage("Drop " + to_string(counts) + (counts == 1 ? " count" : " counts") + "? Press y to drop, Esc to keep counting", 10,
             UiMessageSeverity::Warning);
  dirty_ = true;
}

void App::keepCounting() {
  stocktake_.askingToStop = false;
  setMessage("Your counts are still here", 3);
  dirty_ = true;
}

// The next part without a count, from the selected one on and around the end. False if all are counted.
bool App::selectNextUncounted() {
  const auto shown = filteredIndices();
  for (size_t step = 0; step < shown.size(); ++step) {
    const auto position = (selectedPosition_ + step) % shown.size();
    if (stocktake_.counts.count(store_.items()[shown[position]].id) != 0) continue;
    selectedPosition_ = position;
    dirty_ = true;
    return true;
  }
  return false;
}

void App::cancelStocktake() {
  if (!stocktake_.active) return;
  const bool hadPendingCommit = stocktake_.commitPending;
  bool revertedUnsavedChanges = false;
  bool activitySaveFailed = false;
  if (hadPendingCommit && stocktake_.before &&
      inventorySaver_.takeBack(move(*stocktake_.before), store_, chrono::steady_clock::now())) {
    activities_ = move(stocktake_.activitiesBefore);
    const bool activitiesSaved = saveActivitiesChecked(false);
    activitySaveFailed = !activitiesSaved;
    if (activitiesSaved) persistenceError_.clear();
    revertedUnsavedChanges = true;
  }
  stocktake_ = {};
  inputBuffer_.clear();
  inputMode_ = InputMode::None;
  setMessage(activitySaveFailed
                 ? "Counts dropped, but the activity history is not saved. Press R to retry"
                 : revertedUnsavedChanges || !hadPendingCommit ? "Stocktake stopped. Your stock is as it was"
                                                               : "Stocktake closed. The counts were saved already",
             activitySaveFailed ? 6 : 4);
  dirty_ = true;
}

void App::finishStocktake() {
  if (!stocktake_.active) return;
  stocktake_.askingToStop = false;
  // Counted in the store, not in the counts: a part that was counted can be deleted by a scan since.
  const auto& items = store_.items();
  const auto left = count_if(items.begin(), items.end(),
                             [&](const InventoryItem& item) { return stocktake_.counts.count(item.id) == 0; });
  if (left > 0) {
    selectNextUncounted();
    setMessage(to_string(left) + (left == 1 ? " part" : " parts") + " still to count. This is the next one", 5);
    return;
  }

  if (!stocktake_.before || !inventorySaver_.canTakeBack(*stocktake_.before)) {
    stocktake_.before = inventorySaver_.before(store_);
    stocktake_.activitiesBefore = activities_;
  }
  // After a failed save this is the second try. It puts in only what was counted again since.
  const int changed = applyStocktakeCounts(stocktake_, store_, time(nullptr));
  if (changed > 0 || !stocktake_.commitPending) {
    logActivity("stocktake", "Physical count completed · " + to_string(changed) + " parts adjusted");
  }

  if (!saveState("stocktake", stocktake_.sessionId)) {
    stocktake_.commitPending = true;
    setMessage("Not saved, the counts are only in memory. Press s to retry, or q to drop them", 6);
    dirty_ = true;
    return;
  }
  const auto countedParts = stocktakeCountedItems();
  stocktake_ = {};
  inputMode_ = InputMode::None;
  setMessage("Stocktake saved: " + to_string(countedParts) + (countedParts == 1 ? " part" : " parts") + " counted, " +
                 (changed == 0 ? string("nothing was different") : to_string(changed) + " different"),
             6);
  dirty_ = true;
}

int App::stocktakeCountFor(const InventoryItem& item) const {
  const auto it = stocktake_.counts.find(item.id);
  return it == stocktake_.counts.end() ? item.quantity : it->second.result(item.quantity);
}

size_t App::stocktakeCountedItems() const {
  return stocktake_.counts.size();
}

}  // namespace inventatory
