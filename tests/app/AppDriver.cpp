// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "support/TestSupport.h"
#include "app/AppDriver.h"
#include "app/StandIns.h"

#include "app/settings/AppSettings.h"

#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>

using namespace inventatory;
using namespace std;

namespace inventatory_test {

namespace {

void setVariable(const string& name, const optional<string>& value) {
#ifdef _WIN32
  _putenv_s(name.c_str(), value.value_or("").c_str());
#else
  if (value.has_value()) setenv(name.c_str(), value->c_str(), 1);
  else unsetenv(name.c_str());
#endif
}

}  // namespace

AppFolder::AppFolder(const string& name) : root_(testTempRoot() / ("app-" + name)) {
  error_code ignored;
  filesystem::remove_all(root_, ignored);
  filesystem::create_directories(data());

  // Without a display every file dialog turns into a path that the test can type.
  const vector<pair<string, optional<string>>> variables = {
      {"XDG_CONFIG_HOME", (root_ / "config").u8string()}, {"XDG_DATA_HOME", (root_ / "share").u8string()},
      {"LOCALAPPDATA", (root_ / "config").u8string()},    {"DISPLAY", nullopt},
      {"WAYLAND_DISPLAY", nullopt},
  };
  for (const auto& [variable, value] : variables) {
    const char* before = getenv(variable.c_str());
    environment_.emplace_back(variable, before == nullptr ? nullopt : optional<string>(before));
    setVariable(variable, value);
  }

  AppSettings settings;
  settings.dataDirectory = data();
  settings.completedOnboardingVersion = 1;
  filesystem::create_directories(appSettingsDirectory());
  assert(saveAppSettings(appSettingsPath(), settings));
  resetStandIns();
}

AppFolder::~AppFolder() {
  for (const auto& [variable, value] : environment_) setVariable(variable, value);
}

void AppFolder::save(const vector<InventoryItem>& items) const {
  InventoryStore store;
  store.items() = items;
  ensureInventoryIdentifiers(store.items());
  assert(store.save(database()));
  assert(ensureInventoryCommitHistory(database(), store));
}

InventoryStore AppFolder::loadFrom(const filesystem::path& folder) {
  InventoryStore store;
  assert(store.load(folder / "inventory.db"));
  return store;
}

optional<int> AppFolder::count(const string& itemId) const {
  const auto store = load();
  const auto* item = store.findById(itemId);
  return item == nullptr ? nullopt : optional<int>(item->quantity);
}

AppDriver::AppDriver(const AppFolder&) : app_(make_unique<App>(false, background_)) {}

void AppDriver::press(const string& characters) {
  for (const char ch : characters) app_->handleKey({KeyType::Character, ch, string(1, ch)});
}

void AppDriver::press(KeyType key, int times) {
  for (int count = 0; count < times; ++count) app_->handleKey({key, '\0', {}});
}

void AppDriver::tick() { app_->processBackgroundWork(); }

bool AppDriver::waitUntil(const function<bool()>& done) {
  const auto deadline = chrono::steady_clock::now() + chrono::seconds(10);
  while (!done()) {
    if (chrono::steady_clock::now() > deadline) return false;
    tick();
    this_thread::sleep_for(chrono::milliseconds(2));
  }
  return true;
}

string AppDriver::screen() const {
  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(140), ftxui::Dimension::Fixed(45));
  ftxui::Render(screen, app_->renderUi());
  string text;
  for (int y = 0; y < screen.dimy(); ++y) {
    for (int x = 0; x < screen.dimx(); ++x) text += screen.at(x, y).empty() ? " " : screen.at(x, y);
    text += '\n';
  }
  return text;
}

}  // namespace inventatory_test
