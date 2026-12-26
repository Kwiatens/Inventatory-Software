// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "core/text/AsciiText.h"
#include "core/text/Voice.h"

#include "ui/shared/AppUiShared.h"
#include "ui/shared/ConfirmGuard.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <string>
#include <vector>

#include <ftxui/component/screen_interactive.hpp>

namespace inventatory {

using namespace std;

namespace {

string importStatusLabel(const CsvImportCandidate& candidate) {
  return candidate.hasConflict ? "MATCH" : "NEW";
}

ftxui::Color importStatusColor(const CsvImportCandidate& candidate) {
  return candidate.hasConflict ? uiWarnColor() : uiSuccessColor();
}

}  // namespace

ftxui::Element App::renderImportCsvUi() const {
  const auto* activeScreen = ftxui::ScreenInteractive::Active();
  const int screenWidth = activeScreen != nullptr ? activeScreen->dimx() : 120;

  if (importSyncRunning_) {
    ftxui::Elements rows;
    rows.push_back(fullLine("CSV review is complete.", uiTitleColor(), uiPanelRightBg()));
    rows.push_back(uiDivider());
    rows.push_back(fullLine("DigiKey metadata sync is running in the background.", uiAccentColor(), uiPanelRightBg()));
    rows.push_back(fullLine("You can cancel it; accepted stock changes are already saved locally.", uiMutedColor(), uiPanelRightBg()));
    rows.push_back(uiDivider());
    rows.push_back(fullLine("Progress: " + to_string(import_.syncCompleted) + " / " + to_string(import_.syncTotal) +
                                " rows", uiInfoColor(), uiPanelRightBg()));
    rows.push_back(fullLine("Press C to cancel after the current request finishes.", uiWarnColor(), uiPanelRightBg()));
    auto panel = ftxui::vbox(move(rows)) | ftxui::bgcolor(uiPanelRightBg()) |
                 ftxui::size(ftxui::WIDTH, ftxui::LESS_THAN, max(64, min(screenWidth - 8, 96)));
    return ftxui::vbox({ftxui::filler(), centered(panel), ftxui::filler()});
  }

  if (import_.repeatPrompt) {
    auto self = const_cast<App*>(this);
    ftxui::Elements rows;
    rows.push_back(fullLine("This looks like an order that you have imported already.", uiWarnColor(), uiPanelRightBg()));
    rows.push_back(uiDivider());
    rows.push_back(fullLine(import_.earlierImport, uiTitleColor(), uiPanelRightBg()));
    rows.push_back(fullLine("Importing it again adds its pieces a second time.", uiMutedText(), uiPanelRightBg()));
    const int rest = import_.piecesNotImportedThen;
    ftxui::Elements buttons;
    if (rest > 0) {
      const auto pieces = voiceCount(rest, "piece", "pieces");
      rows.push_back(fullLine(pieces + (rest == 1 ? " was" : " were") + " not imported then.", uiSecondaryText(), uiPanelRightBg()));
      buttons.push_back(target(styledText(" A Add only " + pieces + " ", uiInteractiveColor(), uiRaisedSurfaceBg()), "import.repeat.rest",
                               UiTargetKind::Button, [self] { self->answerRepeatedImport(RepeatedImport::OnlyTheRest); }));
      buttons.push_back(ftxui::text("  "));
    }
    buttons.push_back(target(styledText(" Y Import again ", rest > 0 ? uiSecondaryText() : uiInteractiveColor(), uiRaisedSurfaceBg()),
                             "import.repeat.yes", UiTargetKind::Button, [self] { self->answerRepeatedImport(RepeatedImport::All); }));
    buttons.push_back(ftxui::text("  "));
    buttons.push_back(target(styledText(" Esc Leave it ", uiSecondaryText(), uiRaisedSurfaceBg()), "import.repeat.no",
                             UiTargetKind::Button, [self] { self->answerRepeatedImport(RepeatedImport::None); }));
    rows.push_back(uiDivider());
    rows.push_back(ftxui::hbox(move(buttons)));
    auto question = ftxui::vbox(move(rows)) | ftxui::bgcolor(uiPanelRightBg()) |
                    ftxui::size(ftxui::WIDTH, ftxui::LESS_THAN, max(64, min(screenWidth - 8, 96)));
    return ftxui::vbox({ftxui::filler(), centered(question), ftxui::filler()});
  }

  if (import_.syncPrompt) {
    auto self = const_cast<App*>(this);
    ftxui::Elements promptRows;
    promptRows.push_back(fullLine("CSV review is complete.", uiTitleColor(), uiPanelRightBg()));
    promptRows.push_back(uiDivider());
    if (import_.syncHasRun) {
      promptRows.push_back(fullLine("DigiKey metadata sync finished.", uiAccentColor(), uiPanelRightBg()));
      promptRows.push_back(fullLine(import_.syncFailedItemIds.empty()
                                        ? "All accepted rows were enriched."
                                        : "Some rows could not be enriched; retry them or finish the import.",
                                    import_.syncFailedItemIds.empty() ? uiSuccessColor() : uiWarnColor(),
                                    uiPanelRightBg()));
    } else {
      promptRows.push_back(fullLine("Sync accepted parts with DigiKey API?", uiAccentColor(), uiPanelRightBg()));
      promptRows.push_back(fullLine("Highly recommended: this fills datasheets, product links, categories, and parameters.",
                                    uiMutedText(), uiPanelRightBg()));
    }
    promptRows.push_back(uiDivider());
    if (import_.syncHasRun) {
      ftxui::Elements actions;
      if (!import_.syncFailedItemIds.empty()) {
        actions.push_back(target(styledText(" Retry failed rows ", uiInteractiveColor(), uiRaisedSurfaceBg()),
                                 "import.sync.retry", UiTargetKind::Button,
                                 [self] { self->retryImportSync(); }));
        actions.push_back(ftxui::text("  "));
      }
      actions.push_back(target(styledText(" Finish import ", uiSecondaryText(), uiRaisedSurfaceBg()), "import.sync.finish",
                               UiTargetKind::Button, [self] { self->finishCsvImport(false); }));
      promptRows.push_back(ftxui::hbox(move(actions)));
    } else {
      promptRows.push_back(ftxui::hbox({
          target(styledText(" Sync with DigiKey ", uiInteractiveColor(), uiRaisedSurfaceBg()), "import.sync.yes",
                 UiTargetKind::Button, [self] { self->finishCsvImport(true); }),
          ftxui::text("  "),
          target(styledText(" Finish without sync ", uiSecondaryText(), uiRaisedSurfaceBg()), "import.sync.no",
                 UiTargetKind::Button, [self] { self->finishCsvImport(false); }),
      }));
    }
    promptRows.push_back(uiDivider());
    promptRows.push_back(fullLine(importCompletionMessage(), uiInfoColor(), uiPanelRightBg()));

    auto prompt = panel("DigiKey metadata sync", move(promptRows), uiAccentColor(), uiAccentColor()) |
                  ftxui::bgcolor(uiPanelRightBg()) |
                  ftxui::size(ftxui::WIDTH, ftxui::LESS_THAN, max(64, min(screenWidth - 8, 96)));
    return ftxui::vbox({
        ftxui::filler(),
        centered(prompt),
        ftxui::filler(),
    });
  }

  if (import_.commitPending) {
    auto self = const_cast<App*>(this);
    ftxui::Elements rows;
    rows.push_back(fullLine("CSV import is staged but not saved.", uiWarnColor(), uiPanelRightBg()));
    rows.push_back(uiDivider());
    rows.push_back(fullLine("The commit did not finish; the staged session is retained.", uiTitleColor(), uiPanelRightBg()));
    rows.push_back(fullLine("Press R to retry the save, or Q to discard the entire import.", uiMutedColor(),
                            uiPanelRightBg()));
    rows.push_back(uiDivider());
    rows.push_back(ftxui::hbox({
        target(styledText(" Retry save ", uiInteractiveColor(), uiRaisedSurfaceBg()), "import.retry",
               UiTargetKind::Button, [self] { self->finishImportReview(); }),
        ftxui::text("  "),
        target(styledText(" Cancel import ", uiSecondaryText(), uiRaisedSurfaceBg()), "import.cancel",
               UiTargetKind::Button, [self] { self->leaveCancelledImport(); }),
    }));
    auto panel = ftxui::vbox(move(rows)) | ftxui::bgcolor(uiPanelRightBg()) |
                 ftxui::size(ftxui::WIDTH, ftxui::LESS_THAN, max(64, min(screenWidth - 8, 96)));
    return ftxui::vbox({ftxui::filler(), centered(panel), ftxui::filler()});
  }

  if (import_.candidates.empty()) {
    auto self = const_cast<App*>(this);
    auto choose = target(styledText(" Choose CSV file  i ", uiInteractiveColor(), uiRaisedSurfaceBg()),
                         "import.choose", UiTargetKind::Button, [self] { self->beginCsvImport(); });
    return ftxui::vbox({
        ftxui::filler(),
        centered(uiHeaderText("Import components", uiPrimaryText())),
        centered(styledText("DigiKey order CSV or BOM export", uiInfoColor())),
        ftxui::text(""),
        centered(choose),
        ftxui::text(""),
        centered(styledText("The format is detected automatically", uiMutedText())),
        ftxui::filler(),
    });
  }

  const int detailOuterWidth = clamp(screenWidth / 3, 42, 58);
  const int listOuterWidth = max(42, screenWidth - detailOuterWidth - 1);
  const int listInnerWidth = max(20, listOuterWidth - 2);
  // Cells end at a " | " divider, so they keep no blank cells of their own. Qty follows Mfr Part instead of
  // sitting at the far edge of the list.
  TableColumn statusColumn{0, 7, false, 0}, partColumn{0, 16, false, 0}, manufacturerColumn{0, 10, false, 0},
      skuColumn{0, 12, true, 0}, qtyColumn{0, 4};
  statusColumn.fit("Status");
  partColumn.fit("Part");
  manufacturerColumn.fit("Manufacturer");
  skuColumn.fit("Mfr Part");
  qtyColumn.fit("Qty");
  for (const auto& candidate : import_.candidates) {
    statusColumn.fit(importStatusLabel(candidate));
    partColumn.fit(candidate.item.partName);
    manufacturerColumn.fit(candidate.item.manufacturer);
    skuColumn.fit(candidate.item.sku);
    qtyColumn.fit(to_string(candidate.item.quantity));
  }
  // Four dividers.
  const auto widths = fitColumns({statusColumn, partColumn, manufacturerColumn, skuColumn, qtyColumn}, listInnerWidth - 12);
  const int statusWidth = widths[0];
  const int partWidth = widths[1];
  const int manufacturerWidth = widths[2];
  const int skuWidth = widths[3];
  const int qtyWidth = widths[4];

  ftxui::Elements listRows;
  listRows.push_back(ftxui::hbox({
      fixedCell("Status", statusWidth, uiMutedColor()),
      styledText(" | ", uiDimColor()),
      fixedCell("Part", partWidth, uiMutedColor()),
      styledText(" | ", uiDimColor()),
      fixedCell("Manufacturer", manufacturerWidth, uiMutedColor()),
      styledText(" | ", uiDimColor()),
      fixedCell("Mfr Part", skuWidth, uiMutedColor()),
      styledText(" | ", uiDimColor()),
      fixedCell("Qty", qtyWidth, uiMutedColor(), true),
      ftxui::filler(),
  }) | ftxui::bgcolor(uiPanelLeftBg()));

  if (import_.candidates.empty()) {
    listRows.push_back(fullLine("No import rows waiting for review.", uiMutedColor(), uiPanelLeftBg()));
  } else {
    for (size_t index = 0; index < import_.candidates.size(); ++index) {
      const auto& candidate = import_.candidates[index];
      const bool selected = index == import_.selection;
      const auto bg = selected ? uiSelectionBg() : uiSurfaceBg();
      const auto fg = selected ? uiTitleColor() : uiPrimaryText();
      auto row = ftxui::hbox({
          fixedCell(importStatusLabel(candidate), statusWidth, importStatusColor(candidate)),
          styledText(" | ", uiDimColor()),
          fixedCell(candidate.item.partName, partWidth, fg),
          styledText(" | ", uiDimColor()),
          fixedCell(candidate.item.manufacturer, manufacturerWidth, selected ? uiTitleColor() : uiLabelColor()),
          styledText(" | ", uiDimColor()),
          fixedCell(candidate.item.sku, skuWidth, selected ? uiTitleColor() : uiSecondaryText()),
          styledText(" | ", uiDimColor()),
          fixedCell(to_string(candidate.item.quantity), qtyWidth, uiSuccessColor(), true),
          ftxui::filler(),
      }) | ftxui::bgcolor(bg);
      if (selected) {
        row = row | ftxui::select;
      }
      auto self = const_cast<App*>(this);
      listRows.push_back(target(row, "import.row." + to_string(index), UiTargetKind::Row, [self, index] {
        self->import_.selection = index;
        self->dirty_ = true;
      }));
    }
  }

  ftxui::Elements detailRows;
  ftxui::Element detailActions;
  auto self = const_cast<App*>(this);
  if (const auto* candidate = currentImportCandidate()) {
    detailActions = ftxui::hbox({
        target(styledText(" Accept ", uiInteractiveColor(), uiRaisedSurfaceBg()), "import.accept", UiTargetKind::Button,
               [self] { self->acceptImportCandidate(); }),
        ftxui::text("  "),
        target(styledText(" Edit ", uiInteractiveColor(), uiRaisedSurfaceBg()), "import.edit", UiTargetKind::Button,
               [self] { self->beginEditImportCandidate(); }),
        ftxui::text("  "),
        target(styledText(" Skip ", uiSecondaryText(), uiRaisedSurfaceBg()), "import.skip", UiTargetKind::Button,
               [self] { self->skipImportCandidate(); }),
        ftxui::filler(),
    });
    detailRows.push_back(ftxui::separator() | ftxui::color(uiDividerColor()));
    detailRows.push_back(fullLine(candidate->hasConflict ? "Conflict guidance" : "New item preview",
                                  candidate->hasConflict ? uiWarnColor() : uiAccentColor(), uiPanelRightBg()));
    if (candidate->hasConflict) {
      detailRows.push_back(fullLine("Matched field: " + candidate->matchedField, uiWarnColor(), uiPanelRightBg()));
      detailRows.push_back(fullLine("Existing: " + candidate->existingPartName, uiTitleColor(), uiPanelRightBg()));
      detailRows.push_back(ftxui::hbox({
          styledText(" Existing qty", uiMutedColor()),
          ftxui::filler(),
          styledText(to_string(candidate->existingQuantity), uiPrimaryText()),
          ftxui::text(" "),
      }) | ftxui::bgcolor(uiPanelRightBg()));
      detailRows.push_back(ftxui::hbox({
          styledText(" Incoming qty", uiMutedColor()),
          ftxui::filler(),
          styledText(to_string(candidate->item.quantity), uiSuccessColor()),
          ftxui::text(" "),
      }) | ftxui::bgcolor(uiPanelRightBg()));
      const auto mergedQuantity = min<long long>(numeric_limits<int>::max(),
                                                 static_cast<long long>(candidate->existingQuantity) +
                                                     candidate->item.quantity);
      detailRows.push_back(ftxui::hbox({
          styledText(" After Enter: qty", uiMutedColor()),
          ftxui::filler(),
          styledText(to_string(mergedQuantity), uiAccentColor()),
          ftxui::text(" "),
      }) | ftxui::bgcolor(uiPanelRightBg()));
      detailRows.push_back(uiDivider());
    }

    for (const auto& field : detailCoreFields(candidate->item)) {
      detailRows.push_back(detailFieldLine(field, detailOuterWidth - 4));
    }
    if (candidate->backordered > 0) {
      detailRows.push_back(fullLine(to_string(candidate->backordered) + " more on backorder, left out", uiWarnColor(), uiPanelRightBg()));
    }
    detailRows.push_back(uiDivider());
    detailRows.push_back(fullLine("DigiKey: " + renderUrl(candidate->item.digikeyPartNumber), uiLinkColor(), uiPanelRightBg()));
    detailRows.push_back(fullLine("Product: " + renderUrl(candidate->item.productUrl), uiLinkColor(), uiPanelRightBg()));
    detailRows.push_back(fullLine("Source row: " + to_string(candidate->sourceRow), uiMutedColor(), uiPanelRightBg()));
    detailRows.push_back(uiDivider());
    detailRows.push_back(fullLine("Enter accept   e edit   Backspace skip", uiDimColor(), uiPanelRightBg()));
  } else {
    detailRows.push_back(fullLine("Review complete.", uiAccentColor(), uiPanelRightBg()));
  }

  auto listBody = ftxui::vbox(move(listRows)) | ftxui::yframe | ftxui::vscroll_indicator |
                  ftxui::bgcolor(uiSurfaceBg()) | ftxui::flex;
  auto listPanel = ftxui::vbox({
                       fullLine("CSV rows  " + to_string(import_.candidates.size()), uiSecondaryText(), uiSurfaceBg()),
                       move(listBody),
                   }) |
                   ftxui::bgcolor(uiSurfaceBg()) |
                   ftxui::size(ftxui::WIDTH, ftxui::EQUAL, listOuterWidth) | ftxui::flex;

  auto detailBody = ftxui::vbox(move(detailRows)) | ftxui::yframe | ftxui::vscroll_indicator |
                    ftxui::bgcolor(uiSurfaceBg()) | ftxui::flex;
  ftxui::Elements detailPanelRows;
  detailPanelRows.push_back(fullLine("Import detail", uiSecondaryText(), uiSurfaceBg()));
  if (detailActions) {
    detailPanelRows.push_back(move(detailActions));
  }
  detailPanelRows.push_back(move(detailBody));
  auto detailPanel = ftxui::vbox(move(detailPanelRows)) | ftxui::bgcolor(uiSurfaceBg()) |
                     ftxui::size(ftxui::WIDTH, ftxui::EQUAL, detailOuterWidth) | ftxui::flex;

  return ftxui::hbox({
      listPanel,
      ftxui::separator() | ftxui::color(uiDimColor()),
      detailPanel,
  });
}

void App::handleImportCsvKey(const KeyEvent& key) {
  if (importSyncRunning_) {
    if (key.type == KeyType::Escape ||
        (key.type == KeyType::Character && asciiToLower(static_cast<unsigned char>(key.ch)) == 'c')) {
      if (importSyncCancelFlag_) importSyncCancelFlag_->store(true);
      importSyncCancelRequested_ = true;
      setMessage("Cancelling after the current DigiKey request", 4);
    }
    return;
  }

  if (import_.repeatPrompt) {
    const auto ch = key.type == KeyType::Character ? asciiToLower(static_cast<unsigned char>(key.ch)) : 0;
    if (ch == 'y') answerRepeatedImport(RepeatedImport::All);
    else if (ch == 'a' && import_.piecesNotImportedThen > 0) answerRepeatedImport(RepeatedImport::OnlyTheRest);
    else if (ch == 'n' || key.type == KeyType::Escape) answerRepeatedImport(RepeatedImport::None);
    return;
  }

  if (import_.syncPrompt) {
    if (import_.syncHasRun) {
      if (key.type == KeyType::Enter || key.type == KeyType::Escape) {
        finishCsvImport(false);
      }
      return;
    }
    if (key.type == KeyType::Enter) {
      finishCsvImport(true);
      return;
    }
    if (key.type == KeyType::Escape) {
      finishCsvImport(false);
      return;
    }
    if (key.type == KeyType::Character) {
      const auto ch = asciiToLower(static_cast<unsigned char>(key.ch));
      if (ch == 'y') {
        finishCsvImport(true);
      } else if (ch == 'n') {
        finishCsvImport(false);
      }
    }
    return;
  }

  if (import_.commitPending) {
    if (key.type == KeyType::Character && key.ch == 'R') {
      finishImportReview();
    } else if (key.type == KeyType::Character && (key.ch == 'q' || key.ch == 'Q')) {
      leaveCancelledImport();
    }
    return;
  }

  if (!import_.stageActive) {
    if (key.type == KeyType::Enter || (key.type == KeyType::Character && (key.ch == 'i' || key.ch == 'I'))) beginCsvImport();
    else if (key.type == KeyType::Escape) changePage(Page::Stock);
    return;
  }

  if (key.type == KeyType::Character) {
    const auto ch = asciiToLower(static_cast<unsigned char>(key.ch));
    switch (ch) {
      case 'j':
        moveImportSelection(1);
        break;
      case 'k':
        moveImportSelection(-1);
        break;
      case 'e':
        beginEditImportCandidate();
        break;
      case 'q':
        requestImportDiscard();
        break;
      default:
        break;
    }
    return;
  }

  if (key.type == KeyType::Up) {
    moveImportSelection(-1);
  } else if (key.type == KeyType::Down) {
    moveImportSelection(1);
  } else if (key.type == KeyType::PageUp) {
    moveImportSelection(-10);
  } else if (key.type == KeyType::PageDown) {
    moveImportSelection(10);
  } else if (key.type == KeyType::Home) {
    import_.selection = 0;
    dirty_ = true;
  } else if (key.type == KeyType::End) {
    if (!import_.candidates.empty()) {
      import_.selection = import_.candidates.size() - 1;
      dirty_ = true;
    }
  } else if (key.type == KeyType::Enter) {
    acceptImportCandidate();
  } else if (key.type == KeyType::Backspace) {
    skipImportCandidate();
  } else if (key.type == KeyType::Escape) {
    requestImportDiscard();
  }
}

void App::answerRepeatedImport(RepeatedImport answer) {
  import_.repeatPrompt = false;
  dirty_ = true;
  if (answer == RepeatedImport::None) leaveCancelledImport();
  if (answer == RepeatedImport::OnlyTheRest) import_.candidates = move(import_.notImportedThen);
}

// Reviewed rows exist only in memory until the import finishes, so leaving asks once first.
bool App::confirmImportDiscard() {
  const int reviewed = import_.createdCount + import_.mergedCount + import_.skippedCount;
  const bool needsConfirmation = import_.stageActive && !import_.commitPending && reviewed > 0;
  if (confirm_guard::confirmed(time(nullptr), import_.discardArmedUntil, 6, needsConfirmation)) return true;
  setMessage("Leaving discards " + to_string(reviewed) + " reviewed " + (reviewed == 1 ? "row" : "rows") +
                 ". Press Esc or q again to discard, or keep reviewing.",
             6, UiMessageSeverity::Warning);
  return false;
}

void App::requestImportDiscard() {
  if (!confirmImportDiscard()) return;
  leaveCancelledImport();
}

}  // namespace inventatory
