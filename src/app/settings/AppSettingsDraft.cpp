// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "core/text/SecretText.h"
#include "app/settings/SettingsNotice.h"

#include "platform/security/CredentialStore.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/mouser/MouserApi.h"
#include "platform/tme/TmeApi.h"
#include "platform/system/StartupRegistration.h"
#include "core/storage/InventorySqlite.h"
#include "ui/shared/AppUiShared.h"

#include <ftxui/component/screen_interactive.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <string>
#include <utility>
#include <vector>

namespace inventatory {

using namespace std;

void App::openSettings(const string& setting) {
  hideVendorKeys();
  dropSettingDraft();
  clearStagedVendorCredentials();
  wipeSecret(bleWifiPassword_);
  refreshStoredCredentials();
  inputBuffer_.clear();
  changePage(Page::Settings);
  refreshPrinterState();
  refreshDeviceEventRecords();
  openSettingRow(setting);
}

void App::stageInventatoryFolder(function<void()> staged) {
  filesystem::path selected;
  const auto result = openFolderDialog(selected, "Choose the folder of your inventory");
  choosePath(result, selected,
             {PathKind::Folder,
              "Data folder",
              "You are still in the same folder",
              [this, staged = move(staged)](const filesystem::path& path) {
                const auto folder = path.extension() == ".db" ? path.parent_path() : path;
                const auto trouble = folderTrouble(folder);
                if (trouble == FolderTrouble::NoAccess || trouble == FolderTrouble::Unreachable) {
                  setMessage(trouble == FolderTrouble::NoAccess ? "You aren't allowed to open that folder"
                                                                : "That folder doesn't answer",
                             6, UiMessageSeverity::Warning);
                  return;
                }
                settingsDraft_.dataDirectory = folder;
                if (staged) staged();
              },
              {}});
}

bool App::testStagedDigiKey() {
  if (digiKeyTestFuture_.valid()) {
    setMessage("Already testing DigiKey", 3);
    return false;
  }
  DigiKeyConfig config;
  config.clientId = settingsDraft_.digiKeyClientId;
  config.accountId = settingsDraft_.digiKeyAccountId;
  config.site = settingsDraft_.digiKeySite;
  config.language = settingsDraft_.digiKeyLanguage;
  config.currency = settingsDraft_.digiKeyCurrency;
  if (!stagedOrStoredSecret(stagedDigiKeySecretChanged_, stagedDigiKeySecret_, kDigiKeySecretCredentialName,
                            "DigiKey secret", config.clientSecret)) {
    return false;
  }
  if (!config.valid()) {
    setMessage("Add the client ID and client secret first", 4);
    return false;
  }
  return startSupplierTest(digiKeyTestFuture_, "DigiKey", [config](string& error) {
    DigiKeyApiClient client(config);
    return client.testConnection(&error);
  });
}

bool App::stagedOrStoredSecret(bool staged, const string& stagedValue, const string& credentialName,
                               const string& description, string& secret) {
  if (staged) {
    secret = stagedValue;
    return true;
  }
  const auto stored = CredentialStore::lookup(credentialName);
  if (stored.status == CredentialReadStatus::Found && stored.secret.has_value()) {
    secret = *stored.secret;
    keyringRefused_ = false;
  } else if (stored.status == CredentialReadStatus::Unavailable) {
    setMessage("Couldn't read this from the keyring: " + description, 5);
    return false;
  }
  return true;
}

bool App::startSupplierTest(future<SupplierTestResult>& testFuture, const string& supplier,
                            function<bool(string&)> test, function<string(const string&)> exceptionText) {
  const auto context = currentWorkspaceContext();
  const auto generation = context != nullptr ? context->generation : 0;
  try {
    testFuture = async(launch::async, [test = move(test), exceptionText = move(exceptionText), generation] {
      SupplierTestResult result;
      result.generation = generation;
      try {
        result.ok = test(result.error);
      } catch (const exception& e) {
        result.ok = false;
        result.error = exceptionText ? exceptionText(e.what()) : string(e.what());
      } catch (...) {
        result.ok = false;
        result.error = "it gave no reason";
      }
      return result;
    });
  } catch (...) {
    setMessage("Couldn't test " + supplier, 4, UiMessageSeverity::Error);
    return false;
  }
  setMessage("Testing " + supplier, 10);
  dirty_ = true;
  return true;
}

future<App::SupplierTestResult>& App::storeTest(VendorSetupVendor store) {
  return store == VendorSetupVendor::DigiKey ? digiKeyTestFuture_
         : store == VendorSetupVendor::Tme   ? tmeTestFuture_
                                             : mouserTestFuture_;
}

void App::testSavedKey(VendorSetupVendor store) {
  if (storeTest(store).valid()) {
    testAgain_.insert(store);
    return;
  }
  settingsDraft_ = settings_;
  if (store == VendorSetupVendor::DigiKey) testStagedDigiKey();
  if (store == VendorSetupVendor::Tme) testStagedTme();
  if (store == VendorSetupVendor::Mouser) testStagedMouser();
}

void App::finishSupplierTest(VendorSetupVendor store, const string& supplier) {
  auto& test = storeTest(store);
  if (test.valid()) {
    if (test.wait_for(chrono::seconds(0)) != future_status::ready) return;
    const auto result = test.get();
    if (workspaceIsCurrent(result.generation) && testAgain_.count(store) == 0) {
      setMessage(result.ok ? supplier + " works" : supplier + " doesn't work yet: " + result.error, 5,
                 result.ok ? UiMessageSeverity::Success : UiMessageSeverity::Error);
      dirty_ = true;
    }
  }
  // The setup page keeps what the user types in the draft, and the test replaces that.
  if (page_ != Page::VendorSetup && testAgain_.erase(store) > 0) testSavedKey(store);
}

void App::clearStagedVendorCredentials() {
  wipeSecret(stagedDigiKeySecret_);
  wipeSecret(stagedTmeToken_);
  wipeSecret(stagedTmeSecret_);
  wipeSecret(stagedMouserKey_);
  stagedDigiKeySecretChanged_ = false;
  stagedTmeTokenChanged_ = false;
  stagedTmeSecretChanged_ = false;
  stagedMouserKeyChanged_ = false;
}

void App::refreshStoredCredentials() {
  // Every read of a locked keyring asks for its password. Somebody who said no is not asked again for the next key.
  const auto refresh = [this](bool& stored, const char* name) {
    if (!keyringRefused_) {
      const auto lookup = CredentialStore::lookup(name);
      keyringRefused_ = lookup.status == CredentialReadStatus::Unavailable;
      stored = credentialPresence(lookup, stored);
    }
    if (keyringRefused_) stored = CredentialStore::mayHold(name);
  };
  refresh(hasStoredDigiKeySecret_, kDigiKeySecretCredentialName);
  refresh(hasStoredTmeToken_, kTmeTokenCredentialName);
  refresh(hasStoredTmeSecret_, kTmeSecretCredentialName);
  refresh(hasStoredMouserKey_, kMouserApiKeyCredentialName);
}

// Stages one credential field typed in the vendor setup form. False keeps the form on the step.
bool App::commitVendorCredentialField(VendorSetupVendor vendor, int local) {
  if (vendor == VendorSetupVendor::DigiKey) {
    // Keep the editor open on an over-long value; accepting it would make every save fail.
    const auto tooLong = [this](const char* label, size_t limit, const string& text) {
      if (text.size() <= limit) return false;
      setMessage(string(label) + " is too long. It can have up to " + to_string(limit) + " characters", 4);
      return true;
    };
    const auto value = trim(inputBuffer_);
    switch (local) {
      case 0:
        if (value.empty()) {
          setMessage("Type the client ID", 4);
          return false;
        }
        if (tooLong("DigiKey client ID", kMaxDigiKeyFieldBytes, value)) return false;
        settingsDraft_.digiKeyClientId = value;
        break;
      case 1:
        if (trim(inputBuffer_).empty()) {
          setMessage("Type the client secret", 4);
          return false;
        }
        wipeSecret(stagedDigiKeySecret_);
        stagedDigiKeySecret_ = value;
        stagedDigiKeySecretChanged_ = true;
        wipeSecret(inputBuffer_);
        break;
      case 2:
        if (tooLong("DigiKey account ID", kMaxDigiKeyFieldBytes, value)) return false;
        settingsDraft_.digiKeyAccountId = value;
        break;
      default: break;
    }
  } else if (vendor == VendorSetupVendor::Tme) {
    // Over-long values keep the editor open, as for DigiKey.
    const auto tooLong = [this](const char* label, size_t limit, const string& text) {
      if (text.size() <= limit) return false;
      setMessage(string(label) + " is too long. It can have up to " + to_string(limit) + " characters", 4);
      return true;
    };
    const auto value = trim(inputBuffer_);
    switch (local) {
      case 0:
        if (trim(inputBuffer_).empty()) {
          setMessage("Type the token", 4);
          return false;
        }
        if (tooLong("TME token", kMaxTmeFieldBytes, inputBuffer_)) return false;
        wipeSecret(stagedTmeToken_);
        stagedTmeToken_ = value;
        stagedTmeTokenChanged_ = true;
        wipeSecret(inputBuffer_);
        break;
      case 1:
        if (trim(inputBuffer_).empty()) {
          setMessage("Type the application secret", 4);
          return false;
        }
        if (tooLong("TME application secret", kMaxTmeFieldBytes, inputBuffer_)) return false;
        wipeSecret(stagedTmeSecret_);
        stagedTmeSecret_ = value;
        stagedTmeSecretChanged_ = true;
        wipeSecret(inputBuffer_);
        break;
      default: break;
    }
  } else if (vendor == VendorSetupVendor::Mouser) {
    auto key = trim(inputBuffer_);
    if (key.empty()) {
      setMessage("Type the API key", 4);
      return false;
    }
    // Every call rejects such keys, so never stage one.
    if (!MouserConfig{key}.valid()) {
      setMessage("That isn't a Mouser key. It's too long or has spaces in it", 4);
      return false;
    }
    wipeSecret(stagedMouserKey_);
    stagedMouserKey_ = move(key);
    stagedMouserKeyChanged_ = true;
    wipeSecret(inputBuffer_);
  }
  return true;
}

void App::hideVendorKeys() {
  for (auto& [label, value] : revealedVendorValues_) wipeSecret(value);
  revealedVendorValues_.clear();
  revealedVendor_.reset();
}

void App::requestVendorKeyReveal(VendorSetupVendor vendor) {
  if (revealedVendor_ == vendor) {
    hideVendorKeys();
    dirty_ = true;
    return;
  }
  if (!saidYes("reveal-key-" + to_string(static_cast<int>(vendor)))) return;
  const char* name = vendor == VendorSetupVendor::DigiKey ? "DigiKey"
                     : vendor == VendorSetupVendor::Tme   ? "TME"
                                                          : "Mouser";
  hideVendorKeys();
  // The credential store can block, so it is read only now, on request.
  if (vendor == VendorSetupVendor::DigiKey) {
    auto config = loadDigiKeyConfig();
    revealedVendorValues_ = {{"Client ID", config.clientId}, {"Client secret", config.clientSecret}};
    if (!trim(config.accountId).empty()) revealedVendorValues_.emplace_back("Account ID", config.accountId);
    lookAtKeyringAgain(config.clientSecret, kDigiKeySecretCredentialName);
    wipeSecret(config.clientSecret);
  } else if (vendor == VendorSetupVendor::Tme) {
    auto config = loadTmeConfig();
    revealedVendorValues_ = {{"Token", config.token}, {"Application secret", config.applicationSecret}};
    lookAtKeyringAgain(config.token, kTmeTokenCredentialName);
    wipeSecret(config.token);
    wipeSecret(config.applicationSecret);
  } else {
    auto config = loadMouserConfig();
    revealedVendorValues_ = {{"API key", config.apiKey}};
    if (!mouserKeyFromEnvironment_) lookAtKeyringAgain(config.apiKey, kMouserApiKeyCredentialName);
    wipeSecret(config.apiKey);
  }
  for (auto& [label, value] : revealedVendorValues_) {
    if (value.empty()) value = "Unavailable";
  }
  revealedVendor_ = vendor;
  setMessage(string(name) + " keys are on the screen until you move away", 4);
  dirty_ = true;
}

}  // namespace inventatory
