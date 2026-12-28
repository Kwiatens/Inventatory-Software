// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "core/inventory/Inventory.h"

#include <string>

namespace inventatory {

// Says what the commit did, also for one from before messages did.
std::string historyCommitWords(const InventoryCommitDetail& detail);

}  // namespace inventatory
