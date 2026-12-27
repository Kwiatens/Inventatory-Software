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

ftxui::Element recoveryText(const string& text, ftxui::Color color) {
  return ftxui::paragraph(text) | ftxui::color(color);
}

}  // namespace

void App::lockForFolder(FolderTrouble trouble) {
  folderTrouble_ = trouble;
  if (trouble == FolderTrouble::None) return;
  inventoryRecoveryRequired_ = true;
  inventoryRecoveryDetail_ = dataPath_.u8string();
  persistenceError_ = "The inventory folder cannot be opened. Nothing was changed.";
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
  if (folderTrouble_ == FolderTrouble::None || recoveryQuestion_ || inputMode_ != InputMode::None || now < nextFolderLook_) return;
  const auto trouble = folderTrouble(dataPath_);
  // A network folder that is gone can take seconds to say so, and nothing moves on the screen meanwhile.
  const auto looked = chrono::steady_clock::now();
  nextFolderLook_ = looked + max<chrono::steady_clock::duration>(kLookEvery, 5 * (looked - now));
  if (trouble == FolderTrouble::None) {
    folderTrouble_ = FolderTrouble::None;  // One try. If the file is damaged, it has to say so.
    if (!openInventatoryFolder(dataPath_)) inventoryRecoveryDetail_ = "It is back, but it cannot be read: " + inventoryPath_.u8string();
  } else if (trouble != folderTrouble_) {
    lockForFolder(trouble);
  } else {
    return;
  }
  dirty_ = true;
}

void App::handleRecoveryKey(const KeyEvent& key) {
  dirty_ = true;
  if (inputMode_ == InputMode::PathEntry) {
    handlePathEntryKey(key);
    return;
  }
  const char ch = key.type == KeyType::Character ? static_cast<char>(asciiToLower(static_cast<unsigned char>(key.ch))) : '\0';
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
    setMessage("That backup cannot be used: " + error, 8, UiMessageSeverity::Error);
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
  if (AppSettings restored; loadAppSettings(settingsPath_, restored)) settings_ = restored;
  // A folder of this name may have had a scanner once.
  CredentialStore::eraseForWorkspace(folder, app_actions::kInventatoryScanTokenCredential);
  if (!openInventatoryFolder(folder)) return false;
  applyUiAppearance(settings_.appearance);
  refreshStoredCredentials();
  setMessage(restoredText(store_.items().size(), false), 8, UiMessageSeverity::Success);
  return true;
}

ftxui::Element App::renderRecoveryUi() const {
  string title = "Your inventory cannot be opened";
  string hint = "Nothing was changed. Inventatory stays closed, so that nothing gets lost.";
  switch (folderTrouble_) {
    case FolderTrouble::Missing:
      title = "Your inventory folder is not there";
      hint = "Is it on a drive? Plug the drive in, and Inventatory opens it by itself.";
      break;
    case FolderTrouble::NoInventory:
      title = "There is no inventory in your folder";
      hint = "Is it on a drive? Plug the drive in, and Inventatory opens it by itself.";
      break;
    case FolderTrouble::NoAccess:
      title = "You are not allowed to open this inventory";
      hint = "It may belong to another user of this computer. Every user needs a folder of their own.";
      break;
    case FolderTrouble::Unreachable:
      title = "Your inventory folder does not answer";
      hint = "Is it on a drive or in the network? Inventatory opens it as soon as it answers.";
      break;
    case FolderTrouble::None:
      break;
  }
  ftxui::Elements rows = {
      ftxui::filler(),
      styledText(title, uiDangerColor()),
      ftxui::separator(),
      recoveryText(inventoryRecoveryDetail_, uiTitleColor()),
      styledText(hint, uiSecondaryText()),
      styledText("", uiMutedText()),
  };
  if (recoveryQuestion_ && recoveryQuestion_->target.empty()) {
    rows.push_back(styledText("There is no inventory in this folder. Start a new, empty one there?", uiWarnColor()));
    rows.push_back(recoveryText(recoveryQuestion_->folder.u8string(), uiTitleColor()));
    rows.push_back(styledText("Y start a new one   Esc no", uiAccentColor()));
  } else if (recoveryQuestion_) {
    const auto parts = recoveryQuestion_->parts;
    rows.push_back(styledText((parts < 0 ? string("This is a backup.") : "This is a backup with " + voiceCount(parts, "part", "parts") + ".") +
                                  " Bring it back into a new folder?",
                              uiWarnColor()));
    rows.push_back(recoveryText(recoveryQuestion_->target.u8string(), uiTitleColor()));
    rows.push_back(styledText("The old folder stays as it is.", uiSecondaryText()));
    rows.push_back(styledText("Y bring it back   Esc no", uiAccentColor()));
  } else if (inputMode_ != InputMode::PathEntry) {
    rows.push_back(styledText("D open another folder or a backup   Esc quit", uiAccentColor()));
  }
  for (auto& row : pathPromptRows()) rows.push_back(move(row));
  rows.push_back(ftxui::filler());
  return ftxui::vbox(move(rows)) | ftxui::border | ftxui::bgcolor(uiCanvasBg());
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
