// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Credentials form for DigiKey, TME and Mouser.

#include "App.h"

#include "core/text/SecretText.h"
#include "ui/shared/AppUiShared.h"

#include <string>
#include <vector>

namespace inventatory {

using namespace std;

namespace {

struct SetupVendorInfo {
  const char* name;
  const char* setting;    // its id on the settings page
  vector<bool> isSecret;  // one for each field
};

// The index is the App::VendorSetupVendor value: DigiKey, TME, Mouser. GuidePage.cpp has the words for the fields.
const SetupVendorInfo& setupInfo(int vendor) {
  static const SetupVendorInfo kVendors[] = {{"DigiKey", "digikey", {false, true, false}},
                                             {"TME", "tme", {true, true}},
                                             {"Mouser", "mouser", {true}}};
  return kVendors[vendor];
}

}  // namespace

void App::openVendorSetup(VendorSetupVendor vendor) {
  vendorSetupVendor_ = vendor;
  vendorSetupStep_ = 0;
  changePage(Page::VendorSetup);
  settingsDraft_ = settings_;
  clearStagedVendorCredentials();
  wipeSecret(inputBuffer_);
}

void App::handleVendorSetupKey(const KeyEvent& key) {
  const auto vendor = vendorSetupVendor_;
  const auto& info = setupInfo(static_cast<int>(vendor));
  const int fieldCount = static_cast<int>(info.isSecret.size());
  const auto leave = [this, &info] {
    changePage(Page::Settings);
    openSettingRow(info.setting);
  };

  if (key.type == KeyType::Escape) {
    settingsDraft_ = settings_;
    clearStagedVendorCredentials();
    wipeSecret(inputBuffer_);
    leave();
    return;
  }

  const bool typing = vendorSetupStep_ >= 1 && vendorSetupStep_ <= fieldCount;
  if (typing) {
    if (key.type == KeyType::Character) {
      if (exchange(ui_.lineChosen, false)) wipeSecret(inputBuffer_);
      appendKeyText(inputBuffer_, key);
      dirty_ = true;
      return;
    }
    if (key.type == KeyType::Backspace) {
      if (exchange(ui_.lineChosen, false)) wipeSecret(inputBuffer_);
      else if (!inputBuffer_.empty()) eraseLastCharacter(inputBuffer_);
      dirty_ = true;
      return;
    }
  }
  if (vendorSetupStep_ == 0 && key.type == KeyType::Character && (key.ch == 'h' || key.ch == 'H')) {
    openHelp("vendors");
    dirty_ = true;
    return;
  }
  if (key.type != KeyType::Enter) return;

  if (vendorSetupStep_ == 0) {
    vendorSetupStep_ = 1;
  } else if (typing) {
    if (!commitVendorCredentialField(vendor, vendorSetupStep_ - 1)) return;  // Rejected: stay on the step
    wipeSecret(inputBuffer_);
    ++vendorSetupStep_;
  } else {
    if (vendor == VendorSetupVendor::DigiKey) settingsDraft_.digiKeyEnabled = true;
    if (vendor == VendorSetupVendor::Tme) settingsDraft_.tmeEnabled = true;
    if (vendor == VendorSetupVendor::Mouser) settingsDraft_.mouserEnabled = true;
    if (!saveSettingsDraft()) return;
    leave();
    sayDone(string(info.name) + " is set up", false);
    // A wrong key looks the same as a right one until somebody asks the store.
    testSavedKey(vendor);
    return;
  }
  // Prefill the next plain field with what is stored; secrets always start empty.
  if (vendorSetupStep_ >= 1 && vendorSetupStep_ <= fieldCount &&
      !info.isSecret[static_cast<size_t>(vendorSetupStep_ - 1)]) {
    inputBuffer_ = vendor == VendorSetupVendor::DigiKey && vendorSetupStep_ == 1 ? settingsDraft_.digiKeyClientId
                                                                                 : settingsDraft_.digiKeyAccountId;
  } else {
    inputBuffer_.clear();
  }
  ui_.lineChosen = !inputBuffer_.empty();
  dirty_ = true;
}

}  // namespace inventatory
