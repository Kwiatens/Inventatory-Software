// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - Settings page-local input routing.

#include "App.h"
#include "ui/pages/settings/SettingsPagePrivate.h"

#include "platform/security/CredentialStore.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/system/StartupRegistration.h"
#include "core/storage/InventorySqlite.h"
#include "ui/shared/AppUiShared.h"

#include <ftxui/component/screen_interactive.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

namespace inventatory {

using namespace std;
using namespace settings_page_detail;

void App::stageSelectedPrinterQueue() {
  if (stagePrinterQueueSelection(printerQueues_, printerSelection_, settingsDraft_.printerQueue, settingsDirty_)) {
    dirty_ = true;
  }
}

void App::toggleSymbolStandard() {
  settingsDraft_.symbolStandard =
      settingsDraft_.symbolStandard == SymbolStandard::Eu ? SymbolStandard::Us : SymbolStandard::Eu;
  settingsDirty_ = settingsDraftHasChanges();
  dirty_ = true;
}

void App::selectSettingsCategory(SettingsCategory category) {
  if (settingsEditingField_) {
    if (settingsFieldIsSecret()) {
      inputBuffer_.assign(inputBuffer_.size(), '\0');
      inputBuffer_.clear();
    }
    settingsEditingField_ = false;
    inputBuffer_.clear();
  }
  if (appearancePickerOpen_) closeAppearancePicker(false);
  hideVendorKeys();
  settingsCategory_ = category;
  settingsRow_ = 0;
  settingsField_ = 0;
  if (category == SettingsCategory::Printer) refreshPrinterState();
  if (category == SettingsCategory::InventatoryScan) refreshDeviceEventRecords();
  moveSettingsRow(0);
  dirty_ = true;
}

void App::moveSettingsRow(int delta) {
  const auto model = settingsPageModel();
  if (model.rows.empty()) return;
  vector<size_t> focusable;
  for (size_t index = 0; index < model.rows.size(); ++index) {
    if (model.rows[index].focusable()) focusable.push_back(index);
  }
  if (focusable.empty()) return;
  auto current = find(focusable.begin(), focusable.end(), settingsRow_);
  long position = current == focusable.end() ? 0 : static_cast<long>(current - focusable.begin());
  position = clamp<long>(position + delta, 0, static_cast<long>(focusable.size()) - 1);
  const auto previousRow = settingsRow_;
  settingsRow_ = focusable[static_cast<size_t>(position)];
  if (settingsRow_ != previousRow) hideVendorKeys();
  const auto& row = model.rows[settingsRow_];
  if (row.field >= 0) settingsField_ = row.field;
  dirty_ = true;
}

void App::activateSettingsRow() {
  const auto model = settingsPageModel();
  if (settingsRow_ >= model.rows.size()) return;
  const auto& row = model.rows[settingsRow_];
  if (row.field >= 0) settingsField_ = row.field;
  if (row.activate) {
    row.activate();
  } else {
    for (const auto& button : row.buttons) {
      if (button.enabled && button.run) {
        button.run();
        break;
      }
    }
  }
  dirty_ = true;
}

// Rows come and go with the scans, and Enter on a held scan changes stock, so the cursor follows its row.
// When that row is gone it stays in place, or on the nearest row above when it was the last one.
// The cursor outlives a visit to another page, so this runs there too.
void App::keepSettingsRow(const function<void()>& change) {
  if (settingsCategory_ != SettingsCategory::InventatoryScan) {
    change();
    return;
  }
  const auto before = settingsPageModel();
  const auto selected = settingsRow_ < before.rows.size() ? before.rows[settingsRow_].targetId : string();
  change();
  const auto model = settingsPageModel();
  for (size_t index = 0; !selected.empty() && index < model.rows.size(); ++index) {
    if (model.rows[index].targetId != selected) continue;
    settingsRow_ = index;
    return;
  }
  while (settingsRow_ > 0 && (settingsRow_ >= model.rows.size() || !model.rows[settingsRow_].focusable())) --settingsRow_;
}

void App::dropSelectedHeldScan() {
  const auto model = settingsPageModel();
  if (settingsRow_ >= model.rows.size()) return;
  for (const auto& button : model.rows[settingsRow_].buttons) {
    if (button.key == "d" && button.run) button.run();
  }
}

void App::requestSettingsDiscard() {
  if (!settingsDirty_) return;
  const auto now = time(nullptr);
  if (settingsConfirmAction_ != "discard-settings" || now > settingsConfirmUntil_) {
    settingsConfirmAction_ = "discard-settings";
    settingsConfirmUntil_ = now + 5;
    setMessage("Press Discard or Esc again to discard your unsaved settings changes", 5, UiMessageSeverity::Warning);
    return;
  }
  settingsConfirmAction_.clear();
  settingsConfirmUntil_ = 0;
  cancelSettingsDraft();
}

void App::cycleStagedPrinterQueue() {
  if (printerQueues_.empty()) {
    setMessage("No printers were found. Refresh after connecting one.", 4, UiMessageSeverity::Warning);
    return;
  }
  size_t next = 0;
  for (size_t index = 0; index < printerQueues_.size(); ++index) {
    if (printerQueues_[index].name == settingsDraft_.printerQueue) next = (index + 1) % printerQueues_.size();
  }
  printerSelection_ = next;
  stageSelectedPrinterQueue();
}

void App::handleSettingsKey(const KeyEvent& key) {
  if (appearancePickerOpen_) {
    if (key.type == KeyType::Left) {
      moveAppearancePicker(-1, 0);
    } else if (key.type == KeyType::Right) {
      moveAppearancePicker(1, 0);
    } else if (key.type == KeyType::Up) {
      moveAppearancePicker(0, 1);
    } else if (key.type == KeyType::Down) {
      moveAppearancePicker(0, -1);
    } else if (key.type == KeyType::Character && (key.ch == 'j' || key.ch == 'k')) {
      moveAppearancePicker(0, key.ch == 'j' ? -1 : 1);
    } else if (key.type == KeyType::Enter) {
      closeAppearancePicker(true);
    } else if (key.type == KeyType::Escape) {
      closeAppearancePicker(false);
    }
    return;
  }

  if (settingsEditingField_) {
    if (key.type == KeyType::Character) {
      appendKeyText(inputBuffer_, key);
      dirty_ = true;
    } else if (key.type == KeyType::Backspace) {
      if (!inputBuffer_.empty()) eraseLastCharacter(inputBuffer_);
      dirty_ = true;
    } else if (key.type == KeyType::Enter) {
      commitSettingsFieldEdit();
    } else if (key.type == KeyType::Escape) {
      if (settingsFieldIsSecret()) {
        inputBuffer_.assign(inputBuffer_.size(), '\0');
        inputBuffer_.clear();
      }
      settingsEditingField_ = false;
      inputBuffer_.clear();
      dirty_ = true;
    }
    return;
  }

  // Accelerators live in currentActions(); this handles navigation only. Moving never changes a setting.
  const auto categoryCount = static_cast<int>(settingsCategoryEntries().size());
  if (key.type == KeyType::Up || (key.type == KeyType::Character && key.ch == 'k')) {
    moveSettingsRow(-1);
  } else if (key.type == KeyType::Down || (key.type == KeyType::Character && key.ch == 'j')) {
    moveSettingsRow(1);
  } else if (key.type == KeyType::PageUp || key.type == KeyType::Home) {
    moveSettingsRow(-1000);
  } else if (key.type == KeyType::PageDown || key.type == KeyType::End) {
    moveSettingsRow(1000);
  } else if (key.type == KeyType::Left) {
    selectSettingsCategory(static_cast<SettingsCategory>(max(0, static_cast<int>(settingsCategory_) - 1)));
  } else if (key.type == KeyType::Right) {
    selectSettingsCategory(static_cast<SettingsCategory>(min(categoryCount - 1, static_cast<int>(settingsCategory_) + 1)));
  } else if (key.type == KeyType::Enter) {
    activateSettingsRow();
  } else if (key.type == KeyType::Escape) {
    if (settingsDirty_) requestSettingsDiscard();
    else changePage(Page::Stock);
  }
}

}  // namespace inventatory
