// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "core/text/SecretText.h"
#include "ui/pages/settings/SettingsPagePrivate.h"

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
using namespace settings_page_detail;

string App::settingsCategoryName(SettingsCategory category) const {
  switch (category) {
    case SettingsCategory::General: return "General";
    case SettingsCategory::Updates: return "Updates";
    case SettingsCategory::Appearance: return "Appearance";
    case SettingsCategory::Printer: return "Printer";
    case SettingsCategory::QuickLabels: return "Quick Labels";
    case SettingsCategory::InventatoryScan: return "Inventatory Scan";
    case SettingsCategory::Vendors: return "Vendors";
  }
  return {};
}

void App::openSettings(SettingsCategory category) {
  hideVendorKeys();
  settingsCategory_ = category;
  settingsDraft_ = settings_;
  settingsDraft_.printerQueue = printerService_.configuredPrinter();
  settingsDirty_ = false;
  settingsEditingField_ = false;
  appearancePickerOpen_ = false;
  clearStagedVendorCredentials();
  wipeSecret(bleWifiPassword_);
  refreshStoredCredentials();
  inputBuffer_.clear();
  applyUiAppearance(settings_.appearance);
  changePage(Page::Settings);
  selectSettingsCategory(category);
  if (!look_.on) return;
  refreshPrinterState();
  refreshDeviceEventRecords();
  openLookSetting(category == SettingsCategory::Printer           ? "printer"
                  : category == SettingsCategory::InventatoryScan ? "scanner"
                  : category == SettingsCategory::Vendors         ? "digikey"
                  : category == SettingsCategory::Updates         ? "version"
                                                                  : string());
}

bool App::settingsDraftHasChanges() const {
  return settingsDraft_.dataDirectory != settings_.dataDirectory ||
         settingsDraft_.printerQueue != settings_.printerQueue ||
         settingsDraft_.autoPrintScannedLabels != settings_.autoPrintScannedLabels ||
         settingsDraft_.backgroundServiceEnabled != settings_.backgroundServiceEnabled ||
         settingsDraft_.backgroundConsentAsked != settings_.backgroundConsentAsked ||
         settingsDraft_.updateChecksEnabled != settings_.updateChecksEnabled ||
         settingsDraft_.deviceServicePort != settings_.deviceServicePort ||
         settingsDraft_.digiKeyClientId != settings_.digiKeyClientId ||
         settingsDraft_.digiKeyAccountId != settings_.digiKeyAccountId ||
         settingsDraft_.digiKeySite != settings_.digiKeySite ||
         settingsDraft_.digiKeyLanguage != settings_.digiKeyLanguage ||
         settingsDraft_.digiKeyCurrency != settings_.digiKeyCurrency ||
         settingsDraft_.tmeCountry != settings_.tmeCountry || settingsDraft_.tmeLanguage != settings_.tmeLanguage ||
         settingsDraft_.tmeCurrency != settings_.tmeCurrency || stagedTmeTokenChanged_ || stagedTmeSecretChanged_ ||
         stagedMouserKeyChanged_ ||
         settingsDraft_.lowStockThreshold != settings_.lowStockThreshold ||
         settingsDraft_.symbolStandard != settings_.symbolStandard ||
         settingsDraft_.quickLabelPresets != settings_.quickLabelPresets ||
         settingsDraft_.appearance != settings_.appearance ||
         settingsDraft_.digiKeyEnabled != settings_.digiKeyEnabled || settingsDraft_.tmeEnabled != settings_.tmeEnabled ||
         settingsDraft_.mouserEnabled != settings_.mouserEnabled || stagedDigiKeySecretChanged_;
}

void App::stageInventatoryFolder(function<void()> staged) {
  filesystem::path selected;
  const auto result = openFolderDialog(selected, "Select Inventatory data folder");
  choosePath(result, selected,
             {PathKind::Folder, "Data folder", "Data folder selection cancelled",
              [this, staged = move(staged)](const filesystem::path& path) {
                settingsDraft_.dataDirectory = path.extension() == ".db" ? path.parent_path() : path;
                settingsDirty_ = settingsDraft_.dataDirectory != settings_.dataDirectory;
                if (folderTrouble(settingsDraft_.dataDirectory) == FolderTrouble::None) {
                  setMessage("Save to open the inventory in that folder", 5);
                } else {
                  setMessage("No inventory in that folder yet. Save to start a new, empty one there", 7,
                             UiMessageSeverity::Warning);
                }
                if (staged) staged();
              },
              {}});
}

bool App::testStagedPrinter() {
  if (printerQueues_.empty() || printerSelection_ >= printerQueues_.size()) {
    setMessage("Select a detected printer first", 3);
    return false;
  }
  settingsDraft_.printerQueue = printerQueues_[printerSelection_].name;
  settingsDirty_ = settingsDraft_.printerQueue != settings_.printerQueue || settingsDirty_;
  if (!enqueuePrinterJob(PrinterJobKind::PrintTest, settingsDraft_.printerQueue)) {
    setMessage("The printer is still busy, try again in a moment", 4);
    return false;
  }
  setMessage("Printing a test label...", 4);
  return false;  // The result is published by the UI tick.
}

bool App::testStagedDigiKey() {
  if (digiKeyTestFuture_.valid()) {
    setMessage("DigiKey test is already running", 3);
    return false;
  }
  DigiKeyConfig config;
  config.clientId = settingsDraft_.digiKeyClientId;
  config.accountId = settingsDraft_.digiKeyAccountId;
  config.site = settingsDraft_.digiKeySite;
  config.language = settingsDraft_.digiKeyLanguage;
  config.currency = settingsDraft_.digiKeyCurrency;
  if (!stagedOrStoredSecret(stagedDigiKeySecretChanged_, stagedDigiKeySecret_, kDigiKeySecretCredentialName, "DigiKey secret",
                            config.clientSecret)) {
    return false;
  }
  if (!config.valid()) {
    setMessage("Client ID and client secret are required", 4);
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
  } else if (stored.status == CredentialReadStatus::Unavailable) {
    setMessage("Secure credential storage is unavailable; the saved " + description + " cannot be read", 5);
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
        result.error = "Connection test failed unexpectedly";
      }
      return result;
    });
  } catch (...) {
    setMessage("Unable to start " + supplier + " test", 4, UiMessageSeverity::Error);
    return false;
  }
  setMessage("Testing " + supplier + " credentials...", 10);
  dirty_ = true;
  return true;
}

void App::finishSupplierTest(future<SupplierTestResult>& testFuture, const string& supplier) {
  if (!testFuture.valid() || testFuture.wait_for(chrono::seconds(0)) != future_status::ready) return;
  const auto result = testFuture.get();
  if (workspaceIsCurrent(result.generation)) {
    setMessage(result.ok ? supplier + " credentials are valid" : supplier + " test failed: " + result.error, 5,
               result.ok ? UiMessageSeverity::Success : UiMessageSeverity::Error);
    dirty_ = true;
  }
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

void App::beginSettingsFieldEdit(int field) {
  if (settingsCategory_ == SettingsCategory::Appearance && appearancePickerOpen_) {
    closeAppearancePicker(true);
  }
  settingsField_ = field;
  settingsEditingField_ = true;
  const auto vendorField = settingsCategory_ == SettingsCategory::Vendors ? vendorFieldRef(field) : VendorFieldRef{};
  switch (settingsCategory_) {
    case SettingsCategory::General:
      inputBuffer_ = field == 0 ? to_string(settingsDraft_.lowStockThreshold) : string();
      break;
    case SettingsCategory::Updates:
      inputBuffer_.clear();
      break;
    case SettingsCategory::Appearance:
      if (field >= 0 && field < static_cast<int>(kAppearanceColorCount)) {
        inputBuffer_ = appearanceColorHex(settingsDraft_.appearance.colors[static_cast<size_t>(field)]);
      } else {
        inputBuffer_.clear();
      }
      break;
    case SettingsCategory::Printer:
      inputBuffer_.clear();
      break;
    case SettingsCategory::QuickLabels: {
      const int customLabelField = static_cast<int>(settingsDraft_.quickLabelPresets.size());
      if (field == customLabelField) {
        inputBuffer_ = wireLabelText_;
      } else if (field >= 0 && field < customLabelField) {
        inputBuffer_ = settingsDraft_.quickLabelPresets[field];
      } else {
        inputBuffer_.clear();
      }
      break;
    }
    case SettingsCategory::InventatoryScan:
      inputBuffer_ = field == 0 ? to_string(settingsDraft_.deviceServicePort) : string();
      break;
    case SettingsCategory::Vendors:
      switch (vendorField.section) {
        case VendorSection::Currency: inputBuffer_ = sharedVendorCurrency(settingsDraft_); break;
        case VendorSection::Region: inputBuffer_ = sharedVendorRegion(settingsDraft_); break;
        default: inputBuffer_.clear(); break;
      }
      break;
  }
  dirty_ = true;
}

void App::commitSettingsFieldEdit() {
  if (!settingsEditingField_) return;
  if (settingsCategory_ == SettingsCategory::QuickLabels &&
      settingsField_ == static_cast<int>(settingsDraft_.quickLabelPresets.size())) {
    wireLabelText_ = trim(inputBuffer_);
    settingsEditingField_ = false;
    settingsDirty_ = settingsDraftHasChanges();
    inputBuffer_.clear();
    dirty_ = true;
    return;
  } else if (settingsCategory_ == SettingsCategory::General) {
    if (settingsField_ == 0) {
      int threshold = 0;
      if (!parseIntegerInRange(trim(inputBuffer_), 1, (numeric_limits<int>::max)(), threshold)) {
        setMessage("Low-stock threshold must be a positive whole number", 4);
        return;
      }
      settingsDraft_.lowStockThreshold = threshold;
    }
  } else if (settingsCategory_ == SettingsCategory::Appearance) {
    if (settingsField_ < 0 || settingsField_ >= static_cast<int>(kAppearanceColorCount)) return;
    uint32_t parsed = 0;
    if (!parseAppearanceColorHex(inputBuffer_, parsed)) {
      setMessage("Use a six-digit color such as #58B9B0", 4);
      return;
    }
    settingsDraft_.appearance.colors[static_cast<size_t>(settingsField_)] = parsed;
    settingsDraft_.appearance.theme = AppearanceTheme::Custom;
    applyUiAppearance(settingsDraft_.appearance);
    settingsDirty_ = settingsDraftHasChanges();
  } else if (settingsCategory_ == SettingsCategory::QuickLabels) {
    const auto preset = trim(inputBuffer_);
    if (preset.empty() || preset.size() > kQuickLabelPresetTextLimit) {
      // The limit counts bytes on the wire and in storage, so accented letters take 2.
      setMessage("Quick labels must be 1 to " + to_string(kQuickLabelPresetTextLimit) +
                     " bytes of text (accented letters use 2)",
                 5);
      return;
    }
    if (settingsField_ >= 0 && settingsField_ < static_cast<int>(settingsDraft_.quickLabelPresets.size())) {
      settingsDraft_.quickLabelPresets[settingsField_] = preset;
    }
  } else if (settingsCategory_ == SettingsCategory::InventatoryScan) {
    if (settingsField_ == 0) {
      int port = 0;
      if (!parseIntegerInRange(trim(inputBuffer_), 1, 65535, port)) {
        setMessage("Device service port must be between 1 and 65535", 4);
        return;
      }
      settingsDraft_.deviceServicePort = static_cast<uint16_t>(port);
    }
  } else if (settingsCategory_ == SettingsCategory::Vendors) {
    const auto ref = vendorFieldRef(settingsField_);
    if (ref.section == VendorSection::Currency) {
      const auto currency = toUpper(trim(inputBuffer_));
      if (!isSupportedVendorCurrency(currency)) {
        setMessage("Currency must be EUR, PLN or USD", 4);
        return;
      }
      setSharedVendorCurrency(settingsDraft_, currency);
    } else if (ref.section == VendorSection::Region) {
      const auto region = toUpper(trim(inputBuffer_));
      if (!isValidVendorRegion(region)) {
        setMessage("Region is a two-letter country code, such as DE or PL", 4);
        return;
      }
      setSharedVendorRegion(settingsDraft_, region);
    }
  }
  settingsEditingField_ = false;
  settingsDirty_ = true;
  inputBuffer_.clear();
  dirty_ = true;
}

// Stages one credential field typed in the vendor setup form. False keeps the form on the step.
bool App::commitVendorCredentialField(VendorSetupVendor vendor, int local) {
  if (vendor == VendorSetupVendor::DigiKey) {
    // Keep the editor open on an over-long value; accepting it would make every save fail.
    const auto tooLong = [this](const char* label, size_t limit, const string& text) {
      if (text.size() <= limit) return false;
      setMessage(string(label) + " must be " + to_string(limit) + " bytes or fewer", 4);
      return true;
    };
    const auto value = trim(inputBuffer_);
    switch (local) {
      case 0:
        if (tooLong("DigiKey client ID", kMaxDigiKeyFieldBytes, value)) return false;
        settingsDraft_.digiKeyClientId = value;
        break;
      case 1:
        if (trim(inputBuffer_).empty()) {
          setMessage("Client secret cannot be empty", 4);
          return false;
        }
        wipeSecret(stagedDigiKeySecret_);
        stagedDigiKeySecret_ = inputBuffer_;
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
      setMessage(string(label) + " must be " + to_string(limit) + " bytes or fewer", 4);
      return true;
    };
    const auto value = trim(inputBuffer_);
    switch (local) {
      case 0:
        if (trim(inputBuffer_).empty()) {
          setMessage("Token cannot be empty", 4);
          return false;
        }
        if (tooLong("TME token", kMaxTmeFieldBytes, inputBuffer_)) return false;
        wipeSecret(stagedTmeToken_);
        stagedTmeToken_ = inputBuffer_;
        stagedTmeTokenChanged_ = true;
        wipeSecret(inputBuffer_);
        break;
      case 1:
        if (trim(inputBuffer_).empty()) {
          setMessage("Application secret cannot be empty", 4);
          return false;
        }
        if (tooLong("TME application secret", kMaxTmeFieldBytes, inputBuffer_)) return false;
        wipeSecret(stagedTmeSecret_);
        stagedTmeSecret_ = inputBuffer_;
        stagedTmeSecretChanged_ = true;
        wipeSecret(inputBuffer_);
        break;
      default: break;
    }
  } else if (vendor == VendorSetupVendor::Mouser) {
    auto key = trim(inputBuffer_);
    if (key.empty()) {
      setMessage("API key cannot be empty", 4);
      return false;
    }
    // An over-long key keeps the editor open.
    if (key.size() > kMaxMouserKeyBytes) {
      setMessage("Mouser API key must be " + to_string(kMaxMouserKeyBytes) + " bytes or fewer", 4);
      return false;
    }
    // Every call rejects such keys, so never stage one.
    if (!MouserConfig{key}.valid()) {
      setMessage("Mouser API key cannot contain spaces or control characters", 4);
      return false;
    }
    wipeSecret(stagedMouserKey_);
    stagedMouserKey_ = move(key);
    stagedMouserKeyChanged_ = true;
    wipeSecret(inputBuffer_);
  }
  return true;
}

void App::resetSelectedAppearanceColor() {
  if (settingsCategory_ != SettingsCategory::Appearance || settingsField_ < 0 ||
      settingsField_ >= static_cast<int>(kAppearanceColorCount)) {
    return;
  }
  // Back to the colour of the built-in theme this palette is closest to.
  settingsDraft_.appearance.colors[static_cast<size_t>(settingsField_)] =
      appearanceThemePalette(appearanceBaseTheme(settingsDraft_.appearance))[static_cast<size_t>(settingsField_)];
  settingsDraft_.appearance.theme = AppearanceTheme::Custom;
  appearancePickerOpen_ = false;
  applyUiAppearance(settingsDraft_.appearance);
  settingsDirty_ = settingsDraftHasChanges();
  dirty_ = true;
  setMessage("Selected color reset; save settings to keep it", 3);
}

void App::setAppearanceTheme(AppearanceTheme theme) {
  if (settingsCategory_ != SettingsCategory::Appearance || theme == AppearanceTheme::Custom) return;
  selectAppearanceTheme(settingsDraft_.appearance, theme);
  appearancePickerOpen_ = false;
  settingsEditingField_ = false;
  applyUiAppearance(settingsDraft_.appearance);
  settingsDirty_ = settingsDraftHasChanges();
  dirty_ = true;
}

void App::toggleAppearanceTheme() {
  setAppearanceTheme(appearanceBaseTheme(settingsDraft_.appearance) == AppearanceTheme::Dark ? AppearanceTheme::Light
                                                                                             : AppearanceTheme::Dark);
}

void App::toggleAppearanceAdvanced() {
  if (settingsCategory_ != SettingsCategory::Appearance) return;
  appearanceAdvancedOpen_ = !appearanceAdvancedOpen_;
  appearancePickerOpen_ = false;
  settingsEditingField_ = false;
  dirty_ = true;
}

void App::openAppearancePicker() {
  if (settingsCategory_ != SettingsCategory::Appearance || settingsField_ < 0 ||
      settingsField_ >= static_cast<int>(kAppearanceColorCount)) {
    return;
  }
  const auto color = settingsDraft_.appearance.colors[static_cast<size_t>(settingsField_)];
  const auto coordinates = pickerCoordinates(color);
  appearancePickerHue_ = coordinates.hue;
  appearancePickerValue_ = coordinates.value;
  appearancePickerOriginalColor_ = color;
  appearancePickerOriginalTheme_ = settingsDraft_.appearance.theme;
  appearancePickerOpen_ = true;
  settingsEditingField_ = false;
  inputBuffer_.clear();
  dirty_ = true;
}

void App::moveAppearancePicker(int hueDelta, int valueDelta) {
  if (!appearancePickerOpen_) return;
  appearancePickerHue_ = (appearancePickerHue_ + hueDelta + kAppearancePickerHueSteps) %
                          kAppearancePickerHueSteps;
  appearancePickerValue_ = clamp(appearancePickerValue_ + valueDelta, 0, kAppearancePickerValueSteps - 1);
  applyAppearancePickerColor();
}

void App::applyAppearancePickerColor() {
  if (!appearancePickerOpen_ || settingsField_ < 0 ||
      settingsField_ >= static_cast<int>(kAppearanceColorCount)) {
    return;
  }
  settingsDraft_.appearance.colors[static_cast<size_t>(settingsField_)] =
      pickerColor(appearancePickerHue_, appearancePickerValue_);
  settingsDraft_.appearance.theme = AppearanceTheme::Custom;
  applyUiAppearance(settingsDraft_.appearance);
  settingsDirty_ = settingsDraftHasChanges();
  dirty_ = true;
}

void App::closeAppearancePicker(bool accept) {
  if (!appearancePickerOpen_) return;
  if (!accept && settingsField_ >= 0 && settingsField_ < static_cast<int>(kAppearanceColorCount)) {
    settingsDraft_.appearance.colors[static_cast<size_t>(settingsField_)] = appearancePickerOriginalColor_;
    settingsDraft_.appearance.theme = appearancePickerOriginalTheme_;
    applyUiAppearance(settingsDraft_.appearance);
    settingsDirty_ = settingsDraftHasChanges();
  }
  appearancePickerOpen_ = false;
  dirty_ = true;
}


void App::cancelSettingsDraft() {
  settingsDraft_ = settings_;
  applyUiAppearance(settings_.appearance);
  settingsDirty_ = false;
  settingsEditingField_ = false;
  appearancePickerOpen_ = false;
  clearStagedVendorCredentials();
  wipeSecret(inputBuffer_);
  setMessage("Settings changes discarded", 3);
}

// Puts the Settings cursor on a vendor's API key row, so its keys act on that vendor.
void App::focusVendorRow(VendorSetupVendor vendor) {
  const int field = vendor == VendorSetupVendor::DigiKey ? kDigiKeyKeyField
                    : vendor == VendorSetupVendor::Tme   ? kTmeKeyField
                                                         : kMouserKeyField;
  settingsRow_ = 0;
  settingsField_ = 0;
  const auto model = settingsPageModel();
  for (size_t index = 0; index < model.rows.size(); ++index) {
    if (model.rows[index].focusable() && model.rows[index].field == field) {
      settingsRow_ = index;
      settingsField_ = field;
      break;
    }
  }
  dirty_ = true;
}

}  // namespace inventatory

namespace inventatory {

void App::hideVendorKeys() {
  for (auto& [label, value] : revealedVendorValues_) wipeSecret(value);
  revealedVendorValues_.clear();
  revealedVendorField_ = -1;
}

// Keys stay Hidden. The first press asks for confirmation; the second, within five seconds, shows them.
void App::requestVendorKeyReveal(int keyField) {
  if (revealedVendorField_ == keyField) {
    hideVendorKeys();
    dirty_ = true;
    return;
  }
  const string id = "reveal-key-" + to_string(keyField);
  const auto now = time(nullptr);
  const char* name = keyField == kDigiKeyKeyField ? "DigiKey" : keyField == kTmeKeyField ? "TME" : "Mouser";
  if (settingsConfirmAction_ != id || now > settingsConfirmUntil_) {
    settingsConfirmAction_ = id;
    settingsConfirmUntil_ = now + 5;
    setMessage(string("Press Enter again to show the ") + name + " key on screen", 5, UiMessageSeverity::Warning);
    return;
  }
  settingsConfirmAction_.clear();
  settingsConfirmUntil_ = 0;
  hideVendorKeys();
  // The credential store can block, so it is read only now, on request.
  if (keyField == kDigiKeyKeyField) {
    auto config = loadDigiKeyConfig();
    revealedVendorValues_ = {{"Client ID", config.clientId}, {"Client secret", config.clientSecret}};
    if (!trim(config.accountId).empty()) revealedVendorValues_.emplace_back("Account ID", config.accountId);
    wipeSecret(config.clientSecret);
  } else if (keyField == kTmeKeyField) {
    auto config = loadTmeConfig();
    revealedVendorValues_ = {{"Token", config.token}, {"Application secret", config.applicationSecret}};
    wipeSecret(config.token);
    wipeSecret(config.applicationSecret);
  } else {
    auto config = loadMouserConfig();
    revealedVendorValues_ = {{"API key", config.apiKey}};
    wipeSecret(config.apiKey);
  }
  for (auto& [label, value] : revealedVendorValues_) {
    if (value.empty()) value = "Unavailable";
  }
  revealedVendorField_ = keyField;
  setMessage(string(name) + " key shown; it hides when you move away", 4);
  dirty_ = true;
}

}  // namespace inventatory
