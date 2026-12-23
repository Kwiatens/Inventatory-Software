// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - the filter and sort panel of the Stock page.

#include "App.h"

#include "app/common/AppActionSupport.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>

namespace inventatory {

using namespace std;
using namespace app_actions;

void App::openStockFilterPanel() {
  if (closestSearchActive_) return;
  if (inputMode_ == InputMode::StockFilter) {
    inputMode_ = InputMode::None;
    focusedTargetId_.clear();
    dirty_ = true;
    return;
  }
  inputMode_ = InputMode::StockFilter;
  stockFilterRow_ = 0;
  stockFilterOption_ = stockSortOrderIndex(stockSortOrder_);
  focusedTargetId_.clear();
  dirty_ = true;
}

void App::focusStockFilterOption(int row, int option) {
  stockFilterRow_ = std::clamp(row, 0, kStockFilterRowCount - 1);
  stockFilterOption_ = clampStockFilterOption(stockFilterRow_, option);
  dirty_ = true;
}

// Filters apply at once and the panel stays open, so several choices can be
// made in one visit. The page updates behind the panel.
void App::applyStockDateFilter(StockDateFilter filter) {
  stockDateFilter_ = filter;
  syncSelectionToFilter();
  dirty_ = true;
}

void App::applyStockSortOrder(StockSortOrder order) {
  stockSortOrder_ = order;
  syncSelectionToFilter();
  dirty_ = true;
}

void App::resetStockFilters() {
  resetStockFilterState(stockDateFilter_, stockSortOrder_);
  syncSelectionToFilter();
  setMessage("Stock filters reset", 2);
  dirty_ = true;
}

void App::activateStockFilterOption(int row, int option) {
  switch (row) {
    case 0:
      applyStockSortOrder(stockSortOrderAt(clampStockFilterOption(row, option)));
      break;
    case 1:
      applyStockDateFilter(stockDateFilterAt(clampStockFilterOption(row, option)));
      break;
    default:
      resetStockFilters();
      break;
  }
}

void App::handleStockFilterKey(const KeyEvent& key) {
  if (key.type == KeyType::Delete || key.type == KeyType::CtrlBackspace) {
    inputMode_ = InputMode::None;
    focusedTargetId_.clear();
    dirty_ = true;
    armDeleteConfirmation();
    return;
  }
  const bool up = key.type == KeyType::Up || (key.type == KeyType::Character && key.ch == 'k');
  const bool down = key.type == KeyType::Down || (key.type == KeyType::Character && key.ch == 'j');
  const bool left = key.type == KeyType::Left || (key.type == KeyType::Character && key.ch == 'h');
  const bool right = key.type == KeyType::Right || (key.type == KeyType::Character && key.ch == 'l');
  if (up) {
    focusStockFilterOption(stockFilterRow_ - 1, stockFilterOption_);
  } else if (down) {
    focusStockFilterOption(stockFilterRow_ + 1, stockFilterOption_);
  } else if (left) {
    focusStockFilterOption(stockFilterRow_, stockFilterOption_ - 1);
  } else if (right) {
    focusStockFilterOption(stockFilterRow_, stockFilterOption_ + 1);
  } else if (key.type == KeyType::Enter) {
    activateStockFilterOption(stockFilterRow_, stockFilterOption_);
  } else if (key.type == KeyType::Escape || (key.type == KeyType::Character && key.ch == 'f')) {
    inputMode_ = InputMode::None;
    focusedTargetId_.clear();
    dirty_ = true;
  }
}

}  // namespace inventatory
