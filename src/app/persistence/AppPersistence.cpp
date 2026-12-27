// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "app/common/AppActionSupport.h"
#include "app/persistence/InventorySaver.h"

#include "import/csv/CsvFormat.h"
#include "core/storage/InventorySqlite.h"
#include "core/text/ByteText.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/security/CredentialStore.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <memory>
#include <system_error>

namespace inventatory {

using namespace std;
using namespace app_actions;

// The restored or newly opened inventory can hold the same project and part ids as the one before it, so
// state left on a page would act on it: an old order could still be received into the new stock.
void App::startPagesOver() {
  projects_ = {};
  import_ = {};

  selectedPosition_ = 0;
  cancelDeleteConfirmation();
  workingCopy_ = {};
  stocktake_ = {};

  rackSelection_ = 0;
  rackRow_ = 0;
  rackColumn_ = 0;
  rackCursorMemory_.clear();
  cancelRackDeletion();
  movingRackItemId_.clear();
  movingRackSource_.clear();

  historySelection_ = 0;
  resetLook();
}

void App::loadState(bool sameInventory) {
  inventorySaver_.reset();
  activitySavePending_ = false;
  scannerConfigSavePending_ = false;
  // They belong to the folder before this one, and would keep the scanner of this folder switched off.
  scannerCredentialSavePending_ = false;
  scannerPairingUnsaved_ = false;
  scannerKeyringLocked_ = false;
  appSettingsSavePending_ = false;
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
  if (!sameInventory) startPagesOver();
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
  unsavedBomProjects_.clear();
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
  if (trim(inventatoryScanConfig_.token).empty()) {
    WorkspaceScannerCredentialResolution resolution;
    resolution.credentialStoreUnavailable = true;
    if (!keyringRefused_) resolution = resolveWorkspaceScannerCredential(dataPath_, inventatoryScanConfig_);
    keyringRefused_ = resolution.credentialStoreUnavailable;
    switch (resolution.status) {
      case WorkspaceScannerCredentialStatus::Loaded:
        inventatoryScanConfig_.token = resolution.token.value_or(string());
        break;
      case WorkspaceScannerCredentialStatus::NotPaired:
        inventatoryScanConfig_.token.clear();
        break;
      case WorkspaceScannerCredentialStatus::RequiresPairing: {
        const bool wasPaired = inventatoryScanConfig_.setupComplete || !inventatoryScanConfig_.deviceId.empty();
        inventatoryScanConfig_.token.clear();
        inventatoryScanConfig_.deviceId.clear();
        inventatoryScanConfig_.setupComplete = false;
        if (resolution.credentialStoreUnavailable) {
          // Without a scanner nobody needs to hear about the keyring at every start.
          if (!wasPaired) break;
          // Pairing on disk is untouched: it works again after the keyring unlocks and restart.
          scannerKeyringLocked_ = true;
          setMessage(kScannerKeyringLocked, 8, UiMessageSeverity::Warning);
        } else {
          setMessage("This workspace does not carry its Scan R1 credential; pair the scanner again", 7);
        }
        break;
      }
    }
  }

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
  if (!scannerKeyringLocked_ && !saveScannerConfigChecked(false)) {
    saveFailures.push_back("scanner settings");
  }
  if (activityLoadFailed) {
    activitySavePending_ = true;
    saveFailures.push_back("activity history (unreadable; original preserved)");
  } else if (!saveActivitiesChecked(false)) {
    saveFailures.push_back("activity history");
  }
  if (!commitHistoryReady) saveFailures.push_back("inventory commits");
  persistenceError_ = saveFailures.empty() ? string() : saveFailureText(saveFailures);
  if (inventorySaved) {
    // A brand new workspace may have acquired its first commit after load().
    if (store_.revision.id.empty() && !inventoryCommits_.empty()) {
      const auto& head = inventoryCommits_.front();
      store_.revision = {head.id, head.sequence};
    }
    inventorySaver_.markSaved(store_);
    refreshInventoryMovements();
  }
}

bool App::reloadInventoryState() {
  // Unsaved changes (kept after a failed save) must not be dropped; History and Undo refuse too.
  if (inventorySaver_.waiting() || inventorySaver_.hasUnsavedEdits(store_)) {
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
  inventorySaver_.reset();
  inventorySaver_.markSaved(store_);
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
  return true;
}

string App::saveFailureText(const vector<string>& notSaved) const {
  const auto problem = folderSaveProblem(dataPath_);
  if (!problem.empty()) return "Not saved, " + problem + ". Changes are only in memory.";
  string names;
  for (const auto& name : notSaved) names += (names.empty() ? "" : ", ") + name;
  return "Not saved: " + names + ". Changes are only in memory.";
}

bool App::saveInventoryState(const InventoryCommitDraft& draft) {
  if (inventoryRecoveryRequired_) {
    persistenceError_ = inventoryRecoveryDetail_ + ". Recovery is required before Inventatory can save.";
    return false;
  }
  const BomProjectChanges projects{bomProjects_, unsavedBomProjects_};
  const auto step = inventorySaver_.save(inventoryPath_, store_, draft, chrono::steady_clock::now(), &projects);
  if (step.projectsSaved) unsavedBomProjects_.clear();
  vector<string> saveFailures;
  if (!step.inventorySaved) {
    saveFailures.push_back("inventory");
  } else {
    if (step.needsCommit) {
      if (!step.draft.builtProjectId.empty()) {
        for (auto& project : bomProjects_) {
          if (project.id == step.draft.builtProjectId) project.lastBuilt = step.draft.builtAt;
        }
      }
      refreshInventoryMovements();
      refreshInventoryCommits(true);
    }
    // Scanner events are held back while unsaved inventory changes exist; look again now.
    scannerLink_.inboxHint().store(true);
  }
  if (!printerService_.saveConfig(printerPath_)) saveFailures.push_back("printer settings");
  if (scannerConfigSavePending_ && !saveScannerConfigChecked(false)) saveFailures.push_back("scanner settings");
  if (!savePendingAppSettings()) saveFailures.push_back("application settings");
  if (!saveActivitiesChecked(false)) saveFailures.push_back("activity history");
  // Restore, a folder change and quitting all save here first, so a project change that is still unsaved stops them.
  if (!saveUnsavedBomProjects()) saveFailures.push_back("BOM projects");
  persistenceError_ = saveFailures.empty() ? string() : saveFailureText(saveFailures);
  const auto status = inventorySaver_.status();
  if (status == InventorySaveStatus::Conflict) {
    persistenceError_ = "Database changed or unreadable. Edits remain in memory. Check the workspace.";
  }
  // While the save is retried, the status row says so instead of a message.
  if (!persistenceError_.empty() &&
      (status == InventorySaveStatus::Quiet || status == InventorySaveStatus::Conflict)) {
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
  return inventorySaver_.waiting() || !unsavedBomProjects_.empty() || activitySavePending_ ||
         scannerPairingUnsaved_ || scannerCredentialSavePending_ || scannerConfigSavePending_ || appSettingsSavePending_ ||
         !persistenceError_.empty();
}

bool App::saveState(const string& movementSource, const string& movementReference, const string& commitMessage) {
  InventoryCommitDraft draft;
  draft.source = movementSource;
  draft.reference = movementReference;
  draft.message = commitMessage;
  return saveInventoryState(draft);
}

bool App::saveWhatWaits() {
  if (!saveInventoryState(inventorySaver_.retryDraft())) return false;
  // One more try, because the next folder drops it. After the stock, because the keyring may ask for its
  // password and wait. No reason to stay if it fails: the R1 can be paired again.
  if (scannerPairingUnsaved_ && !inventoryRecoveryRequired_) saveScannerPairing();
  return true;
}

void App::retrySaveState(bool byItself) {
  const bool stateSaved = saveInventoryState(inventorySaver_.retryDraft());
  const bool projectsSaved = unsavedBomProjects_.empty();
  const bool appSettingsSaved = savePendingAppSettings();
  const bool scannerSaved = !scannerConfigSavePending_ || saveScannerConfigChecked(false);
  bool scannerCredentialSaved = !scannerPairingUnsaved_ && !scannerCredentialSavePending_;
  if (!scannerCredentialSaved && !byItself) {
    scannerCredentialSaved = scannerPairingUnsaved_ ? saveScannerPairing() : saveScannerCredentialChecked(false);
  }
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
