// Inventatory
// Saves the settings, with the store keys, the quick labels, and the data folder when it changes.
//
// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "core/text/SecretText.h"
#include "app/settings/SettingsNotice.h"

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
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace inventatory {

using namespace std;

namespace {

#ifdef _WIN32
constexpr const char* kStartNotChanged = "Windows didn't take the new start setting";
#else
constexpr const char* kStartNotChanged = "The background service couldn't be changed";
#endif

}  // namespace

// What a save changes outside settings.conf: the keyring, and whether the app starts with the computer.
// undo() puts it back when a later step fails.
class App::SystemChanges {
 public:
  bool writeSecret(const char* name, const string& secret) {
    const auto before = CredentialStore::lookup(name);
    if (!CredentialStore::write(name, secret)) return false;
    remember(name, before);
    return true;
  }

  bool eraseSecret(const char* name) {
    const auto before = CredentialStore::lookup(name);
    if (!CredentialStore::erase(name)) return false;
    remember(name, before);
    return true;
  }

  // Returns what went wrong, or nothing.
  string startWithComputer(bool on) {
    string error;
    if (!setBackgroundStartupEnabled(on, error)) return error.empty() ? kStartNotChanged : error;
    undo_.push_back([on] {
      string ignored;
      setBackgroundStartupEnabled(!on, ignored);
    });
    return {};
  }

  void undo() {
    for (auto step = undo_.rbegin(); step != undo_.rend(); ++step) (*step)();
    undo_.clear();
  }

 private:
  void remember(const char* name, const CredentialLookup& before) {
    undo_.push_back([name, before] { putBack(name, before); });
  }

  // A secret that couldn't be read before is left alone, because nobody knows what it was.
  static void putBack(const char* name, const CredentialLookup& before) {
    if (before.status == CredentialReadStatus::Found && before.secret.has_value()) {
      CredentialStore::write(name, *before.secret);
    } else if (before.status == CredentialReadStatus::NotFound) {
      CredentialStore::erase(name);
    }
  }

  vector<function<void()>> undo_;
};

bool App::saveSettingsDraft() {
  if (settingsDraft_.dataDirectory.empty()) {
    setMessage("Choose a folder for your inventory", 4);
    return false;
  }
  string restoreNotice;
  if (!finishRestoreInto(settingsDraft_.dataDirectory, restoreNotice)) return false;
  error_code error;
  createPrivateDirectories(settingsDraft_.dataDirectory, error);
  if (error) {
    setMessage("Couldn't make the folder: " + error.message(), 5);
    return false;
  }

  const AppSettings before = settings_;
  const auto folderBefore = workspaceContext_ != nullptr ? workspaceContext_->paths
                                                         : makeInventatoryDataPaths(dataPath_);
  const bool folderChanged = settingsDraft_.dataDirectory != dataPath_;
  const bool portChanged = settingsDraft_.deviceServicePort != before.deviceServicePort;
  const bool backgroundChanged = settingsDraft_.backgroundServiceEnabled != before.backgroundServiceEnabled;
  const bool labelsChanged = settingsDraft_.quickLabelPresets != before.quickLabelPresets;
  if (labelsChanged) {
    settingsDraft_.quickLabelRevision = before.quickLabelRevision == UINT32_MAX
                                            ? 1U
                                            : max(1U, before.quickLabelRevision + 1U);
  }
  const bool startedNew = folderChanged &&
                          !filesystem::exists(makeInventatoryDataPaths(settingsDraft_.dataDirectory).inventory, error);
  if (folderChanged && !canOpenFolderOfDraft(labelsChanged)) return false;

  SystemChanges changes;
  const bool serviceWasRunning = server_.running();
  const auto fail = [&](const string& message, int seconds) {
    changes.undo();
    if (serviceWasRunning) restartDeviceService();
    setMessage(message, seconds, UiMessageSeverity::Error);
    return false;
  };
  if (folderChanged) {
    mdnsService_.stop();
    server_.stop();
    stopWorkspaceBoundWork();
    if (!saveWhatWaits())
      return fail(persistenceError_.empty() ? "Your last changes couldn't be saved" : persistenceError_, 5);
  }
  if (const auto problem = saveKeysAndStart(changes, backgroundChanged); !problem.empty()) return fail(problem, 5);
  if (!saveAppSettings(settingsPath_, settingsDraft_)) return fail("Your settings couldn't be saved", 5);
  appSettingsSavePending_ = false;

  // Quick labels have a file of their own, in the data folder this save ends up with.
  if (labelsChanged && !saveQuickLabels(quickLabelsPath(settingsDraft_.dataDirectory), settingsDraft_.quickLabelPresets,
                                        settingsDraft_.quickLabelRevision)) {
    const bool putBack = saveAppSettings(settingsPath_, before);
    // The draft stays, so the user can retry or pick another folder without typing it again.
    if (folderChanged) {
      return fail(
          putBack
              ? "The quick labels couldn't be saved in that folder"
              : "The quick labels couldn't be saved, and neither could the settings from before. Check settings.conf",
          7);
    }
    return fail(putBack ? "The quick labels couldn't be saved"
                        : "The quick labels couldn't be saved, and neither could the settings from before",
                7);
  }
  if (folderChanged && !openFolderOfDraft(labelsChanged)) {
    settings_ = before;
    settingsDraft_ = before;
    const bool putBack = saveAppSettings(settingsPath_, before);
    changes.undo();
    clearStagedVendorCredentials();
    activateWorkspaceContext(folderBefore);
    reloadOldFolder();
    return fail(putBack ? "That folder couldn't be opened, so you are still in the one from before"
                        : "That folder couldn't be opened, and the settings from before are lost. Check settings.conf",
                7);
  }

  useSavedSettings();
  auto bridgeRestart = DeviceServiceRestart::Restarted;
  if (portChanged || folderChanged) bridgeRestart = restartDeviceService();
  // Report a failed background start after the rest of the save, so nothing is left half applied.
  const auto background = backgroundChanged ? applyBackgroundSetting() : BackgroundChange::Done;
  if (!usePrinterSetting(before.printerQueue)) return false;
  clearStagedVendorCredentials();
  wipeSecret(bleWifiPassword_);
  if (background == BackgroundChange::NotStartedNotSaved) {
    persistenceError_ = "The background service didn't start, and that isn't saved yet";
    setMessage(persistenceError_ + ". Press R to try again", 7, UiMessageSeverity::Error);
    return false;
  }
  if (background == BackgroundChange::NotStarted) {
    setMessage("Settings saved, but the background service didn't start, so it's off", 7, UiMessageSeverity::Warning);
    return false;
  }

  const bool linkIsFine = bridgeRestart == DeviceServiceRestart::Restarted ||
                          bridgeRestart == DeviceServiceRestart::DisabledUntilPaired;
  if (!restoreNotice.empty()) {
    setMessage(restoreNotice, 8, UiMessageSeverity::Warning);
  } else if (folderChanged && (startedNew || linkIsFine)) {
    setMessage(openedText(startedNew), 7, startedNew ? UiMessageSeverity::Warning : UiMessageSeverity::Success);
  } else if (portChanged || folderChanged) {
    const auto notice = settingsBridgeNotice(bridgeRestart);
    setMessage(notice.text, 4, notice.severity);
  } else if (page_ != Page::Onboarding) {
    setMessage("Settings saved", 4, UiMessageSeverity::Success);
  }
  return true;
}

// Reads the other folder completely before anything changes: one without an inventory starts a new one, but an
// inventory that is there has to load. Takes over its quick labels, unless the user has just changed them.
bool App::canOpenFolderOfDraft(bool labelsChanged) {
  const auto refuse = [this](const string& message, int seconds) {
    setMessage(message, seconds);
    return false;
  };
  error_code error;
  const auto& folder = settingsDraft_.dataDirectory;
  const auto paths = makeInventatoryDataPaths(folder);
  // Working in a backup changes its files, and then it no longer passes its own checks.
  if (filesystem::exists(folder / "manifest.tsv", error))
    return refuse("That folder is a backup. Use Restore a backup in the settings", 6);
  if (filesystem::exists(paths.inventory, error)) {
    SqliteConnection connection;
    string problem;
    InventoryStore store;
    if (!openDatabaseReadOnly(paths.inventory, connection))
      return refuse("The inventory in that folder can't be read", 5);
    if (!validateInventoryDatabase(connection, &problem)) {
      return refuse("The inventory in that folder is damaged, or this version can't read it", 6);
    }
    if (!store.load(paths.inventory)) return refuse("The inventory in that folder can't be read", 5);
  }
  vector<ActivityEntry> activities;
  if (filesystem::exists(paths.activity, error) && !loadActivities(paths.activity, activities)) {
    return refuse("The history in that folder can't be read", 5);
  }
  vector<string> labels;
  uint32_t labelRevision = settingsDraft_.quickLabelRevision;
  const bool hasLabels = filesystem::exists(quickLabelsPath(folder), error);
  if (hasLabels && !loadQuickLabels(quickLabelsPath(folder), labels, labelRevision)) {
    return refuse("The quick labels in that folder can't be read", 5);
  }
  InventatoryScanConfig scanner;
  if (filesystem::exists(paths.scanConfig, error) && !loadInventatoryScanConfig(paths.scanConfig, scanner)) {
    return refuse("The scanner settings in that folder can't be read", 5);
  }
  if (hasLabels && !labelsChanged) {
    settingsDraft_.quickLabelPresets = move(labels);
    settingsDraft_.quickLabelRevision = labelRevision;
  }

  // Scans the R1 still holds belong to this inventory, and the ones in the inbox stay behind in it.
  return outstandingScansText().empty() || saidYes("switch-with-scans");
}

// Returns what went wrong, or nothing.
string App::saveKeysAndStart(SystemChanges& changes, bool backgroundChanged) {
  if (stagedDigiKeySecretChanged_ && !changes.writeSecret(kDigiKeySecretCredentialName, stagedDigiKeySecret_)) {
    return "The DigiKey secret couldn't be saved in the keyring";
  }
  if (stagedTmeTokenChanged_ && !changes.writeSecret(kTmeTokenCredentialName, stagedTmeToken_)) {
    return "The TME token couldn't be saved in the keyring";
  }
  if (stagedTmeSecretChanged_ && !changes.writeSecret(kTmeSecretCredentialName, stagedTmeSecret_)) {
    return "The TME secret couldn't be saved in the keyring";
  }
  if (stagedMouserKeyChanged_) {
    // An empty staged key means the key was cleared, so the stored one is erased.
    const bool stored = stagedMouserKey_.empty() ? changes.eraseSecret(kMouserApiKeyCredentialName)
                                                 : changes.writeSecret(kMouserApiKeyCredentialName, stagedMouserKey_);
    if (!stored) return "The Mouser key couldn't be saved in the keyring";
  }
  if (!backgroundChanged) return {};
  const auto problem = changes.startWithComputer(settingsDraft_.backgroundServiceEnabled);
  if (problem.empty()) settingsDraft_.backgroundConsentAsked = true;
  return problem;
}

// False when the inventory there can't be used after all.
bool App::openFolderOfDraft(bool labelsChanged) {
  const auto paths = makeInventatoryDataPaths(settingsDraft_.dataDirectory);
  settings_ = settingsDraft_;
  settings_.dataDirectory = paths.dataDirectory;
  inventatoryScanConfig_ = {};
  activateWorkspaceContext(paths);
  loadInventatoryScanConfig(inventatoryScanConfigPath_, inventatoryScanConfig_);
  if (!labelsChanged) {
    settings_.quickLabelPresets.clear();
    settings_.quickLabelRevision = 1;
    loadQuickLabels(quickLabelsPath_, settings_.quickLabelPresets, settings_.quickLabelRevision);
  }
  settingsDraft_ = settings_;
  keyringRefused_ = false;  // The other folder has a pairing of its own, so one more question is fine.
  loadState();
  if (inventoryRecoveryRequired_) return false;
  server_.setDeviceCredentials(inventatoryScanConfig_.deviceId, inventatoryScanConfig_.token,
                               inventatoryScanReplayStatePath(dataPath_));
  return true;
}

// Tells the parts of the app that keep a copy of a setting.
void App::useSavedSettings() {
  settings_ = settingsDraft_;
  // Labels that still wait to print by themselves are dropped with the setting.
  if (!settings_.autoPrintScannedLabels) {
    waitingLabels_.erase(remove_if(waitingLabels_.begin(), waitingLabels_.end(),
                                   [](const WaitingLabel& label) { return label.byItself; }),
                         waitingLabels_.end());
    waitingRackLabels_.erase(remove_if(waitingRackLabels_.begin(), waitingRackLabels_.end(),
                                       [](const auto& each) { return each.second; }),
                             waitingRackLabels_.end());
  }
  // A store that was turned off gets no more requests, also not for what already waits.
  const auto stopAsking = [this](auto& queue) {
    for (const auto& waiting : queue) finishScanAutoPrint(waiting.first, false);
    queue.clear();
  };
  if (!settings_.digiKeyEnabled) {
    stopAsking(digiKeyRefresh_.queue);
    stopAsking(scanDigiKeyEnrichmentQueue_);
    stopImportLookup();
  }
  if (!settings_.tmeEnabled) stopAsking(tmeRefresh_.queue);
  if (!settings_.mouserEnabled) {
    stopAsking(mouserRefresh_.queue);
    mouserAnswers_.clear();
  }
  offerCacheValid_ = false;
  // The server keeps running when only labels changed, so it is told here.
  scannerLink_.setQuickLabels(settings_.quickLabelPresets, settings_.quickLabelRevision);
  if (stagedDigiKeySecretChanged_) hasStoredDigiKeySecret_ = !stagedDigiKeySecret_.empty();
  if (stagedTmeTokenChanged_) hasStoredTmeToken_ = !stagedTmeToken_.empty();
  if (stagedTmeSecretChanged_) hasStoredTmeSecret_ = !stagedTmeSecret_.empty();
  if (stagedMouserKeyChanged_) hasStoredMouserKey_ = !stagedMouserKey_.empty();
  // A key was written, so the keyring is open.
  if (stagedDigiKeySecretChanged_ || stagedTmeTokenChanged_ || stagedTmeSecretChanged_ || stagedMouserKeyChanged_)
    keyringRefused_ = false;
}

App::BackgroundChange App::applyBackgroundSetting() {
  if (!settings_.backgroundServiceEnabled) {
    backgroundController_.disableBackgroundMode();
    return BackgroundChange::Done;
  }
  if (backgroundController_.start(true, false, [this] { backgroundQuitRequested_.store(true); }))
    return BackgroundChange::Done;
  // Store the setting as off, so a later launch does not claim a service that never started.
  settings_.backgroundServiceEnabled = false;
  settingsDraft_.backgroundServiceEnabled = false;
  string ignored;
  setBackgroundStartupEnabled(false, ignored);
  if (saveAppSettings(settingsPath_, settings_)) return BackgroundChange::NotStarted;
  appSettingsSavePending_ = true;
  return BackgroundChange::NotStartedNotSaved;
}

bool App::usePrinterSetting(const string& printerBefore) {
  if (settings_.printerQueue.empty()) return true;
  printerService_.setConfiguredPrinter(settings_.printerQueue);
  publishConfiguredPrinter();
  if (!printerService_.saveConfig(printerPath_)) {
    persistenceError_ = "The printer settings aren't saved yet";
    setMessage(persistenceError_ + ". Press R to try again", 6, UiMessageSeverity::Error);
    return false;
  }
  // A check that isn't needed would hide what the save itself has to say, such as that the new folder is empty.
  if (settings_.printerQueue != printerBefore) {
    printerCheck_ = {false, "Checking the printer..."};
    if (!enqueuePrinterProbe(settings_.printerQueue)) {
      setMessage("Settings saved, but the printer couldn't be checked", 5, UiMessageSeverity::Warning);
    }
  }
  return true;
}

}  // namespace inventatory
