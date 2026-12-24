// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Runs the whole App in a test, without a terminal: press keys, let the background work finish, read
// the screen, then look at the database.
//
//   AppFolder folder("receive");              // a home folder for this test
//   folder.save({mergeTestItem("r1", "10k", 5)});
//   AppDriver app(folder);
//   app.press("+3");
//   app.press(KeyType::Enter);
//   assert(folder.load().items().front().quantity == 8);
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

// The settings folder and the inventory folder of one test, with first setup already done.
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

 private:
  std::filesystem::path root_;
  std::vector<std::pair<std::string, std::optional<std::string>>> environment_;  // to put back
};

class AppDriver {
 public:
  // The app opens the inventory of the folder that the settings name.
  explicit AppDriver(const AppFolder& folder);

  void press(const std::string& characters);  // One key for each character.
  void press(inventatory::KeyType key, int times = 1);
  // The work that the app does ten times a second.
  void tick();
  // Ticks until `done`, for at most ten seconds. False if it never was.
  bool waitUntil(const std::function<bool()>& done);

  // What is on the screen, as plain text.
  std::string screen() const;
  bool shows(const std::string& text) const { return screen().find(text) != std::string::npos; }

  // True once a key made the app close. quit() then does what the app does last.
  bool closing() const { return !app_->running(); }
  bool quit() { return app_->stopAndSave(); }

 private:
  inventatory::BackgroundController background_;
  std::unique_ptr<inventatory::App> app_;
};

}  // namespace inventatory_test
