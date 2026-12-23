// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "app/common/AppActionSupport.h"

#include "import/csv/CsvFormat.h"
#include "core/storage/InventorySqlite.h"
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

void App::chooseInventatoryFolder() {
  filesystem::path selectedPath;
  const auto result = openFolderDialog(selectedPath, "Select Inventatory folder");
  choosePath(result, selectedPath, {PathKind::Folder, "Inventatory folder", "Inventatory folder selection cancelled",
                                    [this](const filesystem::path& path) { openInventatoryFolder(path); }, {}});
}

bool App::openInventatoryFolder(const filesystem::path& selectedPath) {
  // Use the error_code overloads: the throwing ones would terminate the UI on an unreadable folder.
  error_code manifestError;
  const bool selectedIsBackupBundle = filesystem::exists(selectedPath / "manifest.tsv", manifestError);
  if (manifestError) {
    setMessage("Unable to inspect the selected folder", 6);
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
  const bool serviceWasRunning = server_.running();
  mdnsService_.stop();
  server_.stop();
  stopWorkspaceBoundWork();
  if (inventoryRecoveryRequired_) {
    activePaths = makeInventatoryDataPaths(selectedInventoryPath.parent_path());
  } else if (!switchInventatoryDataPathsAfterSaving(activePaths, selectedInventoryPath.parent_path(),
                                                     [this] { return saveState(); })) {
    if (serviceWasRunning) restartDeviceService();
    setMessage(persistenceError_.empty() ? "Unable to save the current Inventatory data" : persistenceError_, 5);
    return false;
  }
  activePaths.inventory = selectedInventoryPath;
  auto candidateSettings = settings_;
  candidateSettings.dataDirectory = activePaths.dataDirectory;
  if (!saveAppSettings(settingsPath_, candidateSettings)) {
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
  inventoryMovements_.clear();
  deviceEventRecords_.clear();
  import_.candidates.clear();
  import_.acceptedItemIds.clear();
  import_.sourcePath.clear();
  import_.originalStore = {};
  import_.stagedStore = {};
  import_.mergeNotices.clear();
  import_.stageActive = false;
  import_.commitPending = false;
  workingCopy_ = {};
  undoSnapshot_ = {};
  import_.editingCandidate = false;
  import_.editIndex = 0;
  import_.selection = 0;
  import_.syncPrompt = false;
  bomProjects_.clear();
  bomProjectsDirty_ = false;
  projects_.activeProjectId.clear();
  projects_.orderOpened.clear();
  projects_.analysisValid = false;
  projects_.analysis = {};
  projects_.file = {};
  projects_.view = BomView::List;
  projects_.projectSelection = 0;
  projects_.splitSelection = 0;
  projects_.buildStep = 0;
  projects_.deductPrompt = false;
  // A part search still running belongs to the old workspace: wait for it and drop its answer.
  closeBomPartPicker();
  if (bomPickerFuture_.valid()) {
    bomPickerFuture_.wait();
    bomPickerFuture_ = {};
  }
  // Clear the old workspace first, so loadState() creates an empty database rather than
  // saving the previous inventory into the new folder.
  store_ = {};
  inventorySaver_.reset();
  selectedPosition_ = 0;
  searchQuery_.clear();
  inputBuffer_.clear();
  inputMode_ = InputMode::None;
  page_ = Page::Stock;
  dirty_ = true;

  loadInventatoryScanConfig(inventatoryScanConfigPath_, inventatoryScanConfig_);
  loadState();
  if (inventoryRecoveryRequired_) {
    settings_ = oldSettings;
    settingsDraft_ = oldSettings;
    const bool rollbackSaved = saveAppSettings(settingsPath_, oldSettings);
    if (oldContext != nullptr) activateWorkspaceContext(oldContext->paths);
    else activateWorkspaceContext(oldPaths);
    inventatoryScanConfig_ = {};
    loadInventatoryScanConfig(inventatoryScanConfigPath_, inventatoryScanConfig_);
    loadState();
    if (!rollbackSaved) {
      appSettingsSavePending_ = true;
      persistenceError_ = "Unable to restore the previous application settings; press R to retry saving.";
    }
    if (serviceWasRunning) restartDeviceService();
    setMessage(rollbackSaved ? "Selected folder also contains an unreadable inventory database"
                             : "Selected folder failed and previous settings could not be restored; press R to retry saving",
               7);
    return false;
  }
  if (!inventatoryScanConfig_.setupComplete) {
    setMessage("Loaded folder; its Scan R1 pairing was not carried over. Pair the scanner again", 7);
    return true;
  }
  if (trim(inventatoryScanConfig_.token).empty()) {
    inventatoryScanConfig_.token = generateInventatoryScanToken();
    if (!saveScannerCredentialChecked(false)) {
      server_.setDeviceCredentials(inventatoryScanConfig_.deviceId, inventatoryScanConfig_.token,
                                   inventatoryScanReplayStatePath(dataPath_));
      setMessage("Loaded folder, but scanner token storage failed; pair Scan R1 again", 7);
      return true;
    }
    saveScannerConfigChecked(false);
  }
  server_.setDeviceCredentials(inventatoryScanConfig_.deviceId, inventatoryScanConfig_.token,
                               inventatoryScanReplayStatePath(dataPath_));
  if (serviceWasRunning) restartDeviceService();
  setMessage("Loaded Inventatory folder: " + dataPath_.u8string(), 4);
  return true;
}


}  // namespace inventatory
