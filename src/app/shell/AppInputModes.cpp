// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - Modal prompts: their text and their keys.

#include "App.h"
#include "core/inventory/VendorProvider.h"
#include "core/text/AsciiText.h"

#include "platform/digikey/DigiKeyApi.h"
#include "platform/security/CredentialStore.h"
#include "platform/system/StartupRegistration.h"
#include "platform/system/UpdateService.h"
#include "ui/shared/AppUiShared.h"
#include "ui/shared/NumericPrompt.h"

#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <limits>
#include <utility>

namespace inventatory {

using namespace std;

void App::handleSearchKey(const KeyEvent& key) {
  if (key.type == KeyType::Character) {
    appendKeyText(inputBuffer_, key);
    searchQuery_ = inputBuffer_;
    syncSelectionToFilter();
    dirty_ = true;
    return;
  }

  if (key.type == KeyType::Backspace) {
    if (!inputBuffer_.empty()) {
      eraseLastCharacter(inputBuffer_);
      searchQuery_ = inputBuffer_;
      syncSelectionToFilter();
      dirty_ = true;
    }
    return;
  }

  if (key.type == KeyType::Enter) {
    inputMode_ = InputMode::None;
    syncSelectionToFilter();
    setMessage(searchQuery_.empty() ? "Filter cleared" : "Filter kept", 2);
    return;
  }

  if (key.type == KeyType::Escape) {
    searchQuery_ = searchQueryBeforeEdit_;
    inputBuffer_ = searchQuery_;
    inputMode_ = InputMode::None;
    syncSelectionToFilter();
    setMessage("Search cancelled", 2);
  }
}

void App::handleRackValueKey(const KeyEvent& key) {
  if (key.type == KeyType::Character) {
    appendKeyText(inputBuffer_, key);
    dirty_ = true;
    return;
  }

  if (key.type == KeyType::Backspace) {
    if (!inputBuffer_.empty()) {
      eraseLastCharacter(inputBuffer_);
      dirty_ = true;
    }
    return;
  }

  if (key.type == KeyType::Enter) {
    const auto value = inputBuffer_;
    const auto mode = inputMode_;
    inputBuffer_.clear();
    inputMode_ = InputMode::None;
    switch (mode) {
      case InputMode::RackRename:
        renameSelectedRack(value);
        break;
      case InputMode::RackType:
        changeSelectedRackType(value);
        break;
      case InputMode::RackCreate:
        createRackWithType(value);
        break;
      case InputMode::OrganizerCreate:
        createOrganizerFromInput(value);
        break;
      case InputMode::OrganizerType:
        createPendingOrganizer(value);
        break;
      case InputMode::RackJump:
        jumpToRack(value);
        break;
      case InputMode::RackFilter:
        rackFilter_ = trim(value);
        syncRackSelection();
        setMessage(rackFilter_.empty() ? "Rack filter cleared" : "Rack filter applied", 2);
        break;
      default:
        break;
    }
    return;
  }

  if (key.type == KeyType::Escape) {
    inputBuffer_.clear();
    inputMode_ = InputMode::None;
    setMessage("Rack input cancelled", 2);
  }
}

void App::handleQuantityAdjustKey(const KeyEvent& key) {
  if (key.type == KeyType::Character) {
    if (numeric_prompt::applyDigit(inputBuffer_, key.ch, inputReplaceOnType_, 9U)) dirty_ = true;
    return;
  }
  if (key.type == KeyType::Backspace) {
    numeric_prompt::applyBackspace(inputBuffer_, inputReplaceOnType_);
    dirty_ = true;
    return;
  }
  if (key.type == KeyType::Enter) {
    const auto value = inputBuffer_;
    inputBuffer_.clear();
    inputMode_ = InputMode::None;
    setSelectedQuantityFromInput(value);
    return;
  }
  if (key.type == KeyType::Escape) {
    inputBuffer_.clear();
    inputMode_ = InputMode::None;
    setMessage("Quantity change cancelled", 2);
  }
}

void App::handleExitConfirmationKey(const KeyEvent& key) {
  if (key.type == KeyType::Escape) {
    pendingPageAfterSettings_.reset();
    exitSavePending_ = false;
    inputMode_ = InputMode::None;
    setMessage("Stayed on the current screen", 2);
    return;
  }
  if (key.type != KeyType::Character) return;
  const auto ch = static_cast<char>(asciiToLower(static_cast<unsigned char>(key.ch)));
  if (exitSavePending_) {
    if (ch == 's') {
      retrySaveState();
      if (!hasPendingPersistence()) {
        exitSavePending_ = false;
        inputMode_ = InputMode::None;
        requestUserExit();
      }
    } else if (ch == 'd') {
      exitSavePending_ = false;
      inputMode_ = InputMode::None;
      discardOnExit_ = true;
      running_ = false;
    }
    return;
  }
  if (ch == 's') {
    completeSettingsExit(true);
  } else if (ch == 'd') {
    completeSettingsExit(false);
  }
}

string App::activePrompt() const {
  if (inputMode_ == InputMode::EditValue && fieldMenuIndex_ >= 0 && fieldMenuIndex_ < static_cast<int>(menuOptions_.size())) {
    return menuOptions_[fieldMenuIndex_].label + ": ";
  }
  if (inputMode_ == InputMode::RackRename) return "Rename rack to: ";
  if (inputMode_ == InputMode::RackType) return "Rack type: ";
  if (inputMode_ == InputMode::RackCreate) return "New rack type: ";
  if (inputMode_ == InputMode::OrganizerCreate) return "New organizer, name and size: ";
  if (inputMode_ == InputMode::OrganizerType) return "What goes in " + storagePendingName_ + "? Category, optional: ";
  if (inputMode_ == InputMode::RackJump) return "Go to: ";
  if (inputMode_ == InputMode::RackFilter) return "Rack filter: ";
  if (inputMode_ == InputMode::QuantityAdjust) return "Quantity on hand: ";
  if (inputMode_ == InputMode::StocktakeCount) return "Physical count: ";
  if (inputMode_ == InputMode::BomReceive) return "Received pieces: ";
  if (inputMode_ == InputMode::BomPartSearch) {
    return "Manual search " + vendorDisplayName(projects_.picker.store) + ": ";
  }
  if (inputMode_ == InputMode::HistoryCheckpoint) return "Checkpoint name: ";
  if (inputMode_ == InputMode::PathEntry) return pathPrompt_.label + ": ";
  if (inputMode_ == InputMode::ExitConfirmation) return "S save   D discard   Esc cancel";
  return "";
}

}  // namespace inventatory
