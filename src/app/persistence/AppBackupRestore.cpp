// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - backup, restore, and inventory export workflows.

#include "App.h"
#include "app/common/AppActionSupport.h"

#include "core/text/ByteText.h"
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
  const string filter = string("CSV files (*.csv)") + '\0' + "*.csv" + '\0' +
                        "All files (*.*)" + '\0' + "*.*" + '\0';
  const auto result = saveFileDialog(target, "Export Inventatory inventory", filter, "csv");
  choosePath(result, target,
             {PathKind::SaveFile, "Save inventory as", "Inventory export cancelled",
              [this](const filesystem::path& path) {
                string error;
                if (!exportInventoryCsv(store_, path, error)) {
                  setMessage("Inventory export failed: " + error, 5);
                  return;
                }
                setMessage("Exported " + to_string(store_.items().size()) + " inventory parts to " +
                               path.filename().u8string(),
                           5);
              },
              "csv"});
}

void App::backupData() {
  const bool confirmed = settingsConfirmAction_ == "large-backup" && time(nullptr) <= settingsConfirmUntil_ &&
                         !pendingLargeBackupParent_.empty();
  if (confirmed) {
    const auto parent = pendingLargeBackupParent_;
    backupDataTo(parent, true);
    return;
  }
  filesystem::path parent;
  const auto result = openFolderDialog(parent, "Choose where to save the backup. Inventatory makes its own folder there");
  choosePath(result, parent, {PathKind::Folder, "Save the backup in", "Backup cancelled",
                              [this](const filesystem::path& path) { backupDataTo(path, false); }, {}});
}

bool App::backupDataTo(const filesystem::path& parent, bool confirmed) {
  pendingLargeBackupParent_.clear();
  if (confirmed) {
    settingsConfirmAction_.clear();
    settingsConfirmUntil_ = 0;
  }
  TransferSpace space;
  string spaceError;
  if (!inventatoryBackupSpace(dataPath_, parent, space, spaceError)) {
    setMessage("Backup failed: " + spaceError, 5);
    return false;
  }
  if (!space.enough()) {
    setMessage("Backup failed: " + transferSpaceError(space), 7);
    return false;
  }
  if (!confirmed && space.payload >= kLargeTransferBytes) {
    pendingLargeBackupParent_ = parent;
    settingsConfirmAction_ = "large-backup";
    settingsConfirmUntil_ = time(nullptr) + 10;
    setMessage("This backup takes about " + formatBytes(space.payload) + " in " + parent.u8string() +
                   ". Press Back up again within 10 seconds to start",
               10);
    dirty_ = true;
    return false;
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

  if (!saveState() || !saveQuickLabels(quickLabelsPath_, settings_.quickLabelPresets, settings_.quickLabelRevision)) {
    setMessage("Unable to save current data before backup", 5);
    return false;
  }
  string error;
  if (!createInventatoryBackup(dataPath_, settingsPath_, destination, softwareVersion(), error)) {
    setMessage("Backup failed: " + error, 5);
    return false;
  }
  setMessage("Backup saved in " + destination.u8string(), 8);
  return true;
}

void App::restoreData() {
  const auto now = time(nullptr);
  if (settingsConfirmAction_ == "restore-backup" && now <= settingsConfirmUntil_ &&
      !pendingRestoreBackupPath_.empty()) {
    const auto selectedBackup = pendingRestoreBackupPath_;
    restoreDataFrom(selectedBackup);
    return;
  }
  filesystem::path selectedBackup;
  const auto result = openFolderDialog(selectedBackup, "Choose an Inventatory backup bundle");
  choosePath(result, selectedBackup, {PathKind::ExistingFolder, "Backup to restore", "Restore cancelled",
                                      [this](const filesystem::path& path) { stageRestore(path); }, {}});
}

void App::stageRestore(const filesystem::path& selectedBackup) {
  TransferSpace space;
  string validationError;
  if (!inventatoryRestoreSpace(selectedBackup, dataPath_, space, validationError)) {
    setMessage("Restore refused: " + validationError, 6);
    return;
  }
  if (!space.enough()) {
    setMessage("Restore refused: " + transferSpaceError(space), 7);
    return;
  }
  if (!validateInventatoryBackup(selectedBackup, validationError)) {
    setMessage("Restore refused: " + validationError, 6);
    return;
  }
  pendingRestoreBackupPath_ = selectedBackup;
  settingsConfirmAction_ = "restore-backup";
  const bool large = space.payload >= kLargeTransferBytes;
  const auto scans = outstandingScansText();
  const int seconds = large || !scans.empty() ? 10 : 5;
  // Counted from here: checking a large bundle takes longer than the user gets to confirm.
  settingsConfirmUntil_ = time(nullptr) + seconds;
  if (!scans.empty()) {
    setMessage(scans + ", or press Restore again within 10 seconds to replace current data anyway", seconds);
  } else if (large) {
    setMessage("This restore takes about " + formatBytes(space.payload) + " in " + space.folder.u8string() +
                   ". Press Restore again within 10 seconds to replace current data",
               seconds);
  } else {
    setMessage("Press Restore again within 5 seconds to replace current data", seconds);
  }
  dirty_ = true;
}

bool App::restoreDataFrom(const filesystem::path& selectedBackup) {
  settingsConfirmAction_.clear();
  settingsConfirmUntil_ = 0;
  pendingRestoreBackupPath_.clear();
  const bool serviceWasRunning = server_.running();
  mdnsService_.stop();
  server_.stop();
  stopWorkspaceBoundWork();
  if (!saveState() || !saveQuickLabels(quickLabelsPath_, settings_.quickLabelPresets, settings_.quickLabelRevision)) {
    if (serviceWasRunning) restartDeviceService();
    setMessage("Unable to save current data before restore", 5);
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
    setMessage("Restore stopped; automatic pre-restore backup failed: " + error, 7);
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
      inventoryRecoveryDetail_ = "Restore activated but could not finish safely; the active workspace must be "
                                 "reloaded before saving. " + error;
      persistenceError_ = inventoryRecoveryDetail_;
      setMessage(inventoryRecoveryDetail_, 7);
    } else {
      if (serviceWasRunning) restartDeviceService();
      setMessage("Restore failed; current data was left unchanged: " + error, 7);
    }
    return false;
  }

  AppSettings restored;
  if (!loadAppSettings(settingsPath_, restored)) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ = "Restore activated, but restored application settings could not be loaded. "
                               "Use the pre-restore backup.";
    persistenceError_ = inventoryRecoveryDetail_;
    server_.stop();
    mdnsService_.stop();
    setMessage(inventoryRecoveryDetail_, 7);
    return false;
  }
  settings_ = restored;
  settings_.dataDirectory = dataPath_;
  settingsDraft_ = settings_;
  activateWorkspaceContext(makeInventatoryDataPaths(dataPath_));
  error_code quickLabelsError;
  const bool quickLabelsFileExists = filesystem::exists(quickLabelsPath_, quickLabelsError);
  vector<string> restoredQuickLabels;
  uint32_t restoredQuickLabelRevision = 1;
  if (quickLabelsError ||
      (quickLabelsFileExists &&
       !loadQuickLabels(quickLabelsPath_, restoredQuickLabels, restoredQuickLabelRevision))) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ = "Backup activated, but restored Quick Labels could not be loaded. "
                               "The Scan R1 service remains stopped; use the pre-restore backup.";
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
  inventatoryScanConfig_.token = generateInventatoryScanToken();
  // The restored copy may not know scans the R1 already delivered, so whatever it sends first is reviewed.
  const bool scannerTokenStored = holdDeviceScansForReview(inventoryPath_) && CredentialStore::writeForWorkspace(
      dataPath_, kInventatoryScanTokenCredential, inventatoryScanConfig_.token);
  if (!scannerTokenStored) {
    // Do not leave the old credential valid after restoring another workspace.
    CredentialStore::eraseForWorkspace(dataPath_, kInventatoryScanTokenCredential);
    inventatoryScanConfig_.token.clear();
  }
  error_code cleanupError;
  filesystem::remove(inventatoryScanReplayStatePath(dataPath_), cleanupError);
  loadState();
  if (inventoryRecoveryRequired_) {
    server_.stop();
    mdnsService_.stop();
    setMessage("Backup activated, but restored data could not be loaded safely; Scan R1 remains stopped. "
                   "Use the pre-restore backup",
               7);
    return false;
  }
  hasStoredDigiKeySecret_ =
      credentialPresence(CredentialStore::lookup("digikey-client-secret"), hasStoredDigiKeySecret_);
  hasStoredTmeToken_ = credentialPresence(CredentialStore::lookup(kTmeTokenCredentialName), hasStoredTmeToken_);
  hasStoredTmeSecret_ = credentialPresence(CredentialStore::lookup(kTmeSecretCredentialName), hasStoredTmeSecret_);
  hasStoredMouserKey_ = credentialPresence(CredentialStore::lookup(kMouserApiKeyCredentialName), hasStoredMouserKey_);
  applyUiAppearance(settings_.appearance);
  settingsDirty_ = false;
  restartDeviceService();
  string restoreMessage = "Backup restored. Scan R1 pairing was cleared; pair it again";
  if (!scannerTokenStored) restoreMessage += ". Scanner token storage needs attention";
  if (!hasStoredDigiKeySecret_) restoreMessage += ". DigiKey credentials need testing/re-entry";
  if (!hasStoredTmeToken_ || !hasStoredTmeSecret_) restoreMessage += ". TME credentials need re-entry";
  if (!hasStoredMouserKey_ && !mouserKeyFromEnvironment_) restoreMessage += ". Mouser API key needs re-entry";
  setMessage(restoreMessage, 8);
  return true;
}



}  // namespace inventatory
