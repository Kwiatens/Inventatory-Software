// Inventatory
// Starts the app with a small sample inventory in a folder of its own, to try a change without touching your own parts.
//
//   inventatory_sample             uses the folder "sample" next to this program
//   inventatory_sample <folder>    uses another one
//
// What you do in the app stays in that folder. Delete it to start over.
//
// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/bom/BomProjectStore.h"
#include "core/inventory/Inventory.h"
#include "core/settings/AppSettings.h"
#include "platform/system/Environment.h"

#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

using namespace inventatory;

namespace {

namespace fs = std::filesystem;

InventoryItem part(const std::string& number, const std::string& name, const std::string& maker,
                   const std::string& category, int quantity, std::vector<Parameter> parameters) {
  InventoryItem item;
  item.id = "sample-" + toLower(number);
  item.partName = name;
  item.manufacturer = maker;
  item.category = category;
  item.quantity = quantity;
  item.parameters = std::move(parameters);
  item.sku = item.vendorMetadata.manufacturerPartNumber = number;
  item.syncStatus = kManualSyncStatus;
  item.createdAt = item.lastUpdated = std::time(nullptr);
  return item;
}

InventoryItem resistor(const std::string& number, const std::string& value, int quantity) {
  return part(number, "RES " + value + " OHM 1% 1/10W 0603", "Yageo", "Resistors", quantity,
              {{"Resistance", value + "Ohms"}, {"Tolerance", "±1%"}, {"Package / Case", "0603"}});
}

InventoryItem capacitor(const std::string& number, const std::string& value, int quantity) {
  return part(number, "CAP CER " + value + " 50V X7R 0603", "Samsung", "Capacitors", quantity,
              {{"Capacitance", value},
               {"Voltage - Rated", "50V"},
               {"Temperature Coefficient", "X7R"},
               {"Package / Case", "0603"}});
}

std::vector<InventoryItem> sampleParts() {
  std::vector<InventoryItem> parts = {
      resistor("RC0603FR-07100RL", "100", 240),
      resistor("RC0603FR-071KL", "1k", 180),
      resistor("RC0603FR-074K7L", "4.7k", 80),
      resistor("RC0603FR-0710KL", "10k", 120),
      resistor("RC0603FR-07100KL", "100k", 3),
      capacitor("CL10B103KB8NNNC", "10 nF", 90),
      capacitor("CL10B104KB8NNNC", "0.1 µF", 300),
      capacitor("CL10B105KB8NNNC", "1 µF", 45),
      part("1N4148W-7-F", "DIODE STANDARD 100V 300MA SOD123", "Diodes Incorporated", "Diodes", 50,
           {{"Voltage - DC Reverse (Vr) (Max)", "100V"}, {"Package / Case", "SOD-123"}}),
      part("LTST-C190GKT", "LED GREEN CLEAR 0603", "Lite-On", "LEDs", 25,
           {{"Color", "Green"}, {"Package / Case", "0603"}}),
      part("NE555DR", "IC OSC SINGLE TIMER 100KHZ 8SOIC", "Texas Instruments", "Integrated Circuits", 6,
           {{"Package / Case", "8-SOIC"}}),
      part("M3X8", "M3 x 8 mm screw", "Generic", "Hardware", 200, {}),
  };
  parts.back().location = "Drawer 4";
  parts.back().rackAssignment = RackAssignmentMode::Manual;
  return parts;
}

// Most of its lines are in stock. One has to be bought.
BomProject sampleProject() {
  BomProject project;
  project.id = "sample-blinker";
  project.name = "Blinker";
  project.createdAt = project.lastOpened = std::time(nullptr);
  project.bomText =
      "Reference,Value,Footprint,Quantity\n"
      "\"R1,R2\",10k,R_0603_1608Metric,2\n"
      "R3,1k,R_0603_1608Metric,1\n"
      "\"C1,C2\",100nF,C_0603_1608Metric,2\n"
      "C3,10uF,C_0805_2012Metric,1\n"
      "D1,LTST-C190GKT,LED_0603_1608Metric,1\n"
      "U1,NE555DR,SOIC-8_3.9x4.9mm_P1.27mm,1\n";
  return project;
}

fs::path settingsPath(const fs::path& folder) { return folder / "config" / "Inventatory" / "settings.conf"; }

// The settings come last, because without them the app looks for your own inventory.
bool makeSample(const fs::path& folder) {
  std::error_code error;
  fs::create_directories(folder / "data", error);
  if (!error) fs::create_directories(settingsPath(folder).parent_path(), error);
  if (error) return false;
  const auto database = folder / "data" / "inventory.db";
  InventoryStore store;
  store.items() = sampleParts();
  reconcileRackAssignments(store);
  const auto project = sampleProject();
  if (!store.save(database) || !saveBomProjects(database, {project}, {project.id})) return false;
  AppSettings settings;
  settings.dataDirectory = folder / "data";
  settings.completedOnboardingVersion = 1;
  settings.backgroundConsentAsked = true;
  settings.updateChecksEnabled = false;
  settings.deviceServicePort = 18080;  // your own Inventatory may be using 8080
  return saveAppSettings(settingsPath(folder), settings);
}

#ifdef _WIN32
// The startup entry and the store keys belong to the Windows account, so the sample would change your own.
bool canBeKeptApart(const fs::path&) {
  if (!fs::exists(appSettingsPath())) return true;
  std::cerr << "You already use Inventatory on this Windows account, and the sample would change its settings.\n"
               "Try it on another account.\n";
  return false;
}

int startApp(const fs::path& app, const fs::path& folder) {
  _wputenv_s(L"LOCALAPPDATA", (folder / "config").c_str());
  _wputenv_s(L"USERPROFILE", folder.c_str());
  for (const auto* name : {L"OneDrive", L"OneDriveConsumer", L"OneDriveCommercial"}) _wputenv_s(name, L"");
  const auto quoted = L'"' + app.wstring() + L'"';
  const auto result = _wspawnl(_P_WAIT, app.c_str(), quoted.c_str(), nullptr);
  if (result != -1) return static_cast<int>(result);
  std::cerr << "Can't start " << app << '\n';
  return 1;
}
#else
// The app only takes a private folder for its lock. Without one it would use yours and close your own Inventatory.
bool canBeKeptApart(const fs::path& folder) {
  std::error_code error;
  fs::create_directories(folder / "run", error);
  if (!error) fs::permissions(folder / "run", fs::perms::owner_all, error);
  if (!error && fs::status(folder / "run", error).permissions() == fs::perms::owner_all) return true;
  std::cerr << "Can't make a private folder in " << folder << ". Try a folder on another drive.\n";
  return false;
}

int startApp(const fs::path& app, const fs::path& folder) {
  // Wayland looks for its socket in the folder that changes below.
  const auto display = environmentValue("WAYLAND_DISPLAY").value_or("");
  const auto runtime = environmentValue("XDG_RUNTIME_DIR").value_or("");
  if (!display.empty() && !runtime.empty()) setenv("WAYLAND_DISPLAY", (fs::path(runtime) / display).c_str(), 1);
  setenv("HOME", folder.c_str(), 1);
  setenv("XDG_CONFIG_HOME", (folder / "config").c_str(), 1);
  setenv("XDG_DATA_HOME", (folder / "share").c_str(), 1);
  setenv("XDG_DESKTOP_DIR", (folder / "desktop").c_str(), 1);
  setenv("XDG_RUNTIME_DIR", (folder / "run").c_str(), 1);
  setenv("DBUS_SESSION_BUS_ADDRESS", ("unix:path=" + (folder / "run" / "none").string()).c_str(), 1);  // no keyring
  execl(app.c_str(), app.c_str(), static_cast<char*>(nullptr));
  std::cerr << "Can't start " << app << '\n';
  return 1;
}
#endif

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
  wchar_t* program = nullptr;
  _get_wpgmptr(&program);
  const auto app = fs::path(program).parent_path() / "inventatory.exe";
#else
int main(int argc, char** argv) {
  const auto app = currentExecutablePath().parent_path() / "inventatory";
#endif
  const auto folder = argc > 1 ? fs::absolute(argv[1]) : app.parent_path() / "sample";
  const bool isNew = !fs::exists(settingsPath(folder));
  if (isNew && fs::exists(folder / "data")) {
    std::cerr << folder << " has data in it, but it isn't a complete sample. Use another folder.\n";
    return 1;
  }
  if (!canBeKeptApart(folder)) return 1;
  if (isNew && !makeSample(folder)) {
    std::cerr << "Can't write the sample inventory in " << folder << '\n';
    return 1;
  }
  return startApp(app, folder);
}
