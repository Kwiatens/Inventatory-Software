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

  workingCopy_ = {};

  rackSelection_ = 0;
  rackRow_ = 0;
  rackColumn_ = 0;
  rackCursorMemory_.clear();
  ui_ = {};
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
    inventoryRecoveryDetail_ = "Your inventory can't be opened: " + inventoryPath_.u8string();
    persistenceError_ = inventoryRecoveryDetail_ + ". It wasn't changed.";
    dirty_ = true;
    return;
  }
  InventoryStore loadedStore;
  bool inventoryNormalized = false;
  const bool inventoryLoaded = !inventoryFileExists || loadedStore.load(inventoryPath_, &inventoryNormalized);
  if (inventoryFileExists && !inventoryLoaded) {
    inventoryRecoveryRequired_ = true;
    const bool newer = inventoryIsNewer(inventoryPath_);
    inventoryRecoveryDetail_ = newer ? "It's from a newer version of Inventatory. Install that one to open it: " +
                                           inventoryPath_.u8string()
                                     : "Your inventory can't be read: " + inventoryPath_.u8string();
    // Opening a file from an older version rewrites its history, which needs some room.
    error_code spaceError;
    const auto space = filesystem::space(inventoryPath_.parent_path(), spaceError);
    if (!newer && !spaceError && space.available < 100U * 1024U * 1024U) {
      inventoryRecoveryDetail_ += ". Only " + formatBytes(space.available) +
                                  " free on this disk. Free some space and start Inventatory again";
    }
    persistenceError_ = inventoryRecoveryDetail_ + ". It wasn't changed.";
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
  if (scanConfigError ||
      (scanConfigFileExists && !loadInventatoryScanConfig(inventatoryScanConfigPath_, loadedScanConfig))) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ = "The scanner settings can't be read: " + inventatoryScanConfigPath_.u8string();
    persistenceError_ = inventoryRecoveryDetail_ + ". It wasn't changed.";
    return;
  }
  if (scanConfigFileExists) inventatoryScanConfig_ = move(loadedScanConfig);
  vector<ActivityEntry> loadedActivities;
  error_code activityError;
  const bool activityFileExists = filesystem::exists(activityPath_, activityError);
  activityPersistenceBlocked_ = static_cast<bool>(activityError);
  if (activityFileExists && !loadActivities(activityPath_, loadedActivities)) {
    // A backup needs a list that can be read, so a damaged one is kept beside a new one.
    auto aside = activityPath_;
    for (int number = 1; number == 1 || filesystem::exists(aside, activityError); ++number) {
      aside.replace_filename("activity-damaged" + (number == 1 ? string() : "-" + to_string(number)) + ".tsv");
    }
    filesystem::rename(activityPath_, aside, activityError);
    activityPersistenceBlocked_ = static_cast<bool>(activityError);
    loadedActivities.clear();
  }
  activities_ = move(loadedActivities);
  vector<BomProject> loadedBomProjects;
  const bool bomProjectsLoaded = !inventoryFileExists ||
                                 inventatory::loadBomProjects(inventoryPath_, loadedBomProjects);
  if (!bomProjectsLoaded) {
    inventoryRecoveryRequired_ = true;
    inventoryRecoveryDetail_ = "Your projects can't be read: " + inventoryPath_.u8string();
    persistenceError_ = inventoryRecoveryDetail_ + ". They weren't changed.";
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
      inventoryRecoveryDetail_ = "Your history can't be read: " + inventoryPath_.u8string();
      persistenceError_ = inventoryRecoveryDetail_ + ". It wasn't changed.";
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
      case WorkspaceScannerCredentialStatus::NotPaired: inventatoryScanConfig_.token.clear(); break;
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
          setMessage("This inventory came without its pairing. Pair the scanner again", 7);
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
      if (!inventorySaved) saveFailures.push_back("your inventory");
    } else {
      inventorySaved = true;
    }
  }
  if (!printerService_.saveConfig(printerPath_)) saveFailures.push_back("the printer settings");
  if (!scannerKeyringLocked_ && !saveScannerConfigChecked(false)) {
    saveFailures.push_back("the scanner settings");
  }
  if (!saveActivitiesChecked(false)) saveFailures.push_back("your history");
  if (!commitHistoryReady) saveFailures.push_back("your history");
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

string App::saveFailureText(const vector<string>& notSaved) const {
  const auto problem = folderSaveProblem(dataPath_);
  if (!problem.empty()) return "Not saved yet, " + problem;
  string names;
  for (const auto& name : notSaved) names += (names.empty() ? "" : ", ") + name;
  return "Not saved yet: " + names;
}

bool App::saveInventoryState(const InventoryCommitDraft& draft) {
  if (inventoryRecoveryRequired_) {
    persistenceError_ = inventoryRecoveryDetail_ + ". Nothing can be saved until that's fixed.";
    return false;
  }
  const BomProjectChanges projects{bomProjects_, unsavedBomProjects_};
  const auto slotsBefore = slotStates();
  const auto step = inventorySaver_.save(inventoryPath_, store_, draft, chrono::steady_clock::now(), &projects);
  if (step.projectsSaved) unsavedBomProjects_.clear();
  vector<string> saveFailures;
  if (!step.inventorySaved) {
    saveFailures.push_back("your inventory");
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
    noteSlotChanges(slotsBefore);
    // Scanner events are held back while unsaved inventory changes exist; look again now.
    scannerLink_.inboxHint().store(true);
  }
  if (!printerService_.saveConfig(printerPath_)) saveFailures.push_back("the printer settings");
  if (scannerConfigSavePending_ && !saveScannerConfigChecked(false)) saveFailures.push_back("the scanner settings");
  if (!savePendingAppSettings()) saveFailures.push_back("the settings");
  if (!saveActivitiesChecked(false)) saveFailures.push_back("your history");
  // Restore, a folder change and quitting all save here first, so a project change that is still unsaved stops them.
  if (!saveUnsavedBomProjects()) saveFailures.push_back("your projects");
  persistenceError_ = saveFailures.empty() ? string() : saveFailureText(saveFailures);
  const auto status = inventorySaver_.status();
  if (status == InventorySaveStatus::Conflict) {
    persistenceError_ = "Your inventory file has changed or can't be read, so your changes aren't saved";
  }
  // While the save is retried, the status row says so instead of a message.
  if (!persistenceError_.empty() && (status == InventorySaveStatus::Quiet || status == InventorySaveStatus::Conflict)) {
    setMessage(persistenceError_ + ". Press R to try again", 6);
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
  persistenceError_ = "The scanner settings aren't saved yet";
  if (notify) setMessage(persistenceError_ + ". Press R to try again", 6);
  return false;
}

bool App::saveScannerCredentialChecked(bool notify) {
  if (!inventatoryScanConfig_.token.empty() &&
      CredentialStore::writeForWorkspace(dataPath_, kInventatoryScanTokenCredential, inventatoryScanConfig_.token)) {
    scannerCredentialSavePending_ = false;
    return true;
  }
  scannerCredentialSavePending_ = true;
  persistenceError_ = "The scanner can't connect until its token is saved";
  if (notify) setMessage(persistenceError_ + ". Press R to try again", 6);
  return false;
}

bool App::savePendingAppSettings() {
  if (!appSettingsSavePending_) return true;
  if (saveAppSettings(settingsPath_, settings_)) {
    appSettingsSavePending_ = false;
    return true;
  }
  persistenceError_ = "Your settings aren't saved yet";
  return false;
}

bool App::saveActivitiesChecked(bool notify) {
  // Nothing on the screen comes from this list, so it must not keep the stock from being saved.
  if (activityPersistenceBlocked_) return true;
  if (saveActivities(activityPath_, activities_)) {
    activitySavePending_ = false;
    return true;
  }

  activitySavePending_ = true;
  persistenceError_ = "Your history isn't saved yet";
  if (notify) {
    setMessage(persistenceError_ + ". Press R to try again", 6);
  }
  return false;
}

bool App::hasPendingPersistence() const {
  return inventorySaver_.waiting() || !unsavedBomProjects_.empty() || activitySavePending_ || scannerPairingUnsaved_ ||
         scannerCredentialSavePending_ || scannerConfigSavePending_ || appSettingsSavePending_ ||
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

// Another program has written the file, so it is newer than what was loaded.
void App::loadChangedInventory() {
  dirty_ = true;
  const auto counts = ui_.counting.counts;
  const bool settingsWait = appSettingsSavePending_;
  loadState();
  ui_.counting.counts = counts;
  appSettingsSavePending_ = settingsWait;
  if (page_ == Page::Import) page_ = Page::Stock;  // what was open there is about the older file
  scannerLink_.inboxHint().store(true);
  if (!inventoryRecoveryRequired_) setMessage("This is your inventory as it is in the file now", 6);
}

void App::retrySaveState(bool byItself) {
  if (!byItself && ui_.loadAskedUntil != 0 && inventorySaver_.status() == InventorySaveStatus::Conflict) {
    loadChangedInventory();
    return;
  }
  const bool stateSaved = saveInventoryState(inventorySaver_.retryDraft());
  // A disk that can't be read for a moment looks like a changed file, so saving is tried before anything is dropped.
  if (!byItself && inventorySaver_.status() == InventorySaveStatus::Conflict) {
    constexpr int kAskedSeconds = 8;
    ui_.loadAskedUntil = time(nullptr) + kAskedSeconds;
    return;
  }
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
    setMessage("Everything is saved", 3);
  } else if (!projectsSaved) {
    setMessage("Your projects aren't saved yet. Press R to try again", 5);
  }
}

}  // namespace inventatory
