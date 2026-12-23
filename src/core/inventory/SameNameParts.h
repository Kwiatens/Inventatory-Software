// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Tells apart different parts that share one name.

#pragma once

#include "core/inventory/Inventory.h"

#include <string>
#include <unordered_map>
#include <vector>

namespace inventatory {

// Item id -> the text to show next to the name, for items whose name another item also has. It is the
// manufacturer part number, else the manufacturer, else the storage spot: the first one no other item of
// that name shares. An item with nothing of its own is left out. Names are compared without case.
std::unordered_map<std::string, std::string> sameNameDetails(const std::vector<InventoryItem>& items,
                                                             const std::vector<InventatoryRack>& racks);
// The text for one item, or an empty string.
std::string sameNameDetail(const InventoryItem& item, const std::vector<InventoryItem>& items,
                           const std::vector<InventatoryRack>& racks);

}  // namespace inventatory
