// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Choosing a file or folder: the desktop's dialog, or a typed path when there is none.

#include "App.h"
#include "core/storage/PrivateFiles.h"

#include "import/csv/CsvFormat.h"
#include "platform/system/Console.h"
#include "platform/system/Environment.h"
#include "ui/shared/AppUiShared.h"

#include <system_error>
#include <utility>

namespace inventatory {

using namespace std;

namespace {

// The end of a long path, so the part being typed stays on screen.
string visibleTail(const string& text) {
  constexpr size_t kVisibleBytes = 56;
  if (text.size() <= kVisibleBytes) return text;
  auto start = text.size() - kVisibleBytes;
  while (start < text.size() && (static_cast<unsigned char>(text[start]) & 0xC0U) == 0x80U) ++start;
  return "..." + text.substr(start);
}

}  // namespace

void App::choosePath(PathDialogResult result, const filesystem::path& selected, PathPrompt prompt) {
  if (result != PathDialogResult::Unavailable && afterWaitingInput_) {
    discardTypedInput();
    ++droppingInput_;
    afterWaitingInput_([this] { --droppingInput_; });
  }
  if (result == PathDialogResult::Chosen && !selected.empty()) {
    prompt.chosen(selected);
    return;
  }
  if (result != PathDialogResult::Unavailable) {
    setMessage(prompt.cancelled, 2);
    return;
  }
  pathPrompt_ = move(prompt);
  pathPromptConfirm_.clear();
  inputBuffer_ = pathPrompt_.kind == PathKind::SaveFile
                     ? (selected.empty() ? "~/Inventatory." + pathPrompt_.extension : selected.u8string())
                     : string();
  inputMode_ = InputMode::PathEntry;
  setMessage("No file dialog is available here. Type the full path", 6);
}

void App::handlePathEntryKey(const KeyEvent& key) {
  if (key.type == KeyType::Escape) {
    inputBuffer_.clear();
    inputMode_ = InputMode::None;
    setMessage(exchange(pathPrompt_, {}).cancelled, 2);
    return;
  }
  if (key.type == KeyType::Character || key.type == KeyType::Backspace) {
    if (key.type == KeyType::Character) appendKeyText(inputBuffer_, key);
    else eraseLastCharacter(inputBuffer_);
    pathPromptConfirm_.clear();
    dirty_ = true;
    return;
  }
  if (key.type != KeyType::Enter) return;

  auto path = parseTypedPath(inputBuffer_, homeDirectory());
  if (!path) {
    setMessage("Type a full path, starting from the root folder or ~", 5);
    return;
  }
  if (pathPrompt_.kind == PathKind::SaveFile && !pathPrompt_.extension.empty() && path->extension().empty()) {
    *path += filesystem::u8path("." + pathPrompt_.extension);
  }
  const bool confirmed = !pathPromptConfirm_.empty() && pathPromptConfirm_ == *path;
  error_code error;
  const auto status = filesystem::status(*path, error);
  const bool exists = filesystem::exists(status);
  if (error && status.type() != filesystem::file_type::not_found) {
    setMessage("Unable to open " + path->u8string() + ": " + error.message(), 6);
    return;
  }
  switch (pathPrompt_.kind) {
    case PathKind::OpenFile:
      if (!filesystem::is_regular_file(status)) {
        setMessage("There is no file at " + path->u8string(), 5);
        return;
      }
      break;
    case PathKind::ExistingFolder:
    case PathKind::Folder:
      if (exists && !filesystem::is_directory(status)) {
        setMessage("That is a file, not a folder", 5);
        return;
      }
      if (exists) break;
      if (pathPrompt_.kind == PathKind::ExistingFolder) {
        setMessage("There is no folder at " + path->u8string(), 5);
        return;
      }
      if (!confirmed) {
        pathPromptConfirm_ = *path;
        setMessage("That folder does not exist. Press Enter again to create it", 8);
        return;
      }
      if (!createPrivateDirectories(*path, error) && error) {
        setMessage("Unable to create the folder: " + error.message(), 6);
        return;
      }
      break;
    case PathKind::SaveFile:
      if (exists && !filesystem::is_regular_file(status)) {
        setMessage("That is a folder. Add a file name", 5);
        return;
      }
      if (exists && !confirmed) {
        pathPromptConfirm_ = *path;
        setMessage(path->filename().u8string() + " already exists. Press Enter again to replace it", 8);
        return;
      }
      if (!filesystem::is_directory(path->parent_path(), error)) {
        setMessage("There is no folder at " + path->parent_path().u8string(), 5);
        return;
      }
      break;
  }
  inputBuffer_.clear();
  inputMode_ = InputMode::None;
  pathPromptConfirm_.clear();
  dirty_ = true;
  // The callback may ask for another path.
  const auto prompt = exchange(pathPrompt_, {});
  prompt.chosen(*path);
}

string App::pathPromptText() const {
  return pathPrompt_.label + ": " + visibleTail(inputBuffer_) + "_";
}

ftxui::Elements App::pathPromptRows() const {
  ftxui::Elements rows;
  if (inputMode_ == InputMode::PathEntry) {
    rows.push_back(styledText(pathPromptText(), uiLinkColor()));
    rows.push_back(styledText("Enter accept   Esc cancel", uiMutedText()));
  }
  if (messageVisible()) rows.push_back(styledText(message_, uiSecondaryText()));
  return rows;
}

}  // namespace inventatory
