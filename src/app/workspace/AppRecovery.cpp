// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The screen instead of an inventory that cannot be opened, and the ways out of it.

#include "App.h"

#include "app/common/AppActionSupport.h"
#include "core/text/Voice.h"
#include "core/transfer/InventoryTransfer.h"
#include "platform/security/CredentialStore.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <chrono>
#include <system_error>
#include <utility>

namespace inventatory {

using namespace std;

namespace {

// "Parts" gives "Parts restored", next to it. Somewhere else if nothing can be written there, because the
// drive is not plugged in.
filesystem::path folderForBackup(const filesystem::path& dataDirectory) {
  auto damaged = dataDirectory.lexically_normal();
  if (damaged.filename().empty()) damaged = damaged.parent_path();
  if (damaged.filename().empty() || !folderSaveProblem(damaged.parent_path()).empty()) {
    damaged = documentsInventatoryPath();
  }
  for (int number = 1;; ++number) {
    auto folder = damaged;
    folder += number == 1 ? string(" restored") : " restored " + to_string(number);
    error_code error;
    // If the name cannot be inspected, stop; the restore reports the real error.
    if (filesystem::status(folder, error).type() == filesystem::file_type::not_found || error) return folder;
  }
}

}  // namespace

void App::lockForFolder(FolderTrouble trouble) {
  folderTrouble_ = trouble;
  if (trouble == FolderTrouble::None) return;
  inventoryRecoveryRequired_ = true;
  inventoryRecoveryDetail_ = dataPath_.u8string();
  persistenceError_ = "Your inventory folder can't be opened, and nothing was changed";
}

bool App::lockIfFolderIsGone() {
  const auto trouble = folderTrouble(dataPath_);
  // Once the setup is done there was an inventory here. A new one in its place would look like lost data.
  const bool mayBeNew = trouble == FolderTrouble::Missing || trouble == FolderTrouble::NoInventory;
  if (trouble == FolderTrouble::None || (mayBeNew && settings_.completedOnboardingVersion == 0)) return false;
  lockForFolder(trouble);
  return true;
}

void App::reloadOldFolder() {
  inventatoryScanConfig_ = {};
  // loadState() takes a folder without a file for a new inventory, and makes one there.
  if (lockIfFolderIsGone()) return;
  loadInventatoryScanConfig(inventatoryScanConfigPath_, inventatoryScanConfig_);
  loadState(true);
}

void App::openFolderWhenItIsBack() {
  constexpr auto kLookEvery = chrono::seconds(2);
  const auto now = chrono::steady_clock::now();
  if (folderTrouble_ == FolderTrouble::None || recoveryQuestion_ || inputMode_ != InputMode::None ||
      now < nextFolderLook_)
    return;
  const auto trouble = folderTrouble(dataPath_);
  // A network folder that is gone can take seconds to say so, and nothing moves on the screen meanwhile.
  const auto looked = chrono::steady_clock::now();
  nextFolderLook_ = looked + max<chrono::steady_clock::duration>(kLookEvery, 5 * (looked - now));
  if (trouble == FolderTrouble::None) {
    folderTrouble_ = FolderTrouble::None;  // One try. If the file is damaged, it has to say so.
    if (!openInventatoryFolder(dataPath_))
      inventoryRecoveryDetail_ = "It's back, but it can't be read: " + inventoryPath_.u8string();
  } else if (trouble != folderTrouble_) {
    lockForFolder(trouble);
  } else {
    return;
  }
  dirty_ = true;
}

void App::handleRecoveryKey(const KeyEvent& key) {
  dirty_ = true;
  if (inputMode_ == InputMode::PathEntry) return handlePathEntryKey(key);
  const char ch = key.type == KeyType::Character ? static_cast<char>(asciiToLower(static_cast<unsigned char>(key.ch)))
                                                 : '\0';
  if (recoveryQuestion_) {
    if (ch == 'y') {
      const auto question = *exchange(recoveryQuestion_, nullopt);
      if (question.target.empty()) openInventatoryFolder(question.folder, true);
      else restoreIntoNewFolder(question.folder, question.target);
    } else if (ch == 'n' || ch == 'x' || key.type == KeyType::Escape) {
      recoveryQuestion_.reset();
    }
    return;
  }
  if (key.type == KeyType::Escape) running_ = false;
  if (ch == 'd') chooseInventatoryFolder();
}

void App::offerBackup(const filesystem::path& backup) {
  string error;
  if (!validateInventatoryBackup(backup, error)) {
    setMessage("That backup can't be used: " + error, 8, UiMessageSeverity::Error);
    return;
  }
  recoveryQuestion_ = RecoveryQuestion{backup, folderForBackup(dataPath_), inventatoryBackupParts(backup)};
}

bool App::restoreIntoNewFolder(const filesystem::path& backup, const filesystem::path& folder) {
  string error;
  if (!restoreInventatoryBackup(backup, folder, settingsPath_, error)) {
    setMessage("Nothing was restored: " + error, 8, UiMessageSeverity::Error);
    return false;
  }
  if (AppSettings restored; loadAppSettings(settingsPath_, restored)) settings_ = std::move(restored);
  // A folder of this name may have had a scanner once.
  CredentialStore::eraseForWorkspace(folder, app_actions::kInventatoryScanTokenCredential);
  if (!openInventatoryFolder(folder)) return false;
  refreshStoredCredentials();
  setMessage(restoredText(store_.items().size(), false), 8, UiMessageSeverity::Success);
  return true;
}

string App::openedText(bool wasNew) const {
  if (wasNew) return "This inventory is new and empty: " + dataPath_.u8string();
  return "Opened " + voiceCount(static_cast<int>(store_.items().size()), "part", "parts") + ": " + dataPath_.u8string();
}

string App::restoredText(size_t parts, bool pairAgain) const {
  auto text = "Backup restored: " + voiceCount(static_cast<int>(parts), "part", "parts") + ".";
  if (pairAgain) text += " Pair the scanner again.";
  if (settings_.digiKeyEnabled && !trim(settings_.digiKeyClientId).empty() && !hasStoredDigiKeySecret_) {
    text += " Type your DigiKey secret again.";
  }
  return text;
}

}  // namespace inventatory
