// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - moving between pages, and what a page lets go of when it is left.

#include "App.h"

#include "ui/shared/AppUiShared.h"

namespace inventatory {

using namespace std;

void App::changePage(Page page) {
  hideVendorKeys();
  // The unsaved-changes prompt is modal and must be answered first, or the draft is stranded.
  // completeSettingsExit() closes it before navigating.
  if (inputMode_ == InputMode::ExitConfirmation) {
    setMessage("Answer the unsaved-changes prompt first: Save, Discard, or Stay", 4, UiMessageSeverity::Warning);
    return;
  }
  if (page != page_ && page_ == Page::Stock && stocktake_.active) {
    setMessage("Finish or cancel the stocktake before leaving Stock", 5);
    return;
  }
  if (page != page_ && page_ == Page::Import && import_.commitPending) {
    setMessage("Import is not saved yet. Press R to retry or Q to cancel it.", 6);
    return;
  }
  if (page != page_ && page_ == Page::Import && import_.stageActive) {
    if (!confirmImportDiscard()) return;
    cancelImportSession();
  }
  if (page != page_ && page_ == Page::Settings && settingsDirty_) {
    pendingPageAfterSettings_ = page;
    exitSavePending_ = false;
    inputMode_ = InputMode::ExitConfirmation;
    setMessage("Unsaved settings: press S to save, D to discard, or Esc to stay", 5);
    return;
  }
  if (page != page_) releasePageState(page_);
  page_ = page;
  inputMode_ = InputMode::None;
  if (page != Page::Stock) {
    closestSearchActive_ = false;
    closestSearchQuery_.clear();
    closestSelectedPosition_ = 0;
  }
  focusedTargetId_.clear();
  cancelDeleteConfirmation();
  cancelRackDeletion();
  if (page != Page::Racks) {
    movingRackItemId_.clear();
    movingRackSource_.clear();
  }
  if (page != Page::Projects) {
    // Leaving the page abandons an unfinished BOM walkthrough.
    projects_.deductPrompt = false;
    if (projects_.view == BomView::Build) {
      projects_.view = BomView::Overview;
      projects_.buildStep = 0;
    }
    projects_.deleteConfirmationProjectId.clear();
    projects_.deleteConfirmationUntil = 0;
  } else if (projects_.analysisValid) {
    // Stock may have changed on another page since the project was last compared with it.
    refreshBomAnalysis();
    if (projects_.view == BomView::Confirm) showBomStepLine();  // its cursor points into the new candidates
  }
  dirty_ = true;
}

// Clears transient state (wizard secrets, Bluetooth discovery, half-edited fields) on every exit.
void App::releasePageState(Page leaving) {
  switch (leaving) {
    case Page::ScanSetup:
      bleProvisioning_.stopDiscovery();
      bleWifiSsid_.clear();
      bleWifiPassword_.assign(bleWifiPassword_.size(), '\0');
      bleWifiPassword_.clear();
      blePairingCode_.clear();
      inputBuffer_.assign(inputBuffer_.size(), '\0');
      inputBuffer_.clear();
      break;
    case Page::VendorSetup:
      settingsDraft_ = settings_;
      settingsDirty_ = false;
      settingsEditingField_ = false;
      stagedDigiKeySecret_.assign(stagedDigiKeySecret_.size(), '\0');
      stagedDigiKeySecret_.clear();
      stagedDigiKeySecretChanged_ = false;
      inputBuffer_.assign(inputBuffer_.size(), '\0');
      inputBuffer_.clear();
      break;
    case Page::Settings:
      if (settingsEditingField_ || appearancePickerOpen_) inputBuffer_.clear();
      settingsEditingField_ = false;
      appearancePickerOpen_ = false;
      break;
    default:
      break;
  }
}

}  // namespace inventatory
