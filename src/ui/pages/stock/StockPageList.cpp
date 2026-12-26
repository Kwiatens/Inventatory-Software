// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"

#include "ui/shared/AppUiShared.h"

#include <ftxui/component/screen_interactive.hpp>

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace inventatory {

using namespace std;

namespace {

enum class CellAlign { Left, Center, Right };

}  // namespace

ftxui::Elements App::renderStockListRows(const vector<InventorySearchMatch>& searchMatches,
                                          const vector<size_t>& filtered, bool rankedView,
                                          size_t activeSelection, int qtyWidth,
                                          int partWidth, int categoryWidth, int matchWidth,
                                          bool groupByCategory,
                                          const unordered_map<string, string>& nameDetails) const {
  auto fixedCell = [](const string& text, int width, ftxui::Color color, CellAlign align = CellAlign::Left) {
    const auto content = styledText(ellipsize(text, static_cast<size_t>(max(width, 0))), color);
    ftxui::Elements parts;
    if (align != CellAlign::Left) parts.push_back(ftxui::filler());
    parts.push_back(content);
    if (align != CellAlign::Right) parts.push_back(ftxui::filler());
    return ftxui::hbox(move(parts)) | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, width);
  };
  const auto quantityCell = [&](const string& quantity, ftxui::Color color) {
    return ftxui::hbox({
        ftxui::filler(),
        uiHeaderText(quantity, color),
        ftxui::text(" "),
    }) | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, qtyWidth);
  };

  const auto qtyHeaderCell = ftxui::hbox({
                                  ftxui::filler(),
                                  styledText(stocktake_.active ? "Count" : "Qty", uiMutedColor()),
                                  ftxui::text(" "),
                              }) |
                             ftxui::size(ftxui::WIDTH, ftxui::EQUAL, qtyWidth);

  ftxui::Elements listRows;
  if (rankedView) {
    listRows.push_back(ftxui::hbox({
                           fixedCell("Component Category", partWidth, uiMutedColor()),
                           ftxui::separator() | ftxui::color(uiDimColor()),
                           fixedCell("Fit", matchWidth, uiMutedColor(), CellAlign::Center),
                           ftxui::separator() | ftxui::color(uiDimColor()),
                           qtyHeaderCell,
                       }) |
                       ftxui::bgcolor(uiPanelLeftBg()));
  } else if (!groupByCategory) {
    listRows.push_back(ftxui::hbox({
                           fixedCell("Component Category", partWidth, uiMutedColor()),
                           ftxui::separator() | ftxui::color(uiDimColor()),
                           fixedCell("Category", categoryWidth, uiMutedColor()),
                           ftxui::filler(),
                           ftxui::separator() | ftxui::color(uiDimColor()),
                           qtyHeaderCell,
                       }) |
                       ftxui::bgcolor(uiPanelLeftBg()));
  }

  // Every row has the part/quantity rule at one column, so it runs unbroken through headers.
  const auto ruledRow = [&](ftxui::Element partCell, ftxui::Color background) {
    ftxui::Elements cells = {
        move(partCell),
        ftxui::separator() | ftxui::color(uiDimColor()),
    };
    if (rankedView) {
      cells.push_back(ftxui::text("") | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, matchWidth));
      cells.push_back(ftxui::separator() | ftxui::color(uiDimColor()));
    }
    cells.push_back(ftxui::text("") | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, qtyWidth));
    return ftxui::hbox(move(cells)) | ftxui::bgcolor(background);
  };

  const auto bandTitle = [](PhysicalValueMatchBand band, bool closest) {
    switch (band) {
      case PhysicalValueMatchBand::Exact: return string(" Exact matches");
      case PhysicalValueMatchBand::Workable: return string(" Workable matches");
      case PhysicalValueMatchBand::Possible: return string(" Possible matches");
      case PhysicalValueMatchBand::None:
        return closest ? string(" Other same-type matches") : string(" Other matches");
    }
    return string(" Other matches");
  };
  const auto bandColor = [](PhysicalValueMatchBand band) {
    switch (band) {
      case PhysicalValueMatchBand::Exact: return uiSuccessColor();
      case PhysicalValueMatchBand::Workable: return uiFocusColor();
      case PhysicalValueMatchBand::Possible: return uiWarnColor();
      case PhysicalValueMatchBand::None: return uiMutedColor();
    }
    return uiMutedColor();
  };
  const auto matchLabel = [](const InventorySearchMatch& match) {
    if (!match.hasPhysicalComparison) return string("TEXT");
    if (match.band == PhysicalValueMatchBand::Exact) return string("EXACT");
    if (!isfinite(match.signedRelativeDifference)) return string("OUTSIDE");
    ostringstream value;
    value << showpos << fixed << setprecision(1) << match.signedRelativeDifference * 100.0 << "%";
    return value.str();
  };

  if (filtered.empty()) {
    string message;
    if (closestSearchActive_) {
      if (trim(closestSearchQuery_).empty()) {
        message = "Enter a physical value to find the closest part.";
      } else if (!parsePhysicalValue(closestSearchQuery_).has_value()) {
        message = "Use a physical value such as 4.7k, 100nF, or 1MHz.";
      } else {
        message = "No inventory records have the same physical value type.";
      }
    } else if (store_.items().empty()) {
      message = "No parts yet.";
    } else if (trim(searchQuery_).empty()) {
      message = "The filter hides all parts. Press f to change it.";
    } else {
      message = "No parts match \"" + searchQuery_ + "\".";
    }
    listRows.push_back(fullLine(" " + message, uiMutedColor(), uiPanelLeftBg()));
    if (store_.items().empty() && !closestSearchActive_) {
      for (const char* way : {" Press n to add one,", " or 3 to import an order from DigiKey."}) {
        listRows.push_back(fullLine(way, uiMutedColor(), uiPanelLeftBg()));
      }
    }
  } else {
    // Only rows near the selection are built. A viewport's worth of rows on each side keeps the
    // framed view identical to a full list, and spacers stand in for the rest so the scroll
    // indicator and the selection's place in the list stay right.
    const auto* activeScreen = ftxui::ScreenInteractive::Active();
    const size_t viewportRows = static_cast<size_t>(max(activeScreen != nullptr ? activeScreen->dimy() : 60, 30));
    const size_t selectedRow = min(activeSelection, filtered.size() - 1);
    const size_t windowBegin = selectedRow > viewportRows ? selectedRow - viewportRows : 0;
    const size_t windowEnd = min(filtered.size(), selectedRow + viewportRows + 1);
    // Rows a group start adds above its item: a band or category header, plus a blank line between bands.
    const auto extraRows = [&](size_t index) -> int {
      if (rankedView) {
        if (index == 0) return 1;
        return searchMatches[index].band != searchMatches[index - 1].band ? 2 : 0;
      }
      if (!groupByCategory) return 0;
      if (index == 0) return 1;
      const auto& previous = store_.items()[filtered[index - 1]].category;
      const auto& current = store_.items()[filtered[index]].category;
      return previous != current && displayCategory(previous) != displayCategory(current) ? 1 : 0;
    };
    const auto hiddenHeight = [&](size_t from, size_t to) {
      int height = 0;
      for (size_t index = from; index < to; ++index) height += 1 + extraRows(index);
      return height;
    };
    if (windowBegin > 0) {
      listRows.push_back(ftxui::text("") | ftxui::size(ftxui::HEIGHT, ftxui::EQUAL, hiddenHeight(0, windowBegin)));
    }
    for (size_t index = windowBegin; index < windowEnd; ++index) {
      const auto& searchMatch = searchMatches[index];
      const auto& item = store_.items()[searchMatch.itemIndex];
      const auto category = displayCategory(item.category);
      if (rankedView) {
        const bool startsGroup = index == 0 || searchMatch.band != searchMatches[index - 1].band;
        if (startsGroup) {
          if (index != 0) {
            listRows.push_back(
                ruledRow(ftxui::text("") | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, partWidth), uiSurfaceBg()));
          }
          listRows.push_back(ruledRow(uiHeaderText(bandTitle(searchMatch.band, closestSearchActive_),
                                                       bandColor(searchMatch.band)) |
                                          ftxui::size(ftxui::WIDTH, ftxui::EQUAL, partWidth),
                                      uiRaisedSurfaceBg()));
        }
      } else if (groupByCategory) {
        const bool startsGroup =
            index == 0 || category != displayCategory(store_.items()[filtered[index - 1]].category);
        if (startsGroup) {
          size_t partCount = 0;
          size_t lowCount = 0;
          for (size_t next = index; next < filtered.size(); ++next) {
            const auto& nextItem = store_.items()[searchMatches[next].itemIndex];
            if (displayCategory(nextItem.category) != category) break;
            ++partCount;
            if (nextItem.quantity <= 0 || isLowStock(nextItem, settings_.lowStockThreshold)) ++lowCount;
          }
          const string countText = to_string(partCount) + (partCount == 1 ? " part" : " parts");
          ftxui::Elements headerCells = {ftxui::text(" "), uiHeaderText(category, uiPrimaryText()), ftxui::filler()};
          if (lowCount > 0) {
            headerCells.push_back(styledText(to_string(lowCount) + " low", uiWarnColor()));
            headerCells.push_back(ftxui::text("  "));
          }
          headerCells.push_back(styledText(countText + " ", uiMutedColor()));
          listRows.push_back(ruledRow(ftxui::hbox(move(headerCells)) |
                                          ftxui::size(ftxui::WIDTH, ftxui::EQUAL, partWidth),
                                      uiRaisedSurfaceBg()));
        }
      }
      const bool selected = index == activeSelection;
      const auto bg = selected ? uiSelectionBg() : uiSurfaceBg();
      const auto detail = nameDetails.find(item.id);
      const auto nameDetail = detail == nameDetails.end() ? string() : detail->second;
      ftxui::Element partCell;
      if (groupByCategory) {
        partCell = ftxui::hbox({
                       ftxui::text("   "),
                       uiPartNameWithDetail(item.partName, nameDetail, max(1, partWidth - 3), selected),
                       ftxui::filler(),
                   }) |
                   ftxui::size(ftxui::WIDTH, ftxui::EQUAL, partWidth);
      } else {
        partCell = ftxui::hbox({
                       ftxui::text(" "),
                       uiPartNameWithDetail(item.partName, nameDetail, max(1, partWidth - 1), selected),
                       ftxui::filler(),
                   }) |
                   ftxui::size(ftxui::WIDTH, ftxui::EQUAL, partWidth);
      }
      ftxui::Elements cells = {move(partCell), ftxui::separator() | ftxui::color(uiDimColor())};
      if (rankedView) {
        cells.push_back(fixedCell(matchLabel(searchMatch), matchWidth, bandColor(searchMatch.band), CellAlign::Center));
        cells.push_back(ftxui::separator() | ftxui::color(uiDimColor()));
      } else if (!groupByCategory) {
        cells.push_back(fixedCell(category, categoryWidth, selected ? uiTitleColor() : uiLabelColor()));
        cells.push_back(ftxui::filler());
        cells.push_back(ftxui::separator() | ftxui::color(uiDimColor()));
      }
      // A part that is not counted yet shows no number, or the old one looks like a count.
      const bool toCount = stocktake_.active && stocktake_.counts.count(item.id) == 0;
      cells.push_back(quantityCell(toCount ? string("-") : to_string(stocktake_.active ? stocktakeCountFor(item) : item.quantity),
                                   uiQuantityColor(item, settings_.lowStockThreshold)));
      auto row = ftxui::hbox(move(cells)) | ftxui::bgcolor(bg);
      if (selected) {
        row = row | ftxui::select;
      }
      auto self = const_cast<App*>(this);
      const auto position = index;
      listRows.push_back(target(row, "stock.row." + item.id, UiTargetKind::Row, [self, position] {
        if (self->closestSearchActive_) self->closestSelectedPosition_ = position;
        else self->selectedPosition_ = position;
        self->syncSelectionToFilter();
        self->dirty_ = true;
      }));
    }
    if (windowEnd < filtered.size()) {
      listRows.push_back(ftxui::text("") |
                         ftxui::size(ftxui::HEIGHT, ftxui::EQUAL, hiddenHeight(windowEnd, filtered.size())));
    }
  }
  return listRows;
}

}  // namespace inventatory
