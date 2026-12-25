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
  setMessage("Stocktake started. Count every part, then press S to finish.", 5);
  dirty_ = true;
}

void App::beginStocktakeCount() {
  if (!stocktake_.active) return;
  const auto* item = selectedItem();
  if (item == nullptr) {
    setMessage("No part selected for counting", 2);
    return;
  }
  countPrompt_ = {item->id, item->quantity};
  inputBuffer_.clear();
  inputReplaceOnType_ = false;
  inputMode_ = InputMode::StocktakeCount;
  setMessage("Enter the physical count for " + item->partName, 4);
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
                 ? "Stocktake cancelled; inventory changes were discarded, but activity history was not saved; press R to retry"
                 : revertedUnsavedChanges ? "Stocktake cancelled; unsaved inventory changes were discarded"
                                          : hadPendingCommit ? "Stocktake closed; inventory changes were already saved"
                                                             : "Stocktake cancelled; inventory was not changed",
             activitySaveFailed ? 6 : 4);
  dirty_ = true;
}

void App::finishStocktake() {
  if (!stocktake_.active) return;
  if (stocktakeCountedItems() != store_.items().size()) {
    setMessage("Count every part before finishing the stocktake", 4);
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
    setMessage("Stocktake changes are in memory; press R to retry saving or Q to discard", 6);
    dirty_ = true;
    return;
  }
  const auto countedParts = stocktakeCountedItems();
  stocktake_ = {};
  inputMode_ = InputMode::None;
  setMessage("Stocktake saved; " + to_string(countedParts) + " parts counted", 5);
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
