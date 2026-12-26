// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"

#include "core/storage/PrivateFiles.h"
#include "core/vendor/VendorRateLimits.h"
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
    inventoryRecoveryDetail_ = "Inventatory could not inspect its application settings: " + settingsPath_.u8string();
    persistenceError_ = inventoryRecoveryDetail_ + ". The existing workspace was not changed.";
  } else if (settingsFileExists && !loadedSettings) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ = "Inventatory could not read its application settings and cannot verify the data location";
    persistenceError_ = inventoryRecoveryDetail_ + ". The existing workspace was not changed.";
  }
  applyUiAppearance(settings_.appearance);
  if (loadedSettings && !settings_.dataDirectory.empty()) {
    // Relative paths resolve against the working directory, so the app and service could differ.
    if (!settings_.dataDirectory.is_absolute()) {
      inventoryRecoveryRequired_ = true;
#ifdef _WIN32
      inventoryRecoveryDetail_ = "The configured inventory folder is not an absolute path";
#else
      inventoryRecoveryDetail_ = "The configured Linux inventory folder is not an absolute path";
#endif
      persistenceError_ = inventoryRecoveryDetail_ + ". Choose the folder containing your inventory.";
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
      inventoryRecoveryDetail_ = "The configured inventory folder is empty";
      persistenceError_ = inventoryRecoveryDetail_ + ". Choose the folder containing your inventory.";
    }
    settings_.dataDirectory = dataPath_;
  }
  string restoreRecoveryNotice;
  if (!recoverInventatoryRestore(dataPath_, settingsPath_, restoreRecoveryNotice)) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ = restoreRecoveryNotice.empty()
                                   ? "An interrupted restore could not be recovered safely"
                                   : restoreRecoveryNotice;
  }
  // A rollback puts the settings file back too. Saving the ones loaded above would undo that.
  AppSettings settingsAfterRecovery;
  if (!restoreRecoveryNotice.empty() && loadAppSettings(settingsPath_, settingsAfterRecovery)) {
    settings_ = settingsAfterRecovery;
  }
  // Once the setup is done there was an inventory here. A new one in its place would look like lost data.
  if (!inventoryRecoveryRequired_) {
    const auto trouble = folderTrouble(dataPath_);
    const bool mayBeNew = trouble == FolderTrouble::Missing || trouble == FolderTrouble::NoInventory;
    if (!mayBeNew || settings_.completedOnboardingVersion > 0) lockForFolder(trouble);
  }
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
      (quickLabelsError ||
       (quickLabelsFileExists &&
        !loadQuickLabels(quickLabelsPath_, settings_.quickLabelPresets, settings_.quickLabelRevision)))) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ = "Inventatory could not read Quick Labels settings: " + quickLabelsPath_.u8string() +
                               ". The original file was preserved.";
    persistenceError_ = inventoryRecoveryDetail_;
  }
  settingsDraft_ = settings_;
  autoPrintScannedLabels_ = settings_.autoPrintScannedLabels;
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
        persistenceError_ = "Could not save initial application settings; they remain in memory.";
        setMessage(persistenceError_ + " Press R to retry.", 6);
      }
    } else {
      setMessage("Settings file is invalid; defaults are in use temporarily. Finish setup or reset it explicitly.", 8);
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
  const bool anotherInteractiveInstanceRunning =
      startInBackground_ && backgroundController_.interactiveInstanceRunning();
  const bool backgroundServiceAlreadyRunning = !startInBackground_ && backgroundController_.backgroundServiceRunning();
  if (!inventoryRecoveryRequired_ && !anotherInteractiveInstanceRunning && !backgroundServiceAlreadyRunning &&
      inventatoryScanConfig_.setupComplete && !inventatoryScanConfig_.token.empty() &&
      !scannerCredentialSavePending_) {
    if (!startScannerServer()) {
      setMessage("Inventatory Scanner R1 service failed to start; terminal still works", 5);
    } else {
      const auto boundAddresses = server_.addresses();
      if (!boundAddresses.empty() && mdnsService_.start(server_.port(), boundAddresses.front())) {
        setMessage("Inventatory Scanner R1 service ready", 5);
      } else {
        setMessage("Inventatory Scanner R1 service ready; network discovery unavailable", 5);
      }
    }
  } else if (!inventoryRecoveryRequired_ &&
             (!inventatoryScanConfig_.setupComplete || inventatoryScanConfig_.token.empty() ||
              scannerCredentialSavePending_)) {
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
