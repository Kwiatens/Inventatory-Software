// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "app/common/AppActionSupport.h"

#include "ui/shared/AppUiShared.h"

#include <algorithm>

namespace inventatory {

using namespace std;
using namespace app_actions;

void App::logActivity(const string& kind, const string& message) {
  appendActivity(activities_, makeActivity(kind, message));
  saveActivitiesChecked();
  dirty_ = true;
}

void App::deletePart(const string& itemId) {
  auto& items = store_.items();
  const auto part = find_if(items.begin(), items.end(), [&](const InventoryItem& item) { return item.id == itemId; });
  if (part == items.end()) return;
  const auto name = part->partName;
  items.erase(part);
  logActivity("delete", name + " deleted");
  saveState();
}

void App::openCurrentUrl(const string& url, const string& label) {
  if (openUrl(url)) setMessage("Opened the " + label + " in your browser", 3);
  else setMessage("The " + label + " couldn't be opened. Your browser didn't answer", 4, UiMessageSeverity::Warning);
}

void App::openHelp(const string& topic) {
  openCurrentUrl("https://inventatory.kwiatens.com/help/" + topic, "help page");
}

}  // namespace inventatory
