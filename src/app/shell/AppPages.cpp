// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Moving between pages, and what a page lets go of when it is left.

#include "App.h"

#include "core/text/SecretText.h"
#include "ui/shared/AppUiShared.h"

namespace inventatory {

using namespace std;

void App::changePage(Page page) {
  hideVendorKeys();
  if (page != page_ && page_ == Page::Import && import_.stageActive) {
    setMessage("Add the parts first, or press Esc to leave them out", 5, UiMessageSeverity::Warning);
    return;
  }
  if (page != page_) releasePageState(page_);
  page_ = page;
  inputMode_ = InputMode::None;
  if (page != Page::Projects) {
    // Leaving the page abandons an unfinished BOM walkthrough.
    projects_.deductPrompt = false;
    if (projects_.view == BomView::Build) {
      projects_.view = BomView::Overview;
      projects_.buildStep = 0;
    }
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
      wipeSecret(bleWifiPassword_);
      blePairingCode_.clear();
      wipeSecret(inputBuffer_);
      break;
    case Page::VendorSetup:
      settingsDraft_ = settings_;
      clearStagedVendorCredentials();
      wipeSecret(inputBuffer_);
      break;
    default:
      break;
  }
}

}  // namespace inventatory
