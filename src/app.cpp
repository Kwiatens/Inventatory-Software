// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"

#include "core/storage/PrivateFiles.h"
#include "core/vendor/VendorRateLimits.h"
#include "platform/system/Environment.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/mouser/MouserApi.h"
#include "platform/security/CredentialStore.h"
#include "platform/system/StartupRegistration.h"
#include "platform/system/UpdateService.h"
#include "ui/shared/AppUiShared.h"

#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <utility>

namespace inventatory {

using namespace std;

App::App(bool startInBackground, BackgroundController& backgroundController)
    : backgroundController_(backgroundController),
      startInBackground_(startInBackground),
      dataPath_(discoverInventatoryDataPath()),
      inventoryPath_(dataPath_ / "inventory.db"),
      printerPath_(dataPath_ / "printer.conf"),
      activityPath_(dataPath_ / "activity.tsv"),
      inventatoryScanConfigPath_(dataPath_ / "inventatory_scanner.conf"),
      quickLabelsPath_(dataPath_ / "quick_labels.conf"),
      settingsPath_(appSettingsPath()),
      updateMarkerPath_(appSettingsDirectory() / "update-status.conf"),
      updateNotesPath_(appSettingsDirectory() / "update-notes.md") {
  error_code settingsFileError;
  const bool settingsFileExists = filesystem::exists(settingsPath_, settingsFileError);
  const bool loadedSettings = loadAppSettings(settingsPath_, settings_);
  if (settingsFileError) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ = "The settings can't be read: " + settingsPath_.u8string();
    persistenceError_ = inventoryRecoveryDetail_ + ". Your inventory wasn't changed.";
  } else if (settingsFileExists && !loadedSettings) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ = "The settings can't be read, so Inventatory doesn't know where your inventory is";
    persistenceError_ = inventoryRecoveryDetail_ + ". Your inventory wasn't changed.";
  }
  if (loadedSettings && !settings_.dataDirectory.empty()) {
    // Relative paths resolve against the working directory, so the app and service could differ.
    if (!settings_.dataDirectory.is_absolute()) {
      inventoryRecoveryRequired_ = true;
#ifdef _WIN32
      inventoryRecoveryDetail_ = "The inventory folder in the settings isn't a full path";
#else
      inventoryRecoveryDetail_ = "The Linux inventory folder in the settings isn't a full path";
#endif
      persistenceError_ = inventoryRecoveryDetail_ + ". Choose the folder with your inventory.";
    } else {
      dataPath_ = settings_.dataDirectory;
      inventoryPath_ = dataPath_ / "inventory.db";
      printerPath_ = dataPath_ / "printer.conf";
      activityPath_ = dataPath_ / "activity.tsv";
      inventatoryScanConfigPath_ = dataPath_ / "inventatory_scanner.conf";
      quickLabelsPath_ = dataPath_ / "quick_labels.conf";
    }
  } else {
    if (loadedSettings) {
      inventoryRecoveryRequired_ = true;
      inventoryRecoveryDetail_ = "The settings don't say where your inventory is";
      persistenceError_ = inventoryRecoveryDetail_ + ". Choose the folder with your inventory.";
    }
    settings_.dataDirectory = dataPath_;
  }
  string restoreRecoveryNotice;
  if (!recoverInventatoryRestore(dataPath_, settingsPath_, restoreRecoveryNotice)) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ = restoreRecoveryNotice.empty()
                                   ? "The last restore was cut off and can't be finished"
                                   : "The last restore was cut off and can't be finished: " + restoreRecoveryNotice;
  }
  // A rollback puts the settings file back too. Saving the ones loaded above would undo that.
  AppSettings settingsAfterRecovery;
  if (!restoreRecoveryNotice.empty() && loadAppSettings(settingsPath_, settingsAfterRecovery)) {
    settings_ = std::move(settingsAfterRecovery);
  }
  if (!inventoryRecoveryRequired_) lockIfFolderIsGone();
  closeFolderToOthers(appSettingsDirectory());
  // Only the folder that the app made itself. One that the user chose keeps the access they gave it.
  if (dataPath_ == documentsInventatoryPath()) closeFolderToOthers(dataPath_);
  activateWorkspaceContext(makeInventatoryDataPaths(dataPath_));
  // Vendor request counts live beside the app settings, not in the data directory: they describe
  // this computer's use of the vendors' API keys, not the inventory.
  VendorRateLimits::instance().setStoragePath(appSettingsDirectory() / "vendor-usage.conf");
  error_code quickLabelsError;
  const bool quickLabelsFileExists = filesystem::exists(quickLabelsPath_, quickLabelsError);
  if (!inventoryRecoveryRequired_ &&
      (quickLabelsError || (quickLabelsFileExists && !loadQuickLabels(quickLabelsPath_, settings_.quickLabelPresets,
                                                                      settings_.quickLabelRevision)))) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ = "Your quick labels can't be read: " + quickLabelsPath_.u8string() +
                               ". The file wasn't changed.";
    persistenceError_ = inventoryRecoveryDetail_;
  }
  settingsDraft_ = settings_;
  mouserKeyFromEnvironment_ = mouserKeyFromEnvironment();
  loadInventatoryScanConfig(inventatoryScanConfigPath_, inventatoryScanConfig_);
  if (!inventoryRecoveryRequired_) loadState();
  refreshStoredCredentials();  // After the scanner: a locked keyring is asked about once, for what matters most.
  if (!loadedSettings) {
    settings_.printerQueue = printerService_.configuredPrinter();
    const auto environment = loadDigiKeyConfig();
    settings_.digiKeyClientId = environment.clientId;
    settings_.digiKeyAccountId = environment.accountId;
    settings_.digiKeySite = environment.site;
    settings_.digiKeyLanguage = environment.language;
    settings_.digiKeyCurrency = environment.currency;
    settingsDraft_ = settings_;
    if (!settingsFileExists && !settingsFileError) {
      if (!saveAppSettings(settingsPath_, settings_)) {
        appSettingsSavePending_ = true;
        persistenceError_ = "Your settings aren't saved yet";
        setMessage(persistenceError_ + ". Press R to try again", 6);
      }
    } else {
      setMessage("The settings file is damaged, so Inventatory uses the defaults until you finish the setup", 8);
    }
  } else if (!settings_.printerQueue.empty()) {
    printerService_.setConfiguredPrinter(settings_.printerQueue);
    publishConfiguredPrinter();
    // Queue the slow spooler probe so startup stays responsive. While the inventory is not open it can wait.
    if (!inventoryRecoveryRequired_) refreshPrinterState();
  }
  loadUpdateCompletionMarker();
  // Remove update folders left behind by an interrupted run.
  removeStaleUpdateDownloadDirectories();
  if (onboardingRequired(startInBackground_, loadedSettings, settings_.completedOnboardingVersion) &&
      !inventoryRecoveryRequired_) {
    page_ = Page::Onboarding;
  } else if (updateCompletionPending_ && !startInBackground_ && !inventoryRecoveryRequired_) {
    page_ = Page::Update;
  }
  const bool anotherInteractiveInstanceRunning = startInBackground_ &&
                                                 backgroundController_.interactiveInstanceRunning();
  const bool backgroundServiceAlreadyRunning = !startInBackground_ && backgroundController_.backgroundServiceRunning();
  if (!inventoryRecoveryRequired_ && !anotherInteractiveInstanceRunning && !backgroundServiceAlreadyRunning &&
      inventatoryScanConfig_.setupComplete && !inventatoryScanConfig_.token.empty() && !scannerCredentialSavePending_) {
    if (!startScannerServer()) {
      setMessage("The scanner can't connect right now. Everything else works", 5);
    } else {
      const auto boundAddresses = server_.addresses();
      if (!boundAddresses.empty() && mdnsService_.start(server_.port(), boundAddresses.front())) {
        setMessage("Ready for the scanner", 5);
      } else {
        setMessage("Ready for the scanner, but it may not find this computer by itself", 5);
      }
    }
  } else if (!inventoryRecoveryRequired_ && (!inventatoryScanConfig_.setupComplete ||
                                             inventatoryScanConfig_.token.empty() || scannerCredentialSavePending_)) {
    reportScannerServiceOff();
  }
  // Last, so that nothing about the scanner covers it.
  if (!inventoryRecoveryRequired_ && !restoreRecoveryNotice.empty()) {
    setMessage(restoreRecoveryNotice, 8, UiMessageSeverity::Warning);
  }
  // Not during the first setup: the user has not seen yet that the check can be turned off.
  if (page_ != Page::Onboarding) beginUpdateCheckIfDue();
}

}  // namespace inventatory
