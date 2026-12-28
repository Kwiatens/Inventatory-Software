// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Tells apart different parts that share one name.

#pragma once

#include "core/inventory/Inventory.h"

#include <string>
#include <vector>

namespace inventatory {

// The text to show next to the name of an item when another one has the same name, or an empty string. It is the
// manufacturer part number, else the manufacturer, else the storage spot: the first one no other item of that name
// shares. Names are compared without case.
std::string sameNameDetail(const InventoryItem& item, const std::vector<InventoryItem>& items,
                           const std::vector<InventatoryRack>& racks);

}  // namespace inventatory
