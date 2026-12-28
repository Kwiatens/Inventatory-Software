// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The Racks page: what is in every slot, which slots a search has found, and moving parts between them.

#include "App.h"

#include "core/text/Voice.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>

namespace inventatory {

using namespace std;
using look::Ink;
using look::SlotAt;

namespace {

optional<SlotAt> slotOf(const InventoryItem& item) {
  if (item.rackId.empty() || !isValidRackSlot(item.rackSlot)) return nullopt;
  return SlotAt{item.rackSlot[0] - 'A', atoi(item.rackSlot.c_str() + 1) - 1};
}

string described(const look::PartFacts& facts) {
  string text = facts.value;
  for (const auto& more : {facts.type, facts.package, facts.rating}) {
    if (!more.empty()) text += "  " + more;
  }
  return text;
}

}  // namespace

vector<look::StoreFace> App::storeFaces(bool withHits) const {
  vector<look::StoreFace> stores;
  unordered_map<string, size_t> byId;
  for (const auto index : sortedRackIndices()) {
    const auto& rack = store_.racks()[index];
    byId[rack.id] = stores.size();
    look::StoreFace face;
    face.name = rack.code;
    face.across = storageGridRows(rack);
    face.down = storageGridColumns(rack);
    stores.push_back(move(face));
  }
  const auto& found = searchResult();
  const auto& items = store_.items();
  for (size_t index = 0; index < items.size(); ++index) {
    const auto slot = slotOf(items[index]);
    const auto store = byId.find(items[index].rackId);
    if (!slot || store == byId.end()) continue;
    const auto& facts = found.facts[index];
    look::SlotFace face;
    face.value = facts.value;
    face.rating = facts.rating;
    face.package = facts.package;
    face.count = to_string(items[index].quantity);
    face.low = items[index].quantity <= 0 || isLowStock(items[index], settings_.lowStockThreshold);
    stores[store->second].slots[*slot] = move(face);
  }
  if (withHits && !trim(ui_.query).empty()) {
    for (const auto index : found.parts) {
      const auto slot = slotOf(items[index]);
      const auto store = byId.find(items[index].rackId);
      if (slot && store != byId.end()) stores[store->second].lit.insert(*slot);
    }
  }
  return stores;
}

void App::drawRacks(look::PageCanvas& page, look::FrameText& about) const {
  using Mode = PageState::Mode;
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const bool moving = ui_.mode == Mode::Moving;
  const bool searched = !moving && !trim(ui_.query).empty();
  auto stores = storeFaces(!moving);
  const auto* rack = selectedRack();
  if (stores.empty() || rack == nullptr) {
    about.hint = "Search lights up the slots";
    about.note = "No racks";
    about.keys = {{"n", "add a rack"}, {"Space", "all actions"}};
    canvas.put(page.text, page.top + 1, "No racks yet.", Ink::Text, true);
    canvas.put(page.text, page.top + 2, "Add one and every part can have its own slot.", Ink::Muted);
    page.buttons(page.text, page.top + 4, {{"Add a rack", "n", look::ButtonKind::Main}});
    return;
  }
  const auto active = min(rackSelection_, stores.size() - 1);
  auto& store = stores[active];
  const SlotAt here{rackRow_, rackColumn_};
  const auto* movingItem = moving ? store_.findById(ui_.movingId) : nullptr;
  const auto* item = selectedRackItem();

  if (movingItem != nullptr) {
    const auto facts = factsOf(movingItem->id, movingItem->partName);
    about.text = "Moving " + trim(facts.name() + " " + facts.rating + " " + facts.package);
    about.searchable = false;
    about.note = "Choose a slot";
    about.keys = {{"Arrows", "choose"}, {"[ ]", "other rack"}, {"Enter", item == nullptr || item == movingItem ? "move here" : "swap"}, {"e", "type a location"}, {"Esc", "cancel"}};
    for (int across = 0; across < store.across; ++across) {
      for (int number = 0; number < store.down; ++number) {
        const SlotAt slot{across, number};
        if (store.slots.count(slot) != 0) continue;
        store.slots[slot].value = "Free";
        store.lit.insert(slot);
      }
    }
  } else {
    about.text = ui_.query;
    about.hint = "Search lights up the slots";
    about.typing = ui_.mode == Mode::Typing;
    size_t places = 0;
    for (const auto& each : stores) {
      places += each.lit.size();
    }
    about.note = searched ? voiceCount(static_cast<int>(places), "slot", "slots")
                          : to_string(store.slots.size()) + " of " + to_string(store.across * store.down) + " slots used";
    if (ui_.mode == Mode::Amount) {
      about.keys = {{"Up/Down", "more or less"}, {"Enter", ui_.amountKind == PageState::Amount::Take ? "take" : "set"}, {"Esc", "cancel"}};
    } else if (about.typing) {
      about.keys = {{"Enter", "go to the first"}, {"Esc", "clear"}};
    } else {
      about.keys = {{"Arrows", "move"}};
      if (stores.size() > 1) about.keys.push_back({"[ ]", "other rack"});
      if (item != nullptr) {
        about.keys.push_back({"Enter", "open"});
        about.keys.push_back({"t", "take"});
      } else {
        about.keys.push_back({"Enter", "put a part here"});
      }
      about.keys.push_back({"/", "search"});
      about.keys.push_back({"Space", "all actions"});
    }
  }

  auto overview = stores;
  if (moving) {
    for (auto& each : overview) {
      each.lit.clear();
      for (auto slot = each.slots.begin(); slot != each.slots.end();) {
        slot = slot->second.value == "Free" ? each.slots.erase(slot) : next(slot);
      }
    }
  } else if (searched) {
    for (auto& each : overview) {
      if (!each.lit.empty()) each.extra = to_string(each.lit.size());
    }
  }
  // A number or a question was about what the cursor was on.
  const auto leaveQuestion = [self] {
    auto& mode = self->ui_.mode;
    const bool asked = mode == Mode::Amount || mode == Mode::Deleting;
    if (asked) mode = Mode::Browse;
    self->dirty_ = true;
    return asked;
  };
  look::storeLine(page, page.top, overview, active, [self, leaveQuestion](size_t index) {
    leaveQuestion();
    self->selectRackAt(index);
    self->dirty_ = true;
  });
  const bool anyLit = moving ? !store.lit.empty()
                             : searched && any_of(stores.begin(), stores.end(), [](const look::StoreFace& each) { return !each.lit.empty(); });
  look::slotGrid(page, page.top + (page.small ? 1 : 5), store, here, anyLit, [self, here, leaveQuestion](SlotAt slot) {
    const bool asked = leaveQuestion();
    // The second click on a slot does what Enter does.
    if (slot == here && !asked) {
      KeyEvent key;
      key.type = KeyType::Enter;
      self->handlePageKey(key);
      return;
    }
    self->jumpToRackSlot(slot.first, slot.second);
  });

  const int strip = page.top + (page.small ? 22 : 26);
  const int first = page.small ? strip : strip + 1;
  page.opened(strip, page.small ? 2 : 4);
  if (ui_.mode == Mode::Deleting) {
    page.opened(strip, page.small ? 2 : 4, Ink::Warn);
    about.keys = {{"Enter", "delete it"}, {"Esc", "keep it"}};
    canvas.put(page.text, first, look::fit("Delete " + rackTitle(*rack) + "?", 60), Ink::Text, true);
    canvas.put(page.text, first + 1, "It is empty.", Ink::Muted);
    page.buttonsRight(first + 1, {{"Delete it", "Enter", look::ButtonKind::Main}, {"Keep it", "Esc"}});
    return;
  }
  canvas.put(page.text, first, look::slotName(here), Ink::Accent, true);
  const int words = page.text + 4;
  if (movingItem != nullptr) {
    const bool back = item == movingItem;
    const auto from = look::placeText(*movingItem, store_.racks());
    if (item == nullptr || back) {
      canvas.put(words, first, back ? "It is here now" : "Free slot", Ink::Text, true);
      canvas.put(words, first + 1, back ? string("Choose another slot.")
                                        : look::hasPlace(*movingItem, store_.racks()) ? look::fit("Moves here from " + from + ".", 60)
                                                                                     : string("Gets this slot."), Ink::Muted);
      if (!back) page.buttonsRight(first + 1, {{"Move here", "Enter", look::ButtonKind::Main}});
    } else {
      canvas.put(words, first, look::fit(described(factsOf(item->id, item->partName)), 68), Ink::Text, true);
      if (slotOf(*movingItem)) {
        canvas.put(words, first + 1, look::fit("This one goes to " + from + ".", 60), Ink::Muted);
        page.buttonsRight(first + 1, {{"Swap the two", "Enter", look::ButtonKind::Main}});
      } else {
        canvas.put(words, first + 1, "This slot is taken. Choose a free one.", Ink::Warn);
      }
    }
    return;
  }
  if (item == nullptr) {
    canvas.put(words, first, "Free slot", Ink::Text, true);
    page.buttonsRight(first + 1, {{"Put a part here", "Enter", look::ButtonKind::Main}});
    return;
  }
  const auto facts = factsOf(item->id, item->partName);
  canvas.put(words, first, look::fit(described(facts), 70), Ink::Text, true);
  const auto count = to_string(item->quantity) + " pcs";
  canvas.putRight(page.right, first, count, item->quantity <= 0 ? Ink::Bad : isLowStock(*item, settings_.lowStockThreshold) ? Ink::Warn : Ink::Text, true);
  if (ui_.mode == Mode::Amount) {
    drawAmount(page, words, first + 1, true);
    return;
  }
  canvas.put(words, first + 1, look::fit(trim((facts.maker == "Unknown" ? string() : facts.maker) + "  " + facts.number), 54), Ink::Muted);
  page.buttonsRight(first + 1, {{"Take", "t", look::ButtonKind::Main}, {"Move", "m"}, {"Print", "p"}});
}

void App::handleRacksKey(const KeyEvent& key) {
  const bool moving = ui_.mode == PageState::Mode::Moving;
  switch (key.type) {
    case KeyType::Left: moveRackSlot(-1, 0); return;
    case KeyType::Right: moveRackSlot(1, 0); return;
    case KeyType::Up: moveRackSlot(0, -1); return;
    case KeyType::Down: moveRackSlot(0, 1); return;
    case KeyType::PageUp: moveRackPage(-1); return;
    case KeyType::PageDown: moveRackPage(1); return;
    case KeyType::Escape:
      if (moving) leaveMove();
      else ui_.query.clear();
      return;
    case KeyType::Enter:
      if (moving) {
        finishMove();
      } else if (const auto* item = selectedRackItem()) {
        const auto itemId = item->id;
        goToPage(0);
        selectPart(itemId, true);
        ui_.cameFromRacks = true;
      } else if (selectedRack() != nullptr) {
        beginNewPartNamed({});
      }
      return;
    default:
      break;
  }
  if (key.type == KeyType::Character) {
    if (key.ch == '[' || key.ch == ']') {
      moveRackPage(key.ch == '[' ? -1 : 1);
      return;
    }
    if (moving && (key.ch == 'e' || key.ch == 'E')) {
      const auto itemId = ui_.movingId;
      leaveMove();
      beginPlaceForm(itemId);
      return;
    }
    if (!moving && (key.ch == 'n' || key.ch == 'N')) {
      beginStorage(nullptr);
      return;
    }
  }
  if (!moving) handlePartKey(key);
}

void App::showPlace(const InventoryItem& item) {
  const auto slot = slotOf(item);
  if (!slot) return;
  const auto indices = sortedRackIndices();
  for (size_t position = 0; position < indices.size(); ++position) {
    if (store_.racks()[indices[position]].id != item.rackId) continue;
    selectRackAt(position);
    jumpToRackSlot(slot->first, slot->second);
    return;
  }
}

void App::jumpToFirstHit() {
  if (trim(ui_.query).empty()) return;
  const auto& found = searchResult();
  const auto* current = selectedRackItem();
  const InventoryItem* first = nullptr;
  for (const auto index : found.parts) {
    const auto& item = store_.items()[index];
    if (!slotOf(item)) continue;
    if (current != nullptr && current->id == item.id) return;
    if (first == nullptr) first = &item;
  }
  if (first != nullptr) showPlace(*first);
}

void App::beginMove(bool fromParts) {
  const auto* item = chosenPart();
  if (item == nullptr) return;
  const auto itemId = item->id;
  if (store_.racks().empty()) {
    beginPlaceForm(itemId);
    return;
  }
  if (page_ != Page::Racks) {
    changePage(Page::Racks);
    if (page_ != Page::Racks) return;
    syncRackSelection();
    if (const auto* moved = store_.findById(itemId)) showPlace(*moved);
  }
  ui_.movingId = itemId;
  ui_.movingFromParts = fromParts;
  ui_.mode = PageState::Mode::Moving;
  message_.clear();
}

void App::leaveMove() {
  ui_.mode = PageState::Mode::Browse;
  const auto itemId = ui_.movingId;
  ui_.movingId.clear();
  const auto* item = store_.findById(itemId);
  if (item == nullptr) return;
  if (ui_.movingFromParts) {
    goToPage(0);
    selectPart(itemId, true);
  } else {
    showPlace(*item);
  }
}

void App::finishMove() {
  auto* item = store_.findById(ui_.movingId);
  const auto* rack = selectedRack();
  if (item == nullptr || rack == nullptr) {
    leaveMove();
    return;
  }
  const auto slot = look::slotName({rackRow_, rackColumn_});
  auto* other = itemAtRackSlot(store_, rack->id, slot);
  if (other == item) return;
  const auto from = look::placeText(*item, store_.racks());
  const bool hadPlace = look::hasPlace(*item, store_.racks());
  const auto itemBefore = *item;
  const auto otherBefore = other == nullptr ? InventoryItem{} : *other;
  const auto name = look::partFacts(*item).name();
  string error;
  bool moved = false;
  if (other == nullptr) {
    moved = moveItemToRackSlot(store_, *item, *rack, slot, error);
  } else {
    const auto& racks = store_.racks();
    const auto oldRack = find_if(racks.begin(), racks.end(), [&](const InventatoryRack& each) { return each.id == itemBefore.rackId; });
    if (oldRack == racks.end() || !slotOf(itemBefore)) {
      setMessage("This slot is taken. Choose a free one", 5, UiMessageSeverity::Warning);
      return;
    }
    unassignItemFromRack(*other);
    moved = moveItemToRackSlot(store_, *item, *rack, slot, error) &&
            moveItemToRackSlot(store_, *other, *oldRack, itemBefore.rackSlot, error);
  }
  if (!moved) {
    *item = itemBefore;
    if (other != nullptr) *other = otherBefore;
    setMessage(error, 6, UiMessageSeverity::Warning);
    return;
  }
  const auto now = time(nullptr);
  item->lastUpdated = now;
  const auto to = look::placeText(*item, store_.racks());
  InventoryCommitDraft draft;
  string said;
  if (other == nullptr) {
    draft.message = hadPlace ? "Moved " + name + " from " + from + " to " + to : "Put " + name + " in " + to;
    said = "Moved " + name + " to " + look::fitPlace(to, 15);
  } else {
    other->lastUpdated = now;
    const auto otherName = look::partFacts(*other).name();
    draft.message = "Swapped " + name + " in " + from + " with " + otherName + " in " + to;
    said = "Swapped " + name + " and " + otherName;
  }
  logActivity("rack", draft.message);
  const bool saved = saveInventoryState(draft);
  leaveMove();
  if (saved) sayDone(said);
}

}  // namespace inventatory
