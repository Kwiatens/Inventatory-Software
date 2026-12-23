// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Stock browser page rendering and keyboard handling.

#include "App.h"

#include "core/inventory/SameNameParts.h"
#include "core/parts/PartDescriptor.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <ctime>
#include <string>
#include <vector>

#include <ftxui/component/screen_interactive.hpp>

namespace inventatory {

using namespace std;

// Fits the Modified and reset rows at 100 columns; the panel sits over the list's right edge.
constexpr int kStockFilterPanelWidth = 53;

ftxui::Element App::renderStockUi() const {
  const auto searchMatches = stockSearchMatches();
  vector<size_t> filtered;
  filtered.reserve(searchMatches.size());
  for (const auto& match : searchMatches) filtered.push_back(match.itemIndex);
  const bool rankedView = closestSearchActive_ || any_of(searchMatches.begin(), searchMatches.end(), [](const auto& match) {
    return match.hasPhysicalComparison;
  });
  const size_t activeSelection = closestSearchActive_ ? closestSelectedPosition_ : selectedPosition_;
  const auto* activeScreen = ftxui::ScreenInteractive::Active();
  const int screenWidth = activeScreen != nullptr ? activeScreen->dimx() : 120;
  const int detailOuterWidth = stockDetailOuterWidth(screenWidth);
  const int listOuterWidth = stockListOuterWidth(screenWidth);
  const int listInnerWidth = max(20, listOuterWidth - 2);
  const int detailInnerWidth = max(20, detailOuterWidth - 2);
  size_t longestQuantity = string("Qty").size();
  size_t longestPartName = string("Part").size();
  size_t longestCategory = string("Category").size();
  // Items sit in category runs, so the width of a repeated category is not worked out again.
  const string* previousCategory = nullptr;
  const auto nameDetails = sameNameDetails(store_.items(), store_.racks());
  for (const auto& item : store_.items()) {
    const auto detail = nameDetails.find(item.id);
    longestPartName = max(longestPartName, displayWidth(item.partName) +
                                               (detail == nameDetails.end() ? 0 : kNameDetailGap + displayWidth(detail->second)));
    longestQuantity = max(longestQuantity, to_string(item.quantity).size());
    if (stocktake_.active) {
      longestQuantity = max(longestQuantity, to_string(stocktakeCountFor(item)).size());
    }
    if (previousCategory == nullptr || *previousCategory != item.category) {
      longestCategory = max(longestCategory, displayWidth(displayCategory(item.category)));
      previousCategory = &item.category;
    }
  }
  // Column widths come from the whole inventory, so filtering does not move columns.
  const int qtyWidth = max(7, static_cast<int>(longestQuantity) + 4);
  // Name sorting gives one run per category, so the category is a group header.
  // Quantity sorting interleaves categories, so it keeps a per-row column.
  const bool groupByCategory = !rankedView && stockSortOrder_ != StockSortOrder::Quantity;
  const int matchWidth = rankedView ? 14 : 0;
  // Part and category fit their longest values; leftover width becomes the gutter before quantity.
  const auto widths = fitColumns({TableColumn{static_cast<int>(longestPartName) + 3, 18},
                                  TableColumn{static_cast<int>(longestCategory) + 2, 12}},
                                 listInnerWidth - qtyWidth - matchWidth - 2);
  const int partWidth = groupByCategory ? max(18, listInnerWidth - qtyWidth - 1) : widths[0];
  const int categoryWidth = widths[1];

  auto listRows = renderStockListRows(searchMatches, filtered, rankedView, activeSelection, qtyWidth,
                                    partWidth, categoryWidth, matchWidth, groupByCategory, nameDetails);
  auto detailRows = renderStockDetailRows(searchMatches, rankedView, activeSelection, detailInnerWidth);
  const bool editing = inputMode_ == InputMode::EditFieldMenu || inputMode_ == InputMode::EditValue ||
                       inputMode_ == InputMode::StorageKindChoice || inputMode_ == InputMode::StorageGridSize || inputMode_ == InputMode::StorageGridType ||
                       inputMode_ == InputMode::VendorPick;
  auto self = const_cast<App*>(this);
  const bool filtersEnabled = !stocktake_.active && !closestSearchActive_;
  const auto filterSummary = stockFilterSummary(stockSortOrder_, stockDateFilter_);
  // The ranked header shortens, then drops the summary, before the Filter button is pushed out.
  const bool rankedMatchesHeader = rankedView && filtersEnabled;
  const auto rankedHeader = stockRankedHeaderFor(filtered.size(), filterSummary, listOuterWidth);
  const auto stockHeader = stocktake_.active
                               ? "Stocktake  " + to_string(stocktakeCountedItems()) + "/" +
                                     to_string(store_.items().size()) + " counted"
                               : closestSearchActive_
                                     ? "Closest to  " + (closestSearchQuery_.empty() ? string("...") : closestSearchQuery_) +
                                           ", " + to_string(filtered.size()) + " candidates"
                                     : rankedView ? rankedHeader.label
                                                  : groupByCategory ? string("Component Category") : string();
  // Applied filters show while the panel is closed.
  const bool showFilterSummary = filtersEnabled && (!rankedMatchesHeader || rankedHeader.showSummary);
  const auto filterSummaryText = showFilterSummary ? styledText(filterSummary, uiMutedText()) : ftxui::text("");
  const auto filterButtonBg = filtersEnabled ? uiRaisedSurfaceBg() : uiSurfaceBg();
  auto filterButton = target(ftxui::hbox({
                                 styledText(" Filter ", filtersEnabled ? uiInteractiveColor() : uiMutedText(),
                                            filterButtonBg),
                                 styledText("f ", uiMutedText(), filterButtonBg),
                             }),
                             "stock.filters.header", UiTargetKind::Button,
                             [self] { self->openStockFilterPanel(); }, filtersEnabled);
  ftxui::Element listHeader;
  if (groupByCategory) {
    const auto qtyHeaderCell = ftxui::hbox({
                                      ftxui::filler(),
                                      styledText(stocktake_.active ? "Count" : "Qty", uiMutedColor()),
                                      ftxui::text(" "),
                                  }) |
                               ftxui::size(ftxui::WIDTH, ftxui::EQUAL, qtyWidth);
    const auto groupedHeaderLabel = ftxui::hbox({
                                         styledText(stockHeader, stocktake_.active ? uiAccentColor() : uiSecondaryText()),
                                         ftxui::filler(),
                                         filterSummaryText,
                                         ftxui::text(" "),
                                         filterButton,
                                     }) |
                                    ftxui::size(ftxui::WIDTH, ftxui::EQUAL, partWidth);
    listHeader = ftxui::hbox({
        groupedHeaderLabel,
        ftxui::separator() | ftxui::color(uiDimColor()),
        qtyHeaderCell,
    }) | ftxui::bgcolor(uiSurfaceBg());
  } else {
    listHeader = ftxui::hbox({
        styledText(stockHeader, stocktake_.active ? uiAccentColor() : uiSecondaryText()),
        ftxui::filler(),
        filterSummaryText,
        ftxui::text(" "),
        filterButton,
    }) | ftxui::bgcolor(uiSurfaceBg());
  }

  auto listBody = ftxui::vbox(move(listRows)) | ftxui::yframe | ftxui::vscroll_indicator |
                  ftxui::bgcolor(uiSurfaceBg()) | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, listOuterWidth) |
                  ftxui::flex;
  ftxui::Element listPanel = ftxui::vbox({move(listHeader), move(listBody)}) |
                             ftxui::bgcolor(uiSurfaceBg()) | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, listOuterWidth) |
                             ftxui::flex;
  const bool filterOpen = inputMode_ == InputMode::StockFilter && !closestSearchActive_;
  if (filterOpen) {
    // Clear only the panel footprint so list text does not bleed through the panel.
    const int panelWidth = min(kStockFilterPanelWidth, listOuterWidth);
    auto filterOverlay = ftxui::vbox({
        ftxui::text(""),
        ftxui::hbox({ftxui::filler(),
                     renderStockFilterPanel(panelWidth, static_cast<int>(filtered.size())) | ftxui::clear_under}),
        ftxui::filler(),
    });
    listPanel = ftxui::dbox({listPanel, filterOverlay}) |
                ftxui::bgcolor(uiSurfaceBg()) |
                ftxui::size(ftxui::WIDTH, ftxui::EQUAL, listOuterWidth);
  }
  // Header and footer sit outside the scrolling detail, so the controls stay reachable.
  ftxui::Element detailFooter;
  if (editing) {
    detailFooter = styledText(partFormFooterHint(), uiMutedColor());
  } else if (closestSearchActive_) {
    detailFooter = styledText(inputMode_ == InputMode::ClosestSearch
                                  ? " type target   Up/Down select   Enter keep   Esc close"
                                  : " Up/Down select   Enter details   F edit target   Esc close",
                              uiMutedColor());
  } else if (stocktake_.active) {
    const bool ready = stocktakeCountedItems() == store_.items().size();
    detailFooter = uiButtonGrid(
        {target(uiWideButton("Count", "Enter", UiButtonKind::Normal, selectedItem() != nullptr), "stocktake.count",
                UiTargetKind::Button, [self] { self->beginStocktakeCount(); }, selectedItem() != nullptr),
         target(uiWideButton("Finish", "s", UiButtonKind::Normal, ready), "stocktake.finish", UiTargetKind::Button,
                [self] { self->finishStocktake(); }, ready),
         target(uiWideButton("Cancel", "q"), "stocktake.cancel", UiTargetKind::Button, [self] { self->cancelStocktake(); })},
        2, detailOuterWidth);
  } else {
    const bool hasItem = selectedItem() != nullptr;
    const auto normal = UiButtonKind::Normal;
    detailFooter = uiButtonGrid(
        {target(uiWideButton("New part", "n"), "stock.new", UiTargetKind::Button, [self] { self->beginEditCurrentItem(true); }),
         target(uiWideButton("Edit", "e", normal, hasItem), "stock.edit", UiTargetKind::Button,
                [self] { self->beginEditCurrentItem(false); }, hasItem),
         target(uiWideButton("Add", "+", normal, hasItem), "stock.increment", UiTargetKind::Button,
                [self] { self->adjustQuantity(1); }, hasItem),
         target(uiWideButton("Subtract", "-", normal, hasItem), "stock.decrement", UiTargetKind::Button,
                [self] { self->adjustQuantity(-1); }, hasItem),
         target(uiWideButton("Set qty", "a", normal, hasItem), "stock.set_quantity", UiTargetKind::Button,
                [self] {
                  if (const auto* item = self->selectedItem()) {
                    self->inputBuffer_ = to_string(item->quantity);
                    self->inputReplaceOnType_ = true;
                    self->inputMode_ = App::InputMode::QuantityAdjust;
                    self->setMessage("Enter the total quantity on hand", 3);
                  }
                },
                hasItem),
         target(uiWideButton("Print", "p", normal, hasItem), "stock.print", UiTargetKind::Button,
                [self] { self->printSelectedLabel(); }, hasItem),
         // Arms the same confirmation modal as the Del key.
         target(uiWideButton("Delete", "Del", UiButtonKind::Danger, hasItem), "stock.delete", UiTargetKind::Button,
                [self] { self->armDeleteConfirmation(); }, hasItem)},
        2, detailOuterWidth);
  }
  auto detailPanel = ftxui::vbox({
                         fullLine(editing ? "Edit item" : "Item detail", uiSecondaryText(), uiSurfaceBg()),
                         ftxui::vbox(move(detailRows)) | ftxui::yframe | ftxui::vscroll_indicator | ftxui::flex,
                         ftxui::separator() | ftxui::color(uiDividerColor()),
                         detailFooter,
                     }) |
                     ftxui::bgcolor(uiSurfaceBg()) | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, detailOuterWidth);

  auto page = ftxui::hbox({
      listPanel,
      ftxui::separator() | ftxui::color(uiDividerColor()),
      detailPanel,
  });

  if (!deleteConfirmationActive()) {
    return page;
  }

  const auto* item = store_.findById(deleteConfirmationItemId_);
  return uiDeleteConfirmation(move(page), screenWidth, "Delete item", "part",
                              item == nullptr ? string("this part") : item->partName, deleteConfirmationSecondsLeft());
}

// Borderless panel on the raised surface. Each row is a segmented control; every choice applies at once.
ftxui::Element App::renderStockFilterPanel(int width, int shownCount) const {
  auto self = const_cast<App*>(this);
  // Reserve the panel before its targets register, so blank clicks do not reach the rows below.
  ftxui::Box& panelBounds = reserveSurfaceTarget("stock.filter.panel");
  const auto rowBg = uiRaisedSurfaceBg();
  const int totalCount = static_cast<int>(store_.items().size());

  vector<string> sortLabels;
  for (int option = 0; option < kStockSortOptionCount; ++option) {
    sortLabels.push_back(stockSortOrderPanelName(stockSortOrderAt(option)));
  }
  vector<string> dateLabels;
  for (int option = 0; option < kStockDateFilterOptionCount; ++option) {
    dateLabels.push_back(stockDateFilterPanelName(stockDateFilterAt(option)));
  }

  const auto choiceRow = [&](int row, const string& name, const vector<string>& options, int applied,
                             const string& idPrefix, const auto& activate) {
    const bool rowFocused = stockFilterRow_ == row;
    ftxui::Elements cells = {
        styledText(rowFocused ? "> " : "  ", uiPrimaryText(), rowBg),
        fixedCell(name, 11, uiSecondaryText()),
    };
    for (int option = 0; option < static_cast<int>(options.size()); ++option) {
      if (option > 0) cells.push_back(styledText("  ", uiMutedText(), rowBg));
      const bool focused = rowFocused && stockFilterOption_ == option;
      const bool isApplied = option == applied;
      auto cell = styledText(options[option],
                             focused ? uiFocusColor() : isApplied ? uiPrimaryText() : uiMutedText(),
                             focused ? uiSelectionBg() : rowBg);
      cells.push_back(target(cell, idPrefix + to_string(option), UiTargetKind::Button,
                             [activate, row, option] { activate(row, option); }));
    }
    cells.push_back(ftxui::filler());
    return ftxui::hbox(move(cells)) | ftxui::bgcolor(rowBg);
  };

  const auto activateOption = [self](int row, int option) {
    self->focusStockFilterOption(row, option);
    self->activateStockFilterOption(row, option);
  };
  const bool resetFocused = stockFilterRow_ == kStockFilterRowCount - 1;
  auto resetRow = ftxui::hbox({
                      styledText(resetFocused ? "> " : "  ", uiPrimaryText(), rowBg),
                      target(uiSecondaryButton("Reset filters", resetFocused ? optional(uiFocusColor()) : nullopt),
                             "stock.filter.reset", UiTargetKind::Button,
                             [activateOption] { activateOption(kStockFilterRowCount - 1, 0); }),
                      ftxui::filler(),
                      styledText(to_string(shownCount) + " of " + to_string(totalCount) +
                                     (totalCount == 1 ? " part  " : " parts  "),
                                 uiMutedText(), rowBg),
                  }) |
                  ftxui::bgcolor(rowBg);

  return ftxui::vbox({
             choiceRow(0, "Sort", sortLabels, stockSortOrderIndex(stockSortOrder_), "stock.filter.sort.",
                       activateOption),
             choiceRow(1, "Modified", dateLabels, stockDateFilterIndex(stockDateFilter_), "stock.filter.date.",
                       activateOption),
             uiDivider(),
             resetRow,
         }) |
         ftxui::bgcolor(rowBg) | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, width) | ftxui::reflect(panelBounds);
}

}  // namespace inventatory
