// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "app/common/AppActionSupport.h"

#include "core/text/ByteText.h"
#include "core/text/Voice.h"
#include "platform/security/CredentialStore.h"

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <string>

namespace inventatory {

using namespace std;
using namespace app_actions;

void App::exportInventory() {
  filesystem::path target;
  const string filter = string("CSV files (*.csv)") + '\0' + "*.csv" + '\0' + "All files (*.*)" + '\0' + "*.*" + '\0';
  const auto result = saveFileDialog(target, "Export Inventatory inventory", filter, "csv");
  choosePath(result, target,
             {PathKind::SaveFile, "Save inventory as", "Inventory export cancelled",
              [this](const filesystem::path& path) {
                string error;
                if (!exportInventoryCsv(store_, path, error)) {
                  setMessage("Couldn't export your parts: " + error, 5);
                  return;
                }
                setMessage("Exported " + to_string(store_.items().size()) + " parts to " + path.filename().u8string(),
                           5);
              },
              "csv"});
}

void App::backupData() {
  if (answeredYes_ && !pendingLargeBackupParent_.empty()) {
    backupDataTo(filesystem::path(pendingLargeBackupParent_));
    return;
  }
  filesystem::path parent;
  const auto result = openFolderDialog(parent,
                                       "Choose where to save the backup. Inventatory makes its own folder there");
  choosePath(result, parent,
             {PathKind::Folder,
              "Save the backup in",
              "Backup cancelled",
              [this](const filesystem::path& path) { backupDataTo(path); },
              {}});
}

bool App::backupDataTo(const filesystem::path& parent) {
  pendingLargeBackupParent_.clear();
  TransferSpace space;
  string spaceError;
  if (!inventatoryBackupSpace(dataPath_, parent, space, spaceError)) {
    setMessage("Couldn't make the backup: " + spaceError, 5);
    return false;
  }
  if (!space.enough()) {
    setMessage("Couldn't make the backup: " + transferSpaceError(space), 7);
    return false;
  }
  if (space.payload >= kLargeTransferBytes) {
    // The question is drawn on the settings page, and a backup can start from any page.
    if (page_ != Page::Settings) openSettings("backup");
    if (!saidYes("large-backup")) {
      pendingLargeBackupParent_ = parent;
      pendingLargeBackupBytes_ = space.payload;
      return false;
    }
  }

  string stamp = nowTimestampString(time(nullptr));
  replace(stamp.begin(), stamp.end(), ':', '-');
  replace(stamp.begin(), stamp.end(), ' ', '_');
  auto destination = parent / ("Inventatory Backup " + stamp);
  for (int suffix = 2;; ++suffix) {
    // If the name cannot be inspected, stop; creating the bundle reports the real error.
    error_code existsError;
    if (!filesystem::exists(destination, existsError) || existsError) break;
    destination = parent / ("Inventatory Backup " + stamp + "-" + to_string(suffix));
  }

  const bool pairingWaited = scannerPairingUnsaved_;
  if (!saveWhatWaits() ||
      !saveQuickLabels(quickLabelsPath_, settings_.quickLabelPresets, settings_.quickLabelRevision)) {
    setMessage("Your last changes couldn't be saved, so there is no backup yet", 5);
    return false;
  }
  if (pairingWaited && !scannerPairingUnsaved_ && !server_.running()) restartDeviceService();
  string error;
  if (!createInventatoryBackup(dataPath_, settingsPath_, destination, softwareVersion(), error)) {
    setMessage("Couldn't make the backup: " + error, 5);
    return false;
  }
  setMessage("Backup saved in " + destination.u8string(), 8);
  return true;
}

void App::restoreData() {
  if (answeredYes_ && !pendingRestoreBackupPath_.empty()) {
    if (saidYes("restore-backup")) restoreDataFrom(filesystem::path(pendingRestoreBackupPath_));
    return;
  }
  filesystem::path selectedBackup;
  const auto result = openFolderDialog(selectedBackup, "Choose the folder of the backup");
  choosePath(result, selectedBackup,
             {PathKind::ExistingFolder,
              "Backup to restore",
              "Restore cancelled",
              [this](const filesystem::path& path) { stageRestore(path); },
              {}});
}

void App::stageRestore(const filesystem::path& selectedBackup) {
  TransferSpace space;
  string validationError;
  if (!inventatoryRestoreSpace(selectedBackup, dataPath_, space, validationError)) {
    setMessage("This backup can't be restored: " + validationError, 6);
    return;
  }
  if (!space.enough()) {
    setMessage("This backup can't be restored: " + transferSpaceError(space), 7);
    return;
  }
  if (!validateInventatoryBackup(selectedBackup, validationError)) {
    setMessage("This backup can't be restored: " + validationError, 6);
    return;
  }
  pendingRestoreBackupPath_ = selectedBackup;
  saidYes("restore-backup");
  dirty_ = true;
}

bool App::restoreDataFrom(const filesystem::path& selectedBackup) {
  pendingRestoreBackupPath_.clear();
  const bool serviceWasRunning = server_.running();
  const bool hadScanner = inventatoryScanConfig_.setupComplete;
  mdnsService_.stop();
  server_.stop();
  stopWorkspaceBoundWork();
  if (!saveWhatWaits() ||
      !saveQuickLabels(quickLabelsPath_, settings_.quickLabelPresets, settings_.quickLabelRevision)) {
    if (serviceWasRunning) restartDeviceService();
    setMessage("Your last changes couldn't be saved, so nothing was restored", 5);
    return false;
  }

  string stamp = nowTimestampString(time(nullptr));
  replace(stamp.begin(), stamp.end(), ':', '-');
  replace(stamp.begin(), stamp.end(), ' ', '_');
  auto preRestore = dataPath_.parent_path() / ("Inventatory Pre-Restore " + stamp);
  for (int suffix = 2;; ++suffix) {
    error_code existsError;
    if (!filesystem::exists(preRestore, existsError) || existsError) break;
    preRestore = dataPath_.parent_path() / ("Inventatory Pre-Restore " + stamp + "-" + to_string(suffix));
  }
  string error;
  if (!createInventatoryBackup(dataPath_, settingsPath_, preRestore, softwareVersion(), error)) {
    if (serviceWasRunning) restartDeviceService();
    setMessage("Nothing was restored, because the copy of your current data didn't work: " + error, 7);
    return false;
  }
  bool replacementWorkspaceActiveOnFailure = false;
  if (!restoreInventatoryBackup(selectedBackup, dataPath_, settingsPath_, error, nullptr,
                                &replacementWorkspaceActiveOnFailure)) {
    if (replacementWorkspaceActiveOnFailure) {
      // Replacement is live but cleanup or rollback failed. Starting the service could expose
      // a stale workspace, so it stays stopped.
      server_.stop();
      mdnsService_.stop();
      inventoryRecoveryRequired_ = true;
      inventoryRecoveryDetail_ = "Nothing can be saved until you start Inventatory again. " + error;
      persistenceError_ = inventoryRecoveryDetail_;
      setMessage(inventoryRecoveryDetail_, 7);
    } else {
      if (serviceWasRunning) restartDeviceService();
      setMessage("Nothing was restored: " + error, 7);
    }
    return false;
  }

  AppSettings restored;
  if (!loadAppSettings(settingsPath_, restored)) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ =
        "Your backup is restored, but its settings can't be read. "
        "Restore the copy made just before it.";
    persistenceError_ = inventoryRecoveryDetail_;
    server_.stop();
    mdnsService_.stop();
    setMessage(inventoryRecoveryDetail_, 7);
    return false;
  }
  settings_ = std::move(restored);
  settings_.dataDirectory = dataPath_;
  settingsDraft_ = settings_;
  activateWorkspaceContext(makeInventatoryDataPaths(dataPath_));
  error_code quickLabelsError;
  const bool quickLabelsFileExists = filesystem::exists(quickLabelsPath_, quickLabelsError);
  vector<string> restoredQuickLabels;
  uint32_t restoredQuickLabelRevision = 1;
  if (quickLabelsError ||
      (quickLabelsFileExists && !loadQuickLabels(quickLabelsPath_, restoredQuickLabels, restoredQuickLabelRevision))) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ =
        "Your backup is restored, but its quick labels can't be read. "
        "Restore the copy made just before it.";
    persistenceError_ = inventoryRecoveryDetail_;
    server_.stop();
    mdnsService_.stop();
    setMessage(inventoryRecoveryDetail_, 7);
    return false;
  }
  settings_.quickLabelPresets = move(restoredQuickLabels);
  settings_.quickLabelRevision = restoredQuickLabelRevision;
  // The draft was copied before the restored labels loaded; a stale draft would overwrite them on save.
  settingsDraft_.quickLabelPresets = settings_.quickLabelPresets;
  settingsDraft_.quickLabelRevision = settings_.quickLabelRevision;
  inventatoryScanConfig_ = {};
  // The R1 is paired again after a restore. restoreInventatoryBackup already holds its scans that the
  // restored copy may not know.
  const bool oldTokenErased = CredentialStore::eraseForWorkspace(dataPath_, kInventatoryScanTokenCredential);
  if (oldTokenErased) {
    // Kept while the old token may still work: without it, an old message of the R1 counts as new.
    error_code cleanupError;
    filesystem::remove(inventatoryScanReplayStatePath(dataPath_), cleanupError);
  }
  loadState();
  if (inventoryRecoveryRequired_) {
    server_.stop();
    mdnsService_.stop();
    setMessage(
        "Your backup is restored, but it can't be read. "
        "Restore the copy made just before it",
        7);
    return false;
  }
  refreshStoredCredentials();
  restartDeviceService();
  auto restoredMessage = restoredText(store_.items().size(), hadScanner);
  if (!oldTokenErased) restoredMessage += " The keyring still has the old pairing.";
  setMessage(restoredMessage, 8, UiMessageSeverity::Success);
  return true;
}

}  // namespace inventatory
