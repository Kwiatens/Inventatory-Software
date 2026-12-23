// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// KiCad BOM project input: pinned list, BOM comparison, Find in racks workflow.

#include "App.h"
#include "core/text/AsciiText.h"

#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace inventatory {

using namespace std;



void App::handleBomProjectKey(const KeyEvent& key) {
  if (projects_.deductPrompt) {
    if (key.type == KeyType::Enter) {
      // Enter walks the racks, so a key repeat lands here. Only the explicit `y` may change stock.
      setMessage("Press y to take these parts out of stock, or n to leave stock as it is", 4);
      return;
    }
    if (key.type == KeyType::Up || (key.type == KeyType::Character && key.ch == 'k')) {
      if (projects_.finishSelection > 0) --projects_.finishSelection;
      dirty_ = true;
    } else if (key.type == KeyType::Down || (key.type == KeyType::Character && key.ch == 'j')) {
      size_t picks = 0;
      for (const auto& stop : bomPickPlan().stops) picks += stop.picks.size();
      if (projects_.finishSelection + 1 < picks) ++projects_.finishSelection;
      dirty_ = true;
    } else if (key.type == KeyType::Escape) {
      // Leaving the finish screen changes nothing; the project stays open.
      projects_.deductPrompt = false;
      projects_.buildStep = 0;
      projects_.commits.clear();
      projects_.commitTaken.clear();
      projects_.view = BomView::Overview;
      dirty_ = true;
    }
    return;  // Registered actions (y, n, +, -, Backspace) are dispatched first.
  }

  if (projects_.view == BomView::Build) {
    if (key.type == KeyType::Enter) {
      advanceBomBuild(1);
    } else if (key.type == KeyType::Backspace || key.type == KeyType::Left) {
      advanceBomBuild(-1);
    } else if (key.type == KeyType::Right) {
      advanceBomBuild(1);
    } else if (key.type == KeyType::Escape) {
      projects_.view = BomView::Overview;
      projects_.buildStep = 0;
      dirty_ = true;
    }
    return;
  }

  // Accelerator keys dispatch from the action registry first; only navigation is handled here.
  if (projects_.view == BomView::List || !projects_.analysisValid) {
    if (key.type == KeyType::Character) {
      const auto ch = asciiToLower(static_cast<unsigned char>(key.ch));
      if (ch == 'j') {
        moveBomSelection(1);
      } else if (ch == 'k') {
        moveBomSelection(-1);
      }
      return;
    }
    if (key.type == KeyType::Up) {
      moveBomSelection(-1);
    } else if (key.type == KeyType::Down) {
      moveBomSelection(1);
    } else if (key.type == KeyType::PageUp) {
      moveBomSelection(-10);
    } else if (key.type == KeyType::PageDown) {
      moveBomSelection(10);
    } else if (key.type == KeyType::Enter) {
      openSelectedBomProject();
    } else if (key.type == KeyType::Escape) {
      changePage(Page::Stock);
    }
    return;
  }

  // The project views: registered actions dispatch first, so only the arrows and Esc land here.
  const bool up = key.type == KeyType::Up || (key.type == KeyType::Character && key.ch == 'k');
  const bool down = key.type == KeyType::Down || (key.type == KeyType::Character && key.ch == 'j');
  if (up || down) {
    moveBomViewSelection(down ? 1 : -1);
  } else if (key.type == KeyType::PageUp || key.type == KeyType::PageDown) {
    moveBomViewSelection(key.type == KeyType::PageDown ? 10 : -10);
  } else if (key.type == KeyType::Character && (key.ch == '=' || key.ch == '_') &&
             (projects_.view == BomView::Overview || projects_.view == BomView::Lines)) {
    // '=' and '_' are the unshifted twins of the registered '+' and '-'.
    adjustBomBoards(key.ch == '=' ? 1 : -1);
  } else if (key.type == KeyType::Escape) {
    if (projects_.view == BomView::Overview) {
      projects_.view = BomView::List;
      dirty_ = true;
    } else {
      openBomOverview();
    }
  }
}

}  // namespace inventatory
