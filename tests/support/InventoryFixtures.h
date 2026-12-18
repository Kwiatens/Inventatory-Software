// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Small inventory fixtures used by the tests of more than one area. A fixture used by one area
// stays in that area's file.
#pragma once

#include "core/inventory/Inventory.h"

#include <string>

namespace inventatory_test {

// DigiKey bag code as the scanner forwards it: an ISO/IEC 15434 Macro 06 envelope.
inline std::string digiKeyBagCode(const std::string& partNumber, const std::string& manufacturerPartNumber) {
  const std::string rs(1, '\x1e');
  const std::string gs(1, '\x1d');
  const std::string eot(1, '\x04');
  return "[)>" + rs + "06" + gs + "P" + partNumber + gs + "1P" + manufacturerPartNumber + gs + "Q1" + rs + eot;
}

// A complete resistor record with fixed timestamps, for merge, history and scanner tests.
inline inventatory::InventoryItem mergeTestItem(const std::string& id, const std::string& name, int quantity) {
  inventatory::InventoryItem item;
  item.id = id;
  item.partName = name;
  item.manufacturer = "Acme";
  item.category = "Resistors";
  item.quantity = quantity;
  item.lastUpdated = 1710000000;
  item.createdAt = 1700000000;
  return item;
}

}  // namespace inventatory_test
