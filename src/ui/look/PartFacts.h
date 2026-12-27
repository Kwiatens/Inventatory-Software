// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The few words that describe a part in a list: its value, type, package and rating.

#pragma once

#include "core/inventory/Inventory.h"
#include "core/parts/PhysicalValue.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace inventatory::look {

struct PartFacts {
  std::string group;    // "Capacitors"
  std::string value;    // "0.1 µF", "10k", or the part number of a part without a value
  std::string type;     // "Ceramic"
  std::string package;  // "0603"
  std::string rating;   // "16 V X7R"
  std::string maker;
  std::string number;   // the maker's part number
  double size = 0.0;    // the value in farad, ohm or henry, to sort by
  bool measured = false;
  PhysicalValueType kind = PhysicalValueType::Unknown;  // set when measured

  // For a sentence, where a bare "22" would not say what it is.
  std::string name() const;
};

PartFacts partFacts(const InventoryItem& item);
// What the opened part shows, without what its first line has already said.
std::vector<std::pair<std::string, std::string>> partSpecs(const InventoryItem& item);

// "10k", "4.7M" and "0.28 Ω"; "0.1 µF" and "100 pF"; "3.3 µH".
std::string resistanceText(double ohm);
std::string capacitanceText(double farad);
std::string inductanceText(double henry);
std::string valueText(PhysicalValueType kind, double value);
// The value that somebody typed. "330n" does not say what it is a value of: then it is `likely`, or else what the
// prefix is mostly used for. Nothing for a bare number, because 0603 is a package.
std::optional<PhysicalValue> typedValue(const std::string& text, PhysicalValueType likely = PhysicalValueType::Unknown);
// The same value with the prefix that was typed: "330 nF" and not "0.33 µF".
std::string typedValueText(const std::string& text, const PhysicalValue& value);
// A part number that fits a narrow column: without its packaging letters, then cut.
std::string shortNumber(const std::string& number, int columns);

// "Rack 1, E3", "Drawers, G1", "Drawer 4" or "No place yet".
std::string placeText(const InventoryItem& item, const std::vector<InventatoryRack>& racks);
bool hasPlace(const InventoryItem& item, const std::vector<InventatoryRack>& racks);

}  // namespace inventatory::look
