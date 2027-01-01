// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// After a save, tells the user that a part got another slot or might not fit into the ones it has.

#include "App.h"

#include "core/racks/SlotFit.h"
#include "ui/look/PartFacts.h"

#include <algorithm>
#include <string>
#include <vector>

namespace inventatory {

using namespace std;

unordered_map<string, App::SlotState> App::slotStates() const {
  unordered_map<string, SlotState> states;
  const auto* saved = inventorySaver_.saved();
  if (saved == nullptr) return states;
  for (const auto& item : saved->items()) states[item.id] = {item.quantity, heldSlots(item)};
  return states;
}

// `before` is what slotStates() said ahead of the save. Nothing is blocked, the user only hears about it.
void App::noteSlotChanges(const unordered_map<string, SlotState>& before) {
  if (inventorySaver_.saved() == nullptr) return;
  const bool prints = settings_.autoPrintScannedLabels && printerService_.hasConfiguredPrinter();
  vector<string> news;
  for (const auto& item : store_.items()) {
    const auto known = before.find(item.id);
    const auto slots = heldSlots(item);
    const auto old = known == before.end() ? vector<ExtraSlot>() : known->second.slots;
    if (known != before.end() && known->second.quantity == item.quantity && old == slots) continue;

    // A slot that moved is no new one, so only a longer list counts.
    size_t added = 0;
    for (size_t index = 1; index < slots.size() && slots.size() > old.size(); ++index) {
      if (find(old.begin(), old.end(), slots[index]) != old.end()) continue;
      ++added;
      // A part with no slot before gets its labels from whatever made it, together with the first one.
      if (prints && !old.empty()) waitingLabels_.push_back({item.id, index, true});
    }
    const auto name = look::partFacts(item).name();
    const auto rack = find_if(store_.racks().begin(), store_.racks().end(),
                              [&](const InventatoryRack& each) { return each.id == item.rackId; });
    if (rack != store_.racks().end() && mightNotFit(item, *rack)) {
      news.push_back(name + " might not fit in " + look::placeText(item, store_.racks()));
    } else if (added > 0) {
      news.push_back(name + " takes " + to_string(slots.size()) + " slots now");
    }
  }
  if (news.empty()) return;
  slotNews_ = news.front() + (news.size() > 1 ? " (+" + to_string(news.size() - 1) + " more)" : string());
}

// Shown on the next turn of the main loop, so that the answer to the key that changed the stock doesn't cover it.
void App::showSlotNews() {
  if (slotNews_.empty()) return;
  setMessage(slotNews_, 8, UiMessageSeverity::Warning);
  slotNews_.clear();
  dirty_ = true;
}

}  // namespace inventatory
