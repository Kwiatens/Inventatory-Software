// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "app/common/AppActionSupport.h"

#include "core/storage/InventorySqlite.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/security/CredentialStore.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <ctime>
#include <memory>
#include <system_error>

namespace inventatory {

using namespace std;
using namespace app_actions;

void App::moveRackSlot(int rowDelta, int columnDelta) {
  const auto* rack = selectedRack();
  const int rows = rack == nullptr ? 0 : storageGridRows(*rack);
  const int columns = rack == nullptr ? 0 : storageGridColumns(*rack);
  rackRow_ = clamp(rackRow_ + rowDelta, 0, max(0, rows - 1));
  rackColumn_ = clamp(rackColumn_ + columnDelta, 0, max(0, columns - 1));
  dirty_ = true;
}

void App::moveRackPage(int delta) {
  const auto indices = sortedRackIndices();
  if (indices.empty()) {
    rackSelection_ = 0;
    return;
  }
  const auto current = static_cast<int>(min(rackSelection_, indices.size() - 1));
  selectRackAt(static_cast<size_t>(clamp(current + delta, 0, static_cast<int>(indices.size() - 1))));
  // A part that is picked up comes along: that is how it gets into another rack.
  if (const auto* moving = store_.findById(movingRackItemId_)) {
    setMessage("Moving " + moving->partName + "; choose an empty slot and press v", 4);
  }
  dirty_ = true;
}

void App::selectRackAt(size_t position) {
  // Each rack or organizer keeps its own cursor, so a slot left in a wide organizer never lands
  // outside a smaller one.
  if (const auto* current = selectedRack()) rackCursorMemory_[current->id] = {rackRow_, rackColumn_};
  const auto indices = sortedRackIndices();
  if (indices.empty()) return;
  rackSelection_ = min(position, indices.size() - 1);
  rackRow_ = 0;
  rackColumn_ = 0;
  if (const auto* next = selectedRack()) {
    if (const auto found = rackCursorMemory_.find(next->id); found != rackCursorMemory_.end()) {
      rackRow_ = clamp(found->second.first, 0, max(0, storageGridRows(*next) - 1));
      rackColumn_ = clamp(found->second.second, 0, max(0, storageGridColumns(*next) - 1));
    }
  }
  dirty_ = true;
}

void App::jumpToRackSlot(int letter, int number) {
  const auto* rack = selectedRack();
  if (rack == nullptr) return;
  rackRow_ = clamp(letter, 0, max(0, storageGridRows(*rack) - 1));
  rackColumn_ = clamp(number, 0, max(0, storageGridColumns(*rack) - 1));
  dirty_ = true;
}

void App::beginOrCompleteRackMove() {
  auto* rack = selectedRack();
  if (rack == nullptr) {
    setMessage("No rack selected", 2);
    return;
  }

  const auto slot = selectedRackSlot();
  auto* item = itemAtRackSlot(store_, rack->id, slot);
  if (movingRackItemId_.empty()) {
    if (item == nullptr) {
      setMessage("Select an occupied slot to move", 2);
      return;
    }
    movingRackItemId_ = item->id;
    movingRackSource_ = rack->code + "-" + slot;
    setMessage("Moving " + item->partName + "; choose an empty slot and press v", 4);
    dirty_ = true;
    return;
  }

  auto* movingItem = store_.findById(movingRackItemId_);
  if (movingItem == nullptr) {
    movingRackItemId_.clear();
    movingRackSource_.clear();
    setMessage("Moving item no longer exists", 3);
    return;
  }
  if (rackLocation(*movingItem, store_.racks()) == rack->code + "-" + slot) {
    movingRackItemId_.clear();
    movingRackSource_.clear();
    setMessage("Move cancelled", 2);
    dirty_ = true;
    return;
  }
  if (item != nullptr) {
    setMessage(rack->code + "-" + slot + " is already occupied", 3);
    return;
  }

  string error;
  if (!moveItemToRackSlot(store_, *movingItem, *rack, slot, error)) {
    setMessage(error, 4);
    return;
  }
  movingItem->lastUpdated = time(nullptr);
  const auto target = rack->code + "-" + slot;
  logActivity("rack", movingItem->partName + " moved " + movingRackSource_ + " -> " + target);
  movingRackItemId_.clear();
  movingRackSource_.clear();
  saveState();
  setMessage("Moved to " + target, 2);
  dirty_ = true;
}

void App::unassignSelectedRackItem() {
  auto* item = selectedRackItem();
  if (item == nullptr) {
    setMessage("No part in this slot", 2);
    return;
  }
  const auto previous = rackLocation(*item, store_.racks());
  unassignItemFromRack(*item);
  item->lastUpdated = time(nullptr);
  logActivity("rack", item->partName + " unassigned from " + previous);
  movingRackItemId_.clear();
  movingRackSource_.clear();
  saveState();
  setMessage("Rack location intentionally unassigned", 2);
}

void App::autoAssignSelectedRackItem() {
  auto* item = selectedRackItem();
  if (item == nullptr) {
    setMessage("No part in this slot", 2);
    return;
  }
  const auto previous = rackLocation(*item, store_.racks());
  restoreAutomaticRackAssignment(store_, *item);
  item->lastUpdated = time(nullptr);
  const auto next = rackLocation(*item, store_.racks());
  logActivity("rack", item->partName + " AUTO " + previous + " -> " + (next.empty() ? "unassigned" : next));
  movingRackItemId_.clear();
  movingRackSource_.clear();
  saveState();
  setMessage(next.empty() ? "AUTO found no eligible rack placement" : "AUTO assigned " + next, 3);
}

}  // namespace inventatory
