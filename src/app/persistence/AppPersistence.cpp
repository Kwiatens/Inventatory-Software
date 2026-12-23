// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - workspace loading and persistence actions.

#include "App.h"
#include "app/common/AppActionSupport.h"
#include "app/persistence/InventorySaveStep.h"

#include "import/csv/CsvFormat.h"
#include "core/storage/InventorySqlite.h"
#include "core/text/ByteText.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/security/CredentialStore.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <ctime>
#include <memory>
#include <system_error>

namespace inventatory {

using namespace std;
using namespace app_actions;

void App::loadState() {
  inventoryRetry_ = {};
  inventoryWriteBlocked_ = scannerWaitingForSave_ = false;
  persistedStoreValid_ = false;
  activitySavePending_ = false;
  scannerConfigSavePending_ = false;
  appSettingsSavePending_ = false;
  pendingMovementSource_.clear();
  pendingMovementReference_.clear();
  deviceQueueDepth_ = 0;
  error_code inventoryError;
  const bool inventoryFileExists = filesystem::exists(inventoryPath_, inventoryError);
  if (inventoryError) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ = "Inventatory could not inspect the inventory database: " + inventoryPath_.u8string();
    persistenceError_ = inventoryRecoveryDetail_ + ". It has not been changed.";
    dirty_ = true;
    return;
  }
  InventoryStore loadedStore;
  bool inventoryNormalized = false;
  const bool inventoryLoaded = !inventoryFileExists || loadedStore.load(inventoryPath_, &inventoryNormalized);
  if (inventoryFileExists && !inventoryLoaded) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ = "Inventatory could not read the existing inventory database: " + inventoryPath_.u8string();
    // Opening a file from an older version rewrites its history, which needs some room.
    error_code spaceError;
    const auto space = filesystem::space(inventoryPath_.parent_path(), spaceError);
    if (!spaceError && space.available < 100U * 1024U * 1024U) {
      inventoryRecoveryDetail_ += ". Only " + formatBytes(space.available) +
                                  " free on this disk. Free some space and start Inventatory again";
    }
    persistenceError_ = inventoryRecoveryDetail_ + ". It has not been changed.";
    dirty_ = true;
    return;
  }
  // A missing database is an empty workspace. Activate the candidate only after an existing one
  // loads, so a failed switch keeps the in-memory inventory and an empty target cannot inherit it.
  store_ = move(loadedStore);
  if (inventoryLoaded && inventoryFileExists) {
    for (auto& item : store_.items()) {
      if (app_actions::repairTmeName(item)) inventoryNormalized = true;
    }
  }
  inventoryRecoveryRequired_ = false;
  inventoryRecoveryDetail_.clear();
  error_code scanConfigError;
  const bool scanConfigFileExists = filesystem::exists(inventatoryScanConfigPath_, scanConfigError);
  InventatoryScanConfig loadedScanConfig;
  if (scanConfigError || (scanConfigFileExists && !loadInventatoryScanConfig(inventatoryScanConfigPath_, loadedScanConfig))) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ = "Inventatory could not read the existing scanner configuration: " +
                               inventatoryScanConfigPath_.u8string();
    persistenceError_ = inventoryRecoveryDetail_ + ". It has not been changed.";
    return;
  }
  if (scanConfigFileExists) inventatoryScanConfig_ = move(loadedScanConfig);
  vector<ActivityEntry> loadedActivities;
  error_code activityError;
  const bool activityFileExists = filesystem::exists(activityPath_, activityError);
  const bool activityLoadFailed = activityError ||
                                  (activityFileExists && !loadActivities(activityPath_, loadedActivities));
  activityPersistenceBlocked_ = activityLoadFailed;
  activities_ = activityLoadFailed ? vector<ActivityEntry>{} : move(loadedActivities);
  vector<BomProject> loadedBomProjects;
  const bool bomProjectsLoaded = !inventoryFileExists || inventatory::loadBomProjects(inventoryPath_, loadedBomProjects);
  if (!bomProjectsLoaded) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ = "Inventatory could not read the existing BOM projects from: " + inventoryPath_.u8string();
    persistenceError_ = inventoryRecoveryDetail_ + ". They have not been changed.";
    return;
  }
  bomProjects_ = move(loadedBomProjects);
  bomProjectsDirty_ = false;
  refreshDeviceEventRecords();
  refreshInventoryMovements();
  const bool commitHistoryReady = ensureInventoryCommitHistory(inventoryPath_, store_);
  // An existing database was just validated by load(), history included; do not walk it twice.
  refreshInventoryCommits(inventoryFileExists && inventoryLoaded);
  if (!commitHistoryReady || inventoryRecoveryRequired_) {
    if (!inventoryRecoveryRequired_) {
      inventoryRecoveryRequired_ = true;
      inventoryRecoveryDetail_ = "Inventatory could not prepare inventory history: " + inventoryPath_.u8string();
      persistenceError_ = inventoryRecoveryDetail_ + ". It has not been changed.";
    }
    return;
  }
  printerService_.loadConfig(printerPath_);
  publishConfiguredPrinter();
  refreshPrinterState();
  if (activities_.empty()) {
    activities_.push_back(makeActivity("system", "Inventory loaded"));
    activities_.push_back(makeActivity("system", "Terminal initialized"));
  }
  bool scannerCredentialStoreUnavailable = false;
  if (trim(inventatoryScanConfig_.token).empty()) {
    const auto resolution = resolveWorkspaceScannerCredential(dataPath_, inventatoryScanConfig_);
    switch (resolution.status) {
      case WorkspaceScannerCredentialStatus::Loaded:
        inventatoryScanConfig_.token = resolution.token.value_or(string());
        break;
      case WorkspaceScannerCredentialStatus::FreshCredential:
        inventatoryScanConfig_.token = generateInventatoryScanToken();
        if (inventoryFileExists && !holdDeviceScansForReview(inventoryPath_)) inventatoryScanConfig_.token.clear();
        break;
      case WorkspaceScannerCredentialStatus::RequiresPairing:
        inventatoryScanConfig_.token.clear();
        inventatoryScanConfig_.deviceId.clear();
        inventatoryScanConfig_.setupComplete = false;
        if (resolution.credentialStoreUnavailable) {
          // Pairing on disk is untouched: it works again after the keyring unlocks and restart.
          scannerCredentialStoreUnavailable = true;
          setMessage("The system keyring is locked or unavailable, so the Scan R1 pairing cannot be read; "
                     "unlock it and restart Inventatory",
                     8, UiMessageSeverity::Warning);
        } else {
          setMessage("This workspace does not carry its Scan R1 credential; pair the scanner again", 7);
        }
        break;
    }
  }
  if (!inventatoryScanConfig_.token.empty()) saveScannerCredentialChecked(false);

  vector<string> saveFailures;
  bool inventorySaved = false;
  if (inventoryLoaded || !inventoryFileExists) {
    // Rewrite only a new database or one that loading repaired; rewriting every row adds risk.
    if (!inventoryFileExists || inventoryNormalized) {
      inventorySaved = store_.save(inventoryPath_);
      if (!inventorySaved) saveFailures.push_back("inventory");
    } else {
      inventorySaved = true;
    }
  }
  if (!printerService_.saveConfig(printerPath_)) saveFailures.push_back("printer settings");
  if (!scannerCredentialStoreUnavailable && !saveScannerConfigChecked(false)) {
    saveFailures.push_back("scanner settings");
  }
  if (scannerCredentialSavePending_ && !saveScannerCredentialChecked(false)) {
    saveFailures.push_back("scanner pairing token");
  }
  if (activityLoadFailed) {
    activitySavePending_ = true;
    saveFailures.push_back("activity history (unreadable; original preserved)");
  } else if (!saveActivitiesChecked(false)) {
    saveFailures.push_back("activity history");
  }
  if (!commitHistoryReady) saveFailures.push_back("inventory commits");
  persistenceError_ = saveFailures.empty()
                          ? string()
                          : "Could not save " + join(saveFailures, ',') + "; changes remain in memory.";
  if (inventorySaved) {
    // A brand new workspace may have acquired its first commit after load().
    if (store_.revision.id.empty() && !inventoryCommits_.empty()) {
      const auto& head = inventoryCommits_.front();
      store_.revision = {head.id, head.sequence};
    }
    persistedStore_ = store_;
    persistedStoreValid_ = true;
    refreshInventoryMovements();
  }
}

bool App::reloadInventoryState() {
  // Unsaved changes (kept after a failed save) must not be dropped; History and Undo refuse too.
  if (pendingCommitDraftValid_ ||
      (persistedStoreValid_ && !inventoryCommitDiff(persistedStore_, store_).empty())) {
    setMessage("Unsaved inventory changes; press R to retry saving before reloading", 5,
               UiMessageSeverity::Warning);
    return false;
  }
  InventoryStore loadedStore;
  if (!loadedStore.load(inventoryPath_)) {
    persistenceError_ = "Unable to reload the inventory database; the in-memory data was kept.";
    setMessage(persistenceError_, 5);
    return false;
  }

  vector<InventoryHistoryPoint> loadedHistory;
  if (!loadInventoryHistory(inventoryPath_, loadedHistory)) {
    persistenceError_ = "Unable to reload inventory history; the in-memory data was kept.";
    setMessage(persistenceError_, 5);
    return false;
  }

  vector<InventoryCommit> loadedCommits;
  // load() above already validated the whole commit history.
  if (!loadInventoryCommits(inventoryPath_, loadedCommits, false)) {
    persistenceError_ = "Unable to reload inventory commits; the in-memory data was kept.";
    setMessage(persistenceError_, 5);
    return false;
  }
  InventoryCommitDetail loadedDetail;
  const size_t loadedSelection = loadedCommits.empty()
                                     ? 0
                                     : min(historySelection_, loadedCommits.size() - 1);
  if (!loadedCommits.empty() && !loadInventoryCommit(inventoryPath_, loadedCommits[loadedSelection].id, loadedDetail)) {
    persistenceError_ = "Unable to reload inventory history details; the in-memory data was kept.";
    setMessage(persistenceError_, 5);
    return false;
  }
  if (loadedHistory.empty()) {
    appendInventoryHistory(loadedHistory,
                           makeInventoryHistoryPoint(loadedStore.items(), settings_.lowStockThreshold));
    if (!saveInventoryHistory(inventoryPath_, loadedHistory)) {
      persistenceError_ = "Unable to save reloaded inventory history; the in-memory data was kept.";
      setMessage(persistenceError_, 5);
      return false;
    }
  }

  const auto loadedMovements = loadInventoryMovements(inventoryPath_);
  store_ = move(loadedStore);
  persistedStore_ = store_;
  persistedStoreValid_ = true;
  inventoryMovements_ = loadedMovements;
  inventoryCommits_ = move(loadedCommits);
  historySelection_ = loadedSelection;
  historyRecordSelection_ = 0;
  historyRecordOpen_ = false;
  if (inventoryCommits_.empty()) {
    historyDetail_ = {};
    historyDetailValid_ = false;
  } else {
    historyDetail_ = move(loadedDetail);
    historyDetailValid_ = true;
  }
  persistenceError_.clear();
  inventoryRetry_ = {};
  inventoryWriteBlocked_ = scannerWaitingForSave_ = false;
  return true;
}

bool App::saveInventoryState(const InventoryCommitDraft& requested) {
  if (inventoryRecoveryRequired_) {
    persistenceError_ = inventoryRecoveryDetail_ + ". Recovery is required before Inventatory can save.";
    return false;
  }
  auto draft = requested;
  // A later edit also saves a build that is still waiting, so it keeps the build's mark. An undo takes it back.
  if (pendingCommitDraftValid_ && draft.builtProjectId.empty() && draft.source != "undo") {
    draft.builtProjectId = pendingCommitDraft_.builtProjectId;
    draft.builtAt = pendingCommitDraft_.builtAt;
  }
  // Keep the original draft while retrying. Secondary settings failures never reapply stock.
  const auto inventoryStep = saveInventoryChanges(inventoryPath_, store_, persistedStore_, persistedStoreValid_, draft);
  const bool inventorySaved = inventoryStep.inventorySaved;
  const bool needsCommit = inventoryStep.needsCommit;
  vector<string> saveFailures;
  if (!inventorySaved) {
    const bool transient = inventoryStep.failure == InventoryWriteFailure::Busy ||
                           inventoryStep.failure == InventoryWriteFailure::Full;
    if (transient && draft.source == "manual" && !persistedStore_.revision.id.empty()) {
      inventoryRetry_.failed(chrono::steady_clock::now());
    } else {
      inventoryRetry_ = {};
    }
    inventoryWriteBlocked_ = inventoryStep.failure == InventoryWriteFailure::Conflict;
    saveFailures.push_back("inventory");
    pendingCommitDraft_ = inventoryStep.draft;
    pendingCommitDraftValid_ = needsCommit;
    pendingMovementSource_ = draft.source;
    pendingMovementReference_ = draft.reference;
  } else {
    inventoryRetry_ = {};
    inventoryWriteBlocked_ = scannerWaitingForSave_ = false;
    persistedStore_ = store_;
    persistedStoreValid_ = true;
    if (needsCommit && !draft.builtProjectId.empty()) {
      for (auto& project : bomProjects_) {
        if (project.id == draft.builtProjectId) project.lastBuilt = draft.builtAt;
      }
    }
    if (needsCommit) {
      refreshInventoryMovements();
      refreshInventoryCommits(true);
    }
    // Scanner events are held back while unsaved inventory changes exist; look again now.
    deviceSyncEventsHint_.store(true);
    pendingCommitDraft_ = {};
    pendingCommitDraftValid_ = false;
    pendingMovementSource_.clear();
    pendingMovementReference_.clear();
  }
  if (!printerService_.saveConfig(printerPath_)) saveFailures.push_back("printer settings");
  if (scannerConfigSavePending_ && !saveScannerConfigChecked(false)) saveFailures.push_back("scanner settings");
  if (!savePendingAppSettings()) saveFailures.push_back("application settings");
  if (!saveActivitiesChecked(false)) saveFailures.push_back("activity history");
  persistenceError_ = saveFailures.empty()
                          ? string()
                          : "Could not save " + join(saveFailures, ',') + "; changes remain in memory.";
  if (inventoryWriteBlocked_) {
    persistenceError_ = "Database changed or unreadable. Edits remain in memory. Check the workspace.";
  }
  if (!persistenceError_.empty() && !inventoryRetry_.active()) {
    setMessage(persistenceError_ + " Press R to retry.", 6);
  }
  dirty_ = true;
  return saveFailures.empty();
}

bool App::saveScannerConfigChecked(bool notify) {
  if (saveInventatoryScanConfig(inventatoryScanConfigPath_, inventatoryScanConfig_)) {
    scannerConfigSavePending_ = false;
    return true;
  }
  scannerConfigSavePending_ = true;
  persistenceError_ = "Could not save scanner settings; changes remain in memory.";
  if (notify) setMessage(persistenceError_ + " Press R to retry.", 6);
  return false;
}

bool App::saveScannerCredentialChecked(bool notify) {
  if (!inventatoryScanConfig_.token.empty() &&
      CredentialStore::writeForWorkspace(dataPath_, kInventatoryScanTokenCredential,
                                         inventatoryScanConfig_.token)) {
    scannerCredentialSavePending_ = false;
    return true;
  }
  scannerCredentialSavePending_ = true;
  persistenceError_ =
      "Could not save the scanner pairing token securely; the Scan R1 service is disabled until it succeeds.";
  if (notify) setMessage(persistenceError_ + " Press R to retry.", 6);
  return false;
}

bool App::savePendingAppSettings() {
  if (!appSettingsSavePending_) return true;
  if (saveAppSettings(settingsPath_, settings_)) {
    appSettingsSavePending_ = false;
    return true;
  }
  persistenceError_ = "Could not save application settings; changes remain in memory.";
  return false;
}

bool App::saveActivitiesChecked(bool notify) {
  if (activityPersistenceBlocked_) {
    activitySavePending_ = true;
    persistenceError_ =
        "Activity history is unreadable; the original file was preserved and will not be overwritten.";
    if (notify) {
      setMessage(persistenceError_, 6);
    }
    return false;
  }
  if (saveActivities(activityPath_, activities_)) {
    activitySavePending_ = false;
    return true;
  }

  activitySavePending_ = true;
  persistenceError_ = "Could not save activity history; changes remain in memory.";
  if (notify) {
    setMessage(persistenceError_ + " Press R to retry.", 6);
  }
  return false;
}

bool App::hasPendingPersistence() const {
  return pendingCommitDraftValid_ || activitySavePending_ || scannerCredentialSavePending_ ||
         scannerConfigSavePending_ || appSettingsSavePending_ ||
         !persistenceError_.empty();
}

bool App::saveState(const string& movementSource, const string& movementReference, const string& commitMessage) {
  InventoryCommitDraft draft;
  draft.source = movementSource;
  draft.reference = movementReference;
  draft.message = commitMessage;
  return saveInventoryState(draft);
}

void App::retrySaveState() {
  const bool stateSaved = pendingCommitDraftValid_
                              ? saveInventoryState(pendingCommitDraft_)
                              : saveState(pendingMovementSource_.empty() ? string("manual") : pendingMovementSource_,
                                          pendingMovementReference_);
  const bool projectsSaved = !bomProjectsDirty_ || saveBomProjects();
  const bool appSettingsSaved = savePendingAppSettings();
  const bool scannerSaved = !scannerConfigSavePending_ || saveScannerConfigChecked(false);
  const bool scannerCredentialSaved = !scannerCredentialSavePending_ || saveScannerCredentialChecked(false);
  if (stateSaved && projectsSaved && appSettingsSaved && scannerSaved && scannerCredentialSaved) {
    if (scannerCredentialSaved && !server_.running() && !inventatoryScanConfig_.token.empty()) {
      restartDeviceService();
    }
    setMessage("All Inventatory changes are saved", 3);
  } else if (!projectsSaved) {
    setMessage("BOM project changes are still unsaved; press R to retry", 5);
  }
}

}  // namespace inventatory
