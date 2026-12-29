// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "support/TestSupport.h"
#include "app/AppDriver.h"
#include "app/StandIns.h"
#include "support/InventoryFixtures.h"
#include "support/DiskFaults.h"

#include "app/common/AppActionSupport.h"
#include "app/settings/AppSettings.h"
#include "core/scanner/InventatoryScanProtocol.h"
#include "platform/security/CredentialStore.h"

#include <ftxui/component/mouse.hpp>
#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>
#include <ftxui/screen/terminal.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>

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
      {"XDG_CONFIG_HOME", (root_ / "config").u8string()},
      {"XDG_DATA_HOME", (root_ / "share").u8string()},
      {"LOCALAPPDATA", (root_ / "config").u8string()},
      {"DISPLAY", nullopt},
      {"WAYLAND_DISPLAY", nullopt},
      // Nothing listens there, so an update check that a test starts ends on this computer.
      {"https_proxy", string("http://127.0.0.1:1")},
  };
  for (const auto& [variable, value] : variables) {
    const char* before = getenv(variable.c_str());
    environment_.emplace_back(variable, before == nullptr ? nullopt : optional<string>(before));
    setVariable(variable, value);
  }

  AppSettings settings;
  settings.dataDirectory = data();
  settings.completedOnboardingVersion = 1;
  settings.updateChecksEnabled = false;
  filesystem::create_directories(appSettingsDirectory());
  assert(saveAppSettings(appSettingsPath(), settings));
  resetStandIns();
  assert(CredentialStore::writeForWorkspace(data(), app_actions::kInventatoryScanTokenCredential, string(64, 'a')));
  DiskFaults::install();  // so a test can break the disk while the app runs
}

AppFolder::~AppFolder() {
  for (const auto& [variable, value] : environment_) setVariable(variable, value);
}

void AppFolder::save(const vector<InventoryItem>& items) const {
  InventoryStore store;
  store.items() = items;
  ensureInventoryIdentifiers(store.items());
  reconcileRackAssignments(store);  // as the app leaves it, so its first save changes nothing else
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

void AppFolder::scan(const string& itemId, int delta) {
  const auto store = load();
  const auto* item = store.findById(itemId);
  assert(item != nullptr);
  scanCode("inventory.adjust", item->machineCode, delta);
}

void AppFolder::scanBag(const string& digiKeyNumber, const string& manufacturerNumber, int pieces) {
  scanCode("inventory.receive", digiKeyBagCode(digiKeyNumber, manufacturerNumber), pieces);
}

void AppFolder::setUpStores(bool enabled) {
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.digiKeyClientId = "my-id";
  settings.digiKeyEnabled = settings.tmeEnabled = settings.mouserEnabled = enabled;
  assert(saveAppSettings(appSettingsPath(), settings));
  for (const char* key : {"digikey-client-secret", "tme-app-token", "tme-app-secret", "mouser-api-key"}) {
    keyring().secrets[key] = "my-secret";
  }
}

void AppFolder::scanCode(const string& type, const string& code, int value) {
  const auto id = "scan-" + to_string(++scans_);
  DeviceSyncRequest request;
  request.protocolVersion = 1;
  request.requestId = id + "-sync";
  request.deviceId = "device-a";
  request.events = {{id, type, code, value, ""}};
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(database(), request, response, error));
  assert(response.acceptedEventIds.size() == 1);
}

AppDriver::AppDriver(const AppFolder&) : app_(make_unique<App>(false, background_)) {
  setTestPicture([this] { return screen(); });
}

AppDriver::~AppDriver() { setTestPicture(nullptr); }

void AppDriver::press(const string& characters) {
  for (const char ch : characters) app_->handleKey({KeyType::Character, ch, string(1, ch)});
}

void AppDriver::press(KeyType key, int times) {
  for (int count = 0; count < times; ++count) app_->handleKey({key, '\0', {}});
}

void AppDriver::setCount(int count) {
  press("a" + to_string(count));
  press(KeyType::Enter);
}

void AppDriver::take(int pieces) {
  press("t" + to_string(pieces));
  press(KeyType::Enter);
}

void AppDriver::action(const string& name) {
  press(" ");
  assert(shows("Type to find an action"));
  press(name);
  assert(!shows("Nothing here is called that"));
  press(KeyType::Enter);
}

void AppDriver::pressBehindFileWindow(const function<void()>& opens, const string& typed) {
  vector<function<void()>> waiting;
  app_->setAfterWaitingInput([&](function<void()> task) { waiting.push_back(move(task)); });
  desktop().typedBehindWindow = typed;
  opens();
  press(typed);  // As if these were read just before the window opened, so they wait in the queue of the loop,
  for (const auto& task : waiting) task();       // and behind them is what the app has put there.
  press(exchange(desktop().typedBehindWindow, {}));  // Then the loop reads the terminal.
  app_->setAfterWaitingInput({});
}

void AppDriver::openSetting(const string& words) {
  press("15/" + words);
  assert(!shows("No setting has this name"));
  press(KeyType::Enter, 2);
}

void AppDriver::openFile(const filesystem::path& file) {
  desktop().pick = file;
  press("1n");
  press(KeyType::Enter);
}

void AppDriver::click(const string& text) {
  const auto lines = screen();
  const auto found = lines.find(text);
  setTestNote("click on " + text);
  assert(found != string::npos);
  const auto start = lines.rfind('\n', found);
  const auto before = lines.substr(start == string::npos ? 0 : start + 1,
                                   found - (start == string::npos ? 0 : start + 1));
  ftxui::Mouse mouse;
  mouse.button = ftxui::Mouse::Left;
  mouse.motion = ftxui::Mouse::Pressed;
  mouse.y = static_cast<int>(count(lines.begin(), lines.begin() + static_cast<ptrdiff_t>(found), '\n'));
  // Each cell is one character, but a line of a frame takes more than one byte.
  mouse.x = static_cast<int>(count_if(before.begin(), before.end(), [](char ch) { return (ch & 0xC0) != 0x80; }));
  assert(app_->handleMouse(mouse));
  setTestNote("");
}

void AppDriver::scannerReports(int scansLeft) {
  DeviceSyncRequest request;
  request.protocolVersion = 1;
  request.requestId = "report";
  request.deviceId = "device-a";
  request.queueDepth = scansLeft;
  DeviceSyncResponse response;
  string error;
  assert(app_->scannerLink().handleSync(request, response, error));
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

double AppDriver::contrastOf(const string& sign) const {
  ftxui::Terminal::SetColorSupport(ftxui::Terminal::Color::TrueColor);
  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(140), ftxui::Dimension::Fixed(45));
  ftxui::Render(screen, app_->renderUi());
  // A colour prints itself as "38;2;red;green;blue".
  const auto brightness = [](const ftxui::Color& color) {
    istringstream numbers(color.Print(false));
    string number;
    vector<double> parts;
    while (getline(numbers, number, ';')) parts.push_back(stod(number) / 255.0);
    assert(parts.size() == 5);
    const auto linear = [](double part) { return part <= 0.03928 ? part / 12.92 : pow((part + 0.055) / 1.055, 2.4); };
    return 0.2126 * linear(parts[2]) + 0.7152 * linear(parts[3]) + 0.0722 * linear(parts[4]) + 0.05;
  };
  double lowest = 0.0;
  for (int y = 0; y < screen.dimy(); ++y) {
    for (int x = 0; x < screen.dimx(); ++x) {
      const auto& pixel = screen.PixelAt(x, y);
      if (pixel.character != sign) continue;
      const auto front = brightness(pixel.foreground_color);
      const auto back = brightness(pixel.background_color);
      const auto contrast = max(front, back) / min(front, back);
      lowest = lowest == 0.0 ? contrast : min(lowest, contrast);
    }
  }
  assert(lowest > 0.0);  // otherwise the sign isn't on the screen
  return lowest;
}

}  // namespace inventatory_test
