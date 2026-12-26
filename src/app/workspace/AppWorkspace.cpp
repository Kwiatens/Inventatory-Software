// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "app/common/AppActionSupport.h"

#include "import/csv/CsvFormat.h"
#include "core/storage/InventorySqlite.h"
#include "core/transfer/InventoryTransfer.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/security/CredentialStore.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <ctime>
#include <memory>
#include <system_error>
#include <tuple>

namespace inventatory {

using namespace std;
using namespace app_actions;

void App::chooseInventatoryFolder() {
  filesystem::path selectedPath;
  const auto result = openFolderDialog(selectedPath, "Select Inventatory folder");
  choosePath(result, selectedPath, {PathKind::Folder, "Inventatory folder", "Inventatory folder selection cancelled",
                                    [this](const filesystem::path& path) {
                                      keyringRefused_ = false;  // The other folder has a pairing of its own.
                                      openInventatoryFolder(path);
                                    }, {}});
}

bool App::finishRestoreInto(const filesystem::path& folder, string& notice) {
  // The folder that is open now was looked at when the app started, and is in use.
  error_code notThere;
  if (!inventoryRecoveryRequired_ && filesystem::equivalent(folder, dataPath_, notThere)) return true;
  if (!inventatoryRestoreWaits(folder, settingsPath_)) return true;
  const bool finished = recoverInventatoryRestore(folder, settingsPath_, notice);
  // A rollback also puts the settings file back to that day. An app that is open keeps the ones it has.
  AppSettings settingsOnDisk;
  if (!inventoryRecoveryRequired_) {
    appSettingsSavePending_ = !saveAppSettings(settingsPath_, settings_) || appSettingsSavePending_;
  } else if (loadAppSettings(settingsPath_, settingsOnDisk)) {
    settings_ = settingsOnDisk;
  }
  if (!finished) setMessage(notice, 8, UiMessageSeverity::Error);
  return finished;
}

bool App::openInventatoryFolder(const filesystem::path& selectedPath, bool newIsFine) {
  // First: a folder with half a restore in it looks like a backup, or is not there at all.
  string restoreNotice;
  if (!finishRestoreInto(resolveInventoryDatabasePath(selectedPath).parent_path(), restoreNotice)) return false;
  // Use the error_code overloads: the throwing ones would terminate the UI on an unreadable folder.
  error_code manifestError;
  const bool selectedIsBackupBundle = filesystem::exists(selectedPath / "manifest.tsv", manifestError);
  if (manifestError) {
    setMessage(manifestError == errc::permission_denied ? "You are not allowed to open that folder"
                                                        : "That folder cannot be read: " + manifestError.message(),
               6, UiMessageSeverity::Error);
    return false;
  }
  if (selectedIsBackupBundle && inventoryRecoveryRequired_) {
    offerBackup(selectedPath);
    return false;
  }
  if (selectedIsBackupBundle) {
    setMessage("That folder is a backup bundle; use Settings > Restore backup", 6);
    return false;
  }

  const auto selectedInventoryPath = resolveInventoryDatabasePath(selectedPath);
  const auto selectedDataDirectory = selectedInventoryPath.parent_path();
  vector<string> selectedQuickLabels;
  uint32_t selectedQuickLabelRevision = 1;
  error_code selectedQuickLabelsError;
  const auto selectedQuickLabelsPath = quickLabelsPath(selectedDataDirectory);
  const bool selectedQuickLabelsExists = filesystem::exists(selectedQuickLabelsPath, selectedQuickLabelsError);
  if (selectedQuickLabelsError ||
      (selectedQuickLabelsExists &&
       !loadQuickLabels(selectedQuickLabelsPath, selectedQuickLabels, selectedQuickLabelRevision))) {
    setMessage("The selected folder contains unreadable Quick Labels settings", 6);
    return false;
  }
  vector<ActivityEntry> selectedActivities;
  error_code selectedActivityError;
  const auto selectedActivityPath = selectedDataDirectory / "activity.tsv";
  const bool selectedActivityExists = filesystem::exists(selectedActivityPath, selectedActivityError);
  if (selectedActivityError ||
      (selectedActivityExists && !loadActivities(selectedActivityPath, selectedActivities))) {
    setMessage("The selected folder contains unreadable activity history", 6);
    return false;
  }
  error_code selectedPrinterError;
  const auto selectedPrinterPath = selectedDataDirectory / "printer.conf";
  const bool selectedPrinterExists = filesystem::exists(selectedPrinterPath, selectedPrinterError);
  if (selectedPrinterError) {
    setMessage("Unable to inspect the selected printer settings", 6);
    return false;
  }
  if (selectedPrinterExists) {
    LabelPrinterService selectedPrinter;
    if (!selectedPrinter.loadConfig(selectedPrinterPath)) {
      setMessage("The selected folder contains unreadable printer settings", 6);
      return false;
    }
  }
  auto activePaths = InventatoryDataPaths{dataPath_, inventoryPath_, printerPath_, activityPath_, inventatoryScanConfigPath_};
  const auto oldPaths = makeInventatoryDataPaths(dataPath_);
  const auto oldSettings = settings_;
  const auto oldContext = currentWorkspaceContext();
  InventoryStore candidate;
  error_code selectedInventoryError;
  const bool selectedInventoryExists = filesystem::exists(selectedInventoryPath, selectedInventoryError);
  if (selectedInventoryError) {
    setMessage("Unable to inspect the selected inventory database", 6);
    return false;
  }
  if (!selectedInventoryExists && inventoryRecoveryRequired_ && !newIsFine) {
    recoveryQuestion_ = RecoveryQuestion{selectedDataDirectory, {}, -1};
    return false;
  }
  if (selectedInventoryExists) {
    SqliteConnection candidateConnection;
    string candidateValidationError;
    if (!openDatabaseReadOnly(selectedInventoryPath, candidateConnection)) {
      setMessage("The selected folder contains an inventory database Inventatory cannot load", 6);
      return false;
    }
    if (!validateInventoryDatabase(candidateConnection, &candidateValidationError) ||
        !candidate.load(selectedInventoryPath)) {
      setMessage("The selected folder contains an inventory database Inventatory cannot load", 6);
      return false;
    }
  }
  const bool wasLocked = inventoryRecoveryRequired_;
  const auto lockedBy = make_tuple(folderTrouble_, inventoryRecoveryDetail_, persistenceError_);
  const bool serviceWasRunning = server_.running();
  // While the app was locked it did not listen to the scanner. Only one running copy of it does.
  const bool servesScanner =
      serviceWasRunning ||
      (wasLocked && !(startInBackground_ ? backgroundController_.interactiveInstanceRunning()
                                                          : backgroundController_.backgroundServiceRunning()));
  mdnsService_.stop();
  server_.stop();
  stopWorkspaceBoundWork();
  if (wasLocked) {
    activePaths = makeInventatoryDataPaths(selectedInventoryPath.parent_path());
  } else if (!switchInventatoryDataPathsAfterSaving(activePaths, selectedInventoryPath.parent_path(),
                                                     [this] { return saveWhatWaits(); })) {
    if (serviceWasRunning) restartDeviceService();
    setMessage(persistenceError_.empty() ? "Unable to save the current Inventatory data" : persistenceError_, 5);
    return false;
  }
  activePaths.inventory = selectedInventoryPath;
  auto candidateSettings = settings_;
  candidateSettings.dataDirectory = activePaths.dataDirectory;
  // A damaged settings file can be why the app is locked. It stays as it is until the new folder works.
  if (!wasLocked && !saveAppSettings(settingsPath_, candidateSettings)) {
    if (serviceWasRunning) restartDeviceService();
    setMessage("Unable to save the selected data folder path; the previous workspace remains active", 5);
    return false;
  }
  settings_ = candidateSettings;
  settingsDraft_ = settings_;
  activateWorkspaceContext(activePaths);
  inventatoryScanConfig_ = {};
  settings_.quickLabelPresets = move(selectedQuickLabels);
  settings_.quickLabelRevision = selectedQuickLabelRevision;
  settingsDraft_.quickLabelPresets = settings_.quickLabelPresets;
  settingsDraft_.quickLabelRevision = settings_.quickLabelRevision;

  printerQueues_.clear();
  printerCheck_ = {};
  searchQuery_.clear();
  inputBuffer_.clear();
  inputMode_ = InputMode::None;
  page_ = Page::Stock;
  dirty_ = true;

  loadInventatoryScanConfig(inventatoryScanConfigPath_, inventatoryScanConfig_);
  const bool hadScanner = inventatoryScanConfig_.setupComplete;
  loadState();
  if (inventoryRecoveryRequired_) {
    const auto whyNot = folderSaveProblem(dataPath_);
    settings_ = oldSettings;
    settingsDraft_ = oldSettings;
    const bool rollbackSaved = wasLocked || saveAppSettings(settingsPath_, oldSettings);
    if (oldContext != nullptr) activateWorkspaceContext(oldContext->paths);
    else activateWorkspaceContext(oldPaths);
    if (wasLocked) tie(folderTrouble_, inventoryRecoveryDetail_, persistenceError_) = lockedBy;
    else reloadOldFolder();
    if (!rollbackSaved) {
      appSettingsSavePending_ = true;
      persistenceError_ = "Unable to restore the previous application settings; press R to retry saving.";
    }
    if (serviceWasRunning) restartDeviceService();
    setMessage(rollbackSaved ? "That folder cannot be used" + (whyNot.empty() ? string() : ": " + whyNot) + ". Nothing was changed"
                             : "Selected folder failed and previous settings could not be restored; press R to retry saving",
               7, UiMessageSeverity::Error);
    return false;
  }
  folderTrouble_ = FolderTrouble::None;
  recoveryQuestion_.reset();
  if (wasLocked) {
    // The settings may be new ones, because the old file was damaged. Somebody with an inventory has done the setup.
    if (selectedInventoryExists) settings_.completedOnboardingVersion = max(1, settings_.completedOnboardingVersion);
    appSettingsSavePending_ = true;
    savePendingAppSettings();
  }
  if (scannerKeyringLocked_) {
    reportScannerServiceOff();
  } else if (!inventatoryScanConfig_.setupComplete) {
    setMessage((hadScanner ? "Pair the scanner again. " : "") + openedText(!selectedInventoryExists), 7,
               hadScanner ? UiMessageSeverity::Warning : UiMessageSeverity::Success);
  } else {
    server_.setDeviceCredentials(inventatoryScanConfig_.deviceId, inventatoryScanConfig_.token,
                                 inventatoryScanReplayStatePath(dataPath_));
    if (servesScanner) restartDeviceService();
    setMessage(openedText(!selectedInventoryExists), 5, UiMessageSeverity::Success);
  }
  if (!restoreNotice.empty()) setMessage(restoreNotice, 8, UiMessageSeverity::Warning);
  return true;
}


}  // namespace inventatory
