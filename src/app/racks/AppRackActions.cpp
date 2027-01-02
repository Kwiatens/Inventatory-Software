// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "core/text/AsciiText.h"
#include "app/common/AppActionSupport.h"

#include "core/storage/InventorySqlite.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/security/CredentialStore.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <limits>
#include <memory>
#include <system_error>
#include <unordered_set>

namespace inventatory {

using namespace std;
using namespace app_actions;

vector<size_t> App::sortedRackIndices() const {
  vector<size_t> indices;
  indices.reserve(store_.racks().size());
  for (size_t index = 0; index < store_.racks().size(); ++index) indices.push_back(index);
  sort(indices.begin(), indices.end(), [&](size_t lhs, size_t rhs) {
    const auto lhsNumber = rackNumberFromCode(store_.racks()[lhs].code);
    const auto rhsNumber = rackNumberFromCode(store_.racks()[rhs].code);
    if (lhsNumber != rhsNumber) return lhsNumber < rhsNumber;
    return store_.racks()[lhs].code < store_.racks()[rhs].code;
  });
  return indices;
}

const InventatoryRack* App::selectedRack() const {
  const auto indices = sortedRackIndices();
  if (indices.empty()) return nullptr;
  const auto position = min(rackSelection_, indices.size() - 1);
  return &store_.racks()[indices[position]];
}

InventatoryRack* App::selectedRack() {
  const auto indices = sortedRackIndices();
  if (indices.empty()) return nullptr;
  const auto position = min(rackSelection_, indices.size() - 1);
  return &store_.racks()[indices[position]];
}

string App::selectedRackSlot() const {
  const auto* rack = selectedRack();
  if (rack == nullptr) return {};
  const int rows = storageGridRows(*rack);
  const int columns = storageGridColumns(*rack);
  if (rackRow_ >= rows || rackColumn_ >= columns) return {};
  return rackSlotLabel(rackRow_, rackColumn_);
}

InventoryItem* App::selectedRackItem() {
  const auto* rack = selectedRack();
  if (rack == nullptr) return nullptr;
  return itemAtRackSlot(store_, rack->id, selectedRackSlot());
}

const InventoryItem* App::selectedRackItem() const {
  const auto* rack = selectedRack();
  if (rack == nullptr) return nullptr;
  return itemAtRackSlot(store_, rack->id, selectedRackSlot());
}

void App::syncRackSelection() {
  const auto indices = sortedRackIndices();
  if (indices.empty()) {
    rackSelection_ = 0;
    rackRow_ = 0;
    rackColumn_ = 0;
    return;
  }
  rackSelection_ = min(rackSelection_, indices.size() - 1);
  const auto* rack = selectedRack();
  const int rows = rack == nullptr ? 0 : storageGridRows(*rack);
  const int columns = rack == nullptr ? 0 : storageGridColumns(*rack);
  rackRow_ = clamp(rackRow_, 0, max(0, rows - 1));
  rackColumn_ = clamp(rackColumn_, 0, max(0, columns - 1));
  dirty_ = true;
}

void App::selectRackById(const string& id) {
  const auto indices = sortedRackIndices();
  for (size_t position = 0; position < indices.size(); ++position) {
    if (store_.racks()[indices[position]].id == id) selectRackAt(position);
  }
}

bool App::addPrintedRack(const string& type) {
  // A rack can be numbered INT_MAX, leaving no next code.
  long long nextNumber = 1;
  for (const auto& rack : store_.racks()) {
    nextNumber = max(nextNumber, static_cast<long long>(rackNumberFromCode(rack.code)) + 1);
  }
  if (nextNumber > numeric_limits<int>::max()) {
    setMessage("There is no higher number left for another rack", 4, UiMessageSeverity::Warning);
    return false;
  }
  InventatoryRack rack;
  rack.id = makeId();
  rack.code = "R" + to_string(nextNumber);
  rack.componentType = type;
  rack.createdAt = time(nullptr);
  store_.racks().push_back(rack);
  selectRackById(rack.id);
  logActivity("rack", rack.code + " created for " + type);
  saveState();
  return true;
}

bool App::addOrganizer(const string& name, int across, int down, const string& type, const array<int, 3>& slotSize) {
  string error;
  if (!createOrganizer(store_, name, across, down, error, type)) {
    setMessage(error, 4, UiMessageSeverity::Warning);
    return false;
  }
  auto& organizer = store_.racks().back();
  organizer.slotWidth = slotSize[0];
  organizer.slotDepth = slotSize[1];
  organizer.slotHeight = slotSize[2];
  selectRackById(organizer.id);
  logActivity("rack", name + " organizer created, " + to_string(down) + "x" + to_string(across));
  saveState();
  return true;
}

// Only an empty one. The caller has told the user why the others stay.
void App::deleteRack(const string& id) {
  auto& racks = store_.racks();
  const auto rack = find_if(racks.begin(), racks.end(), [&](const InventatoryRack& each) { return each.id == id; });
  if (rack == racks.end() || rackOccupiedSlotCount(store_, *rack) != 0) return;
  const auto code = rack->code;
  racks.erase(rack);
  if (rackSelection_ > 0) --rackSelection_;
  logActivity("rack", code + " deleted");
  saveState();
  syncRackSelection();
}

}  // namespace inventatory
