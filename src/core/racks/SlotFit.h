// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

// How many pieces of a part fit into one slot. It is a rough estimate from the size of the part and of the slot, so
// it only ever gives a note and an extra tube, and never refuses anything the user does.

#include "core/inventory/Inventory.h"

#include <optional>

namespace inventatory {

struct PartSize {
  // The box around one piece in millimetres, with its legs: can it get in at all?
  double length = 0;
  double width = 0;
  double height = 0;
  // The room one of many loose pieces takes. Legs slide between each other, so it counts half of them.
  double volume = 0;
};

// Empty when neither the store's data nor the name of the case says how big the part is.
std::optional<PartSize> partSize(const InventoryItem& item);

// False only when the sizes of both are known and the part can't get in. A printed rack holds tubes, an organizer
// has the slot size the user typed.
bool fitsInSlot(const InventoryItem& item, const InventatoryRack& rack);

// The user's own limit for the part, else the estimate. 0 when there is nothing to go by.
int piecesPerSlot(const InventoryItem& item, const InventatoryRack& rack);

// The same for one tube of a printed rack, which is what later slots always are.
int piecesPerTube(const InventoryItem& item);

// What is in the slot with this number, 0 being the first. All slots before the last one are full.
int piecesInSlot(const InventoryItem& item, std::size_t index);

// The part is too big for the slot, or there are more than its slots hold. Only ever a hint to the user.
bool mightNotFit(const InventoryItem& item, const InventatoryRack& rack);

}  // namespace inventatory
