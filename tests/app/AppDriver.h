// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Runs the whole App in a test, without a terminal: press keys, let the background work finish, read
// the screen, then look at the database.
//
//   AppFolder folder("receive");              // a home folder for this test
//   folder.save({mergeTestItem("r1", "10k", 5)});
//   AppDriver app(folder);
//   app.press("a8");
//   app.press(KeyType::Enter);
//   assert(folder.count("r1") == 8);
//
// Only one AppFolder may exist at a time, because App finds its folders through the environment.
#pragma once

#include "App.h"
#include "core/inventory/Inventory.h"
#include "platform/system/BackgroundController.h"
#include "platform/system/Console.h"

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace inventatory_test {

// The settings folder and the inventory folder of one test. First setup is done, and the token of the
// scanner is in the keyring, as on a computer that has run the app before.
class AppFolder {
 public:
  explicit AppFolder(const std::string& name);
  ~AppFolder();
  AppFolder(const AppFolder&) = delete;
  AppFolder& operator=(const AppFolder&) = delete;

  const std::filesystem::path& root() const { return root_; }
  std::filesystem::path data() const { return root_ / "data"; }
  std::filesystem::path database() const { return data() / "inventory.db"; }

  // Writes an inventory before the app starts, and reads the one on disk at any time.
  void save(const std::vector<inventatory::InventoryItem>& items) const;
  inventatory::InventoryStore load() const { return loadFrom(data()); }
  static inventatory::InventoryStore loadFrom(const std::filesystem::path& folder);
  // The count on disk, or nothing if the part is not there.
  std::optional<int> count(const std::string& itemId) const;

  // A scan arrives: the scanner adds (or takes) this many of a part. It waits in the database until
  // the app gets to it, so follow it with AppDriver::waitUntil().
  void scan(const std::string& itemId, int delta);
  // The same for the code of a bag from DigiKey, with this many pieces in it.
  void scanBag(const std::string& digiKeyNumber, const std::string& manufacturerNumber, int pieces);

  // The same for any code.
  void scanCode(const std::string& type, const std::string& code, int value);

  // The keys of all three stores are there, and the stores are on or off.
  void setUpStores(bool enabled);

 private:
  std::filesystem::path root_;
  int scans_ = 0;
  std::vector<std::pair<std::string, std::optional<std::string>>> environment_;  // to put back
};

class AppDriver {
 public:
  // The app opens the inventory of the folder that the settings name.
  explicit AppDriver(const AppFolder& folder);
  ~AppDriver();
  AppDriver(const AppDriver&) = delete;
  AppDriver& operator=(const AppDriver&) = delete;

  void press(const std::string& characters);  // One key for each character.
  void press(inventatory::KeyType key, int times = 1);
  // The chosen part, on Parts or Racks: says how many there are, or takes some out.
  void setCount(int count);
  void take(int pieces);
  // Finds an action in the list behind Space by a part of its name, and does it.
  void action(const std::string& name);
  // Does something that opens a file window, and types these while it is open.
  void pressBehindFileWindow(const std::function<void()>& opens, const std::string& typed);
  // Clicks on the first place where the screen shows this text.
  void click(const std::string& text);
  // Goes to the first setting that is found by these words, and opens it or does what it is for.
  void openSetting(const std::string& words);
  // Chooses this file with "Add parts", which opens the file window.
  void openFile(const std::filesystem::path& file);
  // Drops a file on the terminal. Only where paths start with a slash.
  void drop(const std::filesystem::path& file) { app_->importDroppedText(file.string()); }
  // The scanner reports in, with this many scans still on it. The app sees it at its next tick().
  void scannerReports(int scansLeft);
  // The work that the app does ten times a second.
  void tick();
  // Ticks until `done`, for at most ten seconds. False if it never was.
  bool waitUntil(const std::function<bool()>& done);

  // What is on the screen, as plain text.
  std::string screen() const;
  // The lowest contrast between this sign and the colour behind it, 1 when both are the same.
  double contrastOf(const std::string& sign) const;
  bool shows(const std::string& text) const { return screen().find(text) != std::string::npos; }

  // True once a key made the app close. quit() then does what the app does last.
  bool closing() const { return !app_->running(); }
  bool quit() { return app_->stopAndSave(); }

 private:
  inventatory::BackgroundController background_;
  std::unique_ptr<inventatory::App> app_;
};

}  // namespace inventatory_test
