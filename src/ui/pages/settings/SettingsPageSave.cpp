// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "core/text/SecretText.h"
#include "ui/pages/settings/SettingsPagePrivate.h"

#include "platform/security/CredentialStore.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/mouser/MouserApi.h"
#include "platform/system/StartupRegistration.h"
#include "core/storage/InventorySqlite.h"
#include "core/storage/PrivateFiles.h"
#include "ui/shared/AppUiShared.h"

#include <ftxui/component/screen_interactive.hpp>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace inventatory {

using namespace std;
using namespace settings_page_detail;

bool App::saveSettingsDraft() {
  if (settingsDraft_.dataDirectory.empty()) {
    setMessage("Choose a valid Inventatory data directory", 4);
    return false;
  }
  string restoreNotice;
  if (!finishRestoreInto(settingsDraft_.dataDirectory, restoreNotice)) return false;
  error_code error;
  createPrivateDirectories(settingsDraft_.dataDirectory, error);
  if (error) {
    setMessage("Unable to create data directory: " + error.message(), 5);
    return false;
  }

  const bool dataChanged = settingsDraft_.dataDirectory != dataPath_;
  const bool portChanged = settingsDraft_.deviceServicePort != settings_.deviceServicePort;
  const bool backgroundChanged = settingsDraft_.backgroundServiceEnabled != settings_.backgroundServiceEnabled;
  const bool quickLabelsChanged = settingsDraft_.quickLabelPresets != settings_.quickLabelPresets;
  if (quickLabelsChanged) {
    settingsDraft_.quickLabelRevision = settings_.quickLabelRevision == UINT32_MAX
                                            ? 1U
                                            : max(1U, settings_.quickLabelRevision + 1U);
  }

  // Read the candidate fully before stopping the service or changing settings. A missing
  // database is an empty workspace; an existing one must load.
  InventoryStore candidateStore;
  const AppSettings oldSettings = settings_;
  const auto oldPaths = makeInventatoryDataPaths(dataPath_);
  const auto oldContext = currentWorkspaceContext();
  vector<ActivityEntry> candidateActivities;
  vector<string> candidateQuickLabels;
  uint32_t candidateQuickLabelRevision = settingsDraft_.quickLabelRevision;
  bool candidateQuickLabelsLoaded = false;
  auto candidatePaths = makeInventatoryDataPaths(settingsDraft_.dataDirectory);
  const bool startedNew = dataChanged && !filesystem::exists(candidatePaths.inventory, error);
  if (dataChanged) {
    // Working in a backup changes its files, and then it no longer passes its own checks.
    if (filesystem::exists(settingsDraft_.dataDirectory / "manifest.tsv", error)) {
      setMessage("That folder is a backup bundle; use Settings > Restore backup", 6);
      return false;
    }
    if (filesystem::exists(candidatePaths.inventory, error)) {
      SqliteConnection candidateConnection;
      string candidateValidationError;
      if (!openDatabaseReadOnly(candidatePaths.inventory, candidateConnection)) {
        setMessage("The selected folder contains an inventory database Inventatory cannot load", 5);
        return false;
      }
      if (!validateInventoryDatabase(candidateConnection, &candidateValidationError)) {
        setMessage("The selected folder contains an unsupported or invalid inventory database", 6);
        return false;
      }
      if (!candidateStore.load(candidatePaths.inventory)) {
        setMessage("The selected folder contains an inventory database Inventatory cannot load", 5);
        return false;
      }
    }
    if (filesystem::exists(candidatePaths.activity, error) &&
        !loadActivities(candidatePaths.activity, candidateActivities)) {
      setMessage("The selected folder contains unreadable activity history", 5);
      return false;
    }
    candidateQuickLabels.clear();
    if (filesystem::exists(quickLabelsPath(settingsDraft_.dataDirectory), error) &&
        !loadQuickLabels(quickLabelsPath(settingsDraft_.dataDirectory), candidateQuickLabels,
                         candidateQuickLabelRevision)) {
      setMessage("The selected folder contains unreadable Quick Labels settings", 5);
      return false;
    }
    candidateQuickLabelsLoaded = filesystem::exists(quickLabelsPath(settingsDraft_.dataDirectory), error);
    InventatoryScanConfig candidateScan;
    if (filesystem::exists(candidatePaths.scanConfig, error) &&
        !loadInventatoryScanConfig(candidatePaths.scanConfig, candidateScan)) {
      setMessage("The selected folder contains unreadable scanner settings", 5);
      return false;
    }
    if (!quickLabelsChanged && candidateQuickLabelsLoaded) {
      settingsDraft_.quickLabelPresets = candidateQuickLabels;
      settingsDraft_.quickLabelRevision = candidateQuickLabelRevision;
    }
  }

  // No workspace switch during a visible sync. Other workspace lookups stop below, and their
  // results must not cross the generation boundary.
  if (dataChanged && importSyncRunning_) {
    setMessage("Wait for DigiKey sync to finish before changing the data folder", 5);
    return false;
  }

  // Scans the R1 still holds belong to this workspace, and the ones in the inbox stay behind in it.
  if (dataChanged) {
    if (const auto scans = outstandingScansText(); !scans.empty()) {
      const auto now = time(nullptr);
      if (settingsConfirmAction_ != "switch-with-scans" || now > settingsConfirmUntil_) {
        settingsConfirmAction_ = "switch-with-scans";
        settingsConfirmUntil_ = now + 10;
        setMessage(scans + ", or save again within 10 seconds to switch anyway", 10, UiMessageSeverity::Warning);
        return false;
      }
      settingsConfirmAction_.clear();
      settingsConfirmUntil_ = 0;
    }
  }

  const bool serviceWasRunning = server_.running();
  const auto restartOldService = [&] {
    if (serviceWasRunning) restartDeviceService();
  };
  // Only what this save replaces: a locked keyring asks for its password at every read.
  const auto oldValue = [](bool replaced, const char* name) {
    return replaced ? CredentialStore::lookup(name) : CredentialLookup{};
  };
  const auto oldDigiKeySecret = oldValue(stagedDigiKeySecretChanged_, kDigiKeySecretCredentialName);
  const auto oldTmeToken = oldValue(stagedTmeTokenChanged_, kTmeTokenCredentialName);
  const auto oldTmeSecret = oldValue(stagedTmeSecretChanged_, kTmeSecretCredentialName);
  const auto oldMouserKey = oldValue(stagedMouserKeyChanged_, kMouserApiKeyCredentialName);
  bool startupChanged = false;
  bool digiKeySecretChanged = false;
  bool tmeTokenChanged = false;
  bool tmeSecretChanged = false;
  bool mouserKeyChanged = false;
  // Restores one credential after a later step failed. An unreadable previous state erases nothing.
  const auto restoreCredential = [](const char* name, const CredentialLookup& previous) {
    if (previous.status == CredentialReadStatus::Found && previous.secret.has_value()) {
      CredentialStore::write(name, *previous.secret);
    } else if (previous.status == CredentialReadStatus::NotFound) {
      CredentialStore::erase(name);
    }
  };
  // Puts back what earlier steps of this save changed outside the settings file.
  const auto undoSystemChanges = [&] {
    if (startupChanged) {
      string ignored;
      setBackgroundStartupEnabled(oldSettings.backgroundServiceEnabled, ignored);
    }
    if (digiKeySecretChanged) restoreCredential(kDigiKeySecretCredentialName, oldDigiKeySecret);
    if (tmeTokenChanged) restoreCredential(kTmeTokenCredentialName, oldTmeToken);
    if (tmeSecretChanged) restoreCredential(kTmeSecretCredentialName, oldTmeSecret);
    if (mouserKeyChanged) restoreCredential(kMouserApiKeyCredentialName, oldMouserKey);
  };
  const auto fail = [&](const string& message, int seconds) {
    undoSystemChanges();
    restartOldService();
    setMessage(message, seconds, UiMessageSeverity::Error);
    return false;
  };

  if (dataChanged) {
    mdnsService_.stop();
    server_.stop();
    stopWorkspaceBoundWork();
    if (!saveWhatWaits()) {
      return fail(persistenceError_.empty() ? "Unable to save the current Inventatory data" : persistenceError_, 5);
    }
  }
  if (stagedDigiKeySecretChanged_) {
    if (!CredentialStore::write(kDigiKeySecretCredentialName, stagedDigiKeySecret_)) {
      return fail("Unable to save the DigiKey secret securely", 5);
    }
    digiKeySecretChanged = true;
  }
  if (stagedTmeTokenChanged_) {
    if (!CredentialStore::write(kTmeTokenCredentialName, stagedTmeToken_)) {
      return fail("Unable to save the TME token securely", 5);
    }
    tmeTokenChanged = true;
  }
  if (stagedTmeSecretChanged_) {
    if (!CredentialStore::write(kTmeSecretCredentialName, stagedTmeSecret_)) {
      return fail("Unable to save the TME application secret securely", 5);
    }
    tmeSecretChanged = true;
  }
  if (stagedMouserKeyChanged_) {
    // An empty staged key means the key was cleared, so the stored one is erased.
    const bool stored = stagedMouserKey_.empty() ? CredentialStore::erase(kMouserApiKeyCredentialName)
                                                 : CredentialStore::write(kMouserApiKeyCredentialName, stagedMouserKey_);
    if (!stored) return fail("Unable to save the Mouser API key securely", 5);
    mouserKeyChanged = true;
  }
  if (backgroundChanged) {
    string startupError;
    if (!setBackgroundStartupEnabled(settingsDraft_.backgroundServiceEnabled, startupError)) {
#ifdef _WIN32
      const char* unnamed = "Unable to update Windows startup";
#else
      const char* unnamed = "Unable to update background service";
#endif
      return fail(startupError.empty() ? unnamed : startupError, 5);
    }
    startupChanged = true;
    settingsDraft_.backgroundConsentAsked = true;
  }
  if (!saveAppSettings(settingsPath_, settingsDraft_)) return fail("Unable to save Inventatory settings", 5);
  appSettingsSavePending_ = false;

  // Quick labels have a file of their own, in the data folder this save ends up with.
  if (quickLabelsChanged && !saveQuickLabels(quickLabelsPath(settingsDraft_.dataDirectory),
                                             settingsDraft_.quickLabelPresets, settingsDraft_.quickLabelRevision)) {
    const bool rollbackSaved = saveAppSettings(settingsPath_, oldSettings);
    // The draft stays, so the user can retry or pick another folder without typing it again.
    settingsDirty_ = true;
    if (dataChanged) {
      return fail(rollbackSaved ? "Unable to save Quick Labels in the selected data folder"
                                : "Unable to save Quick Labels and restore previous settings; verify the settings file",
                  7);
    }
    return fail(rollbackSaved ? "Unable to save quick-label settings"
                              : "Unable to save quick-label settings; previous settings could not be restored",
                7);
  }

  if (dataChanged) {
    settings_ = settingsDraft_;
    settings_.dataDirectory = candidatePaths.dataDirectory;
    settingsDraft_ = settings_;
    inventatoryScanConfig_ = {};
    activateWorkspaceContext(candidatePaths);
    loadInventatoryScanConfig(inventatoryScanConfigPath_, inventatoryScanConfig_);
    if (!quickLabelsChanged) {
      settingsDraft_.quickLabelPresets.clear();
      settingsDraft_.quickLabelRevision = 1;
      loadQuickLabels(quickLabelsPath_, settingsDraft_.quickLabelPresets, settingsDraft_.quickLabelRevision);
    }
    settings_.quickLabelPresets = settingsDraft_.quickLabelPresets;
    settings_.quickLabelRevision = settingsDraft_.quickLabelRevision;
    settingsDraft_ = settings_;
    keyringRefused_ = false;  // The other folder has a pairing of its own, so one more question is fine.
    loadState();
    if (inventoryRecoveryRequired_) {
      settings_ = oldSettings;
      settingsDraft_ = oldSettings;
      const bool rollbackSaved = saveAppSettings(settingsPath_, oldSettings);
      undoSystemChanges();
      clearStagedVendorCredentials();
      settingsDirty_ = false;
      if (oldContext != nullptr) {
        activateWorkspaceContext(oldContext->paths);
      } else {
        activateWorkspaceContext(oldPaths);
      }
      reloadOldFolder();
      restartOldService();
      setMessage(rollbackSaved
                     ? "The selected workspace could not be activated; the previous workspace was restored"
                     : "The selected workspace failed and previous settings could not be restored; verify settings.conf",
                 7, UiMessageSeverity::Error);
      return false;
    }
    server_.setDeviceCredentials(inventatoryScanConfig_.deviceId, inventatoryScanConfig_.token,
                                 inventatoryScanReplayStatePath(dataPath_));
  }

  settings_ = settingsDraft_;
  // A store that was turned off gets no more requests, also not for what already waits.
  const auto stopAsking = [this](auto& queue) {
    for (const auto& waiting : queue) finishScanAutoPrint(waiting.first, false);
    queue.clear();
  };
  if (!settings_.digiKeyEnabled) {
    stopAsking(digiKeyRefresh_.queue);
    stopAsking(scanDigiKeyEnrichmentQueue_);
    if (importSyncCancelFlag_ != nullptr) {
      importSyncCancelFlag_->store(true);
      importSyncCancelRequested_ = true;
    }
  }
  if (!settings_.tmeEnabled) stopAsking(tmeRefresh_.queue);
  if (!settings_.mouserEnabled) {
    stopAsking(mouserRefresh_.queue);
    mouserAnswers_.clear();
  }
  offerCacheValid_ = false;
  // The server keeps running when only labels changed, so it is told here.
  scannerLink_.setQuickLabels(settings_.quickLabelPresets, settings_.quickLabelRevision);
  applyUiAppearance(settings_.appearance);
  if (stagedDigiKeySecretChanged_) hasStoredDigiKeySecret_ = !stagedDigiKeySecret_.empty();
  if (stagedTmeTokenChanged_) hasStoredTmeToken_ = !stagedTmeToken_.empty();
  if (stagedTmeSecretChanged_) hasStoredTmeSecret_ = !stagedTmeSecret_.empty();
  if (stagedMouserKeyChanged_) hasStoredMouserKey_ = !stagedMouserKey_.empty();
  // A key was written, so the keyring is open.
  if (stagedDigiKeySecretChanged_ || stagedTmeTokenChanged_ || stagedTmeSecretChanged_ || stagedMouserKeyChanged_) keyringRefused_ = false;
  autoPrintScannedLabels_ = settings_.autoPrintScannedLabels;
  auto bridgeRestart = DeviceServiceRestart::Restarted;
  if (portChanged || dataChanged) bridgeRestart = restartDeviceService();
  // Report a failed background start after the rest of the save, so nothing is left half applied.
  bool backgroundStartFailed = false;
  bool backgroundDisabledSaved = true;
  if (backgroundChanged) {
    if (settings_.backgroundServiceEnabled) {
      const bool backgroundStarted = backgroundController_.start(true, false, [this] {
        backgroundQuitRequested_.store(true);
      });
      if (!backgroundStarted) {
        // Store the setting as off, so a later launch does not claim a service that never started.
        settings_.backgroundServiceEnabled = false;
        settingsDraft_.backgroundServiceEnabled = false;
        string startupError;
        setBackgroundStartupEnabled(false, startupError);
        backgroundStartFailed = true;
        backgroundDisabledSaved = saveAppSettings(settingsPath_, settings_);
        if (!backgroundDisabledSaved) appSettingsSavePending_ = true;
      }
    } else {
      backgroundController_.disableBackgroundMode();
    }
  }
  if (!settings_.printerQueue.empty()) {
    printerService_.setConfiguredPrinter(settings_.printerQueue);
    publishConfiguredPrinter();
    if (!printerService_.saveConfig(printerPath_)) {
      persistenceError_ = "Could not save printer settings; changes remain in memory.";
      setMessage(persistenceError_ + " Press R to retry.", 6, UiMessageSeverity::Error);
      settingsDirty_ = true;
      return false;
    }
    // Its result would hide what the save itself has to say, such as that the new folder is empty.
    if (settings_.printerQueue != oldSettings.printerQueue) {
      printerCheck_ = {false, "Checking the printer..."};
      if (!enqueuePrinterProbe(settings_.printerQueue)) {
        setMessage("Settings saved, but the printer check could not be queued", 5, UiMessageSeverity::Warning);
      }
    }
  }
  settingsDirty_ = false;
  appearancePickerOpen_ = false;
  clearStagedVendorCredentials();
  wipeSecret(bleWifiPassword_);
  if (backgroundStartFailed) {
    if (!backgroundDisabledSaved) {
      persistenceError_ = "Background service could not start and its disabled state could not be saved.";
      setMessage(persistenceError_ + " Press R to retry.", 7, UiMessageSeverity::Error);
      settingsDirty_ = true;
      return false;
    }
    setMessage("Settings saved, but the background service could not start; it was disabled", 7,
               UiMessageSeverity::Warning);
    return false;
  }
  if (!restoreNotice.empty()) {
    setMessage(restoreNotice, 8, UiMessageSeverity::Warning);
  } else if (dataChanged && (startedNew || bridgeRestart == DeviceServiceRestart::Restarted ||
                             bridgeRestart == DeviceServiceRestart::DisabledUntilPaired)) {
    setMessage(openedText(startedNew), 7, startedNew ? UiMessageSeverity::Warning : UiMessageSeverity::Success);
  } else if (portChanged || dataChanged) {
    const auto notice = settingsBridgeNotice(bridgeRestart);
    setMessage(notice.text, 4, notice.severity);
  } else if (!look_.on || page_ != Page::Onboarding) {
    setMessage("Settings saved", 4, UiMessageSeverity::Success);
  }
  return true;
}

}  // namespace inventatory
