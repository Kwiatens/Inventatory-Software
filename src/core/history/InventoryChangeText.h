// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "core/inventory/Inventory.h"

#include <string>
#include <vector>

namespace inventatory {

// What a change did, in one line: "10k 0603 from 120 to 117", "Added Red LED", "Changed 5 parts". Empty if it
// did nothing.
std::string inventoryChangeText(const std::vector<InventoryFieldChange>& changes);

// The same with where it came from, for the history: "Stocktake: 10k 0603 from 120 to 117".
std::string inventoryCommitText(const std::string& source, const std::string& reference,
                                const std::vector<InventoryFieldChange>& changes);

}  // namespace inventatory
