// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// A project with a parts list, its orders and its parts in stock, for the tests of App.
#pragma once

#include "app/AppDriver.h"
#include "core/bom/BomProjectStore.h"
#include "core/inventory/Inventory.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace inventatory_test {

// Three resistors (10K) and two capacitors (100nF) per board.
extern const std::string kPartsList;

// The key of the line with this value in kPartsList.
std::string lineKey(const std::string& value);

// A project called "psu" that is on disk before the app starts.
struct Project {
  inventatory::BomProject saved;

  Project();
  // The user has chosen this part to buy for the line, and the store sells it like this.
  void choose(const AppFolder& folder, const std::string& value, const std::string& part, std::uint64_t minimum = 1,
              std::uint64_t inStore = 1000);
  // This many pieces are ordered and on their way.
  void order(const std::string& value, const std::string& part, std::uint64_t quantity);
  // The user has said that this part in stock is the one for the line.
  void confirm(const AppFolder& folder, const std::string& value, const std::string& itemId);
  void save(const AppFolder& folder) const;
};

std::vector<inventatory::BomProject> projectsOnDisk(const AppFolder& folder);

// How many pieces the project on disk waits for on this line. Nothing when no order is open.
std::optional<std::uint64_t> orderOnDisk(const AppFolder& folder, const std::string& value);

// A part in stock with a manufacturer's part number.
inventatory::InventoryItem stockPart(const std::string& id, const std::string& name, int quantity,
                                     const std::string& part);

// DigiKey's answer to a search for a 100 nF capacitor: these parts.
std::string capacitorsAtDigiKey(const std::vector<std::string>& numbers);
inline constexpr const char* kDigiKeyToken = R"({"access_token":"token","expires_in":600})";
void setUpDigiKey();

void openFirstProject(AppDriver& app);

// Opens the first project of the list and one of its four steps.
enum class Step { Confirm, Choose, Order, Receive };
void openStep(AppDriver& app, Step step);

// Opens the first project and walks past the racks until the app asks whether to take the parts out.
void walkToTheEndOfTheBuild(AppDriver& app);

}  // namespace inventatory_test
