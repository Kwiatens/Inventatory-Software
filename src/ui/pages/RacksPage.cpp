// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The Racks page: what is in every slot, which slots a search has found, and moving parts between them.

#include "App.h"

#include "core/racks/SlotFit.h"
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
  return item.rackId.empty() ? nullopt : look::slotAt(item.rackSlot);
}

// Returns how many there are.
size_t lightFreeSlots(look::StoreFace& store) {
  for (int across = 0; across < store.across; ++across) {
    for (int number = 0; number < store.down; ++number) {
      const SlotAt slot{across, number};
      if (store.slots.count(slot) != 0) continue;
      store.slots[slot].value = "Free";
      store.lit.insert(slot);
    }
  }
  return store.lit.size();
}

string described(const look::PartFacts& facts) {
  string text = facts.value;
  for (const auto& more : {facts.type, facts.package, facts.rating}) {
    if (!more.empty()) text += "  " + more;
  }
  return text;
}

// Where the slot that moves is now, as "Rack 1, A3". Number 0 is the part's first slot.
string movingFrom(const InventoryItem& item, size_t number, const vector<InventatoryRack>& racks) {
  if (number > 0 && number <= item.moreSlots.size()) {
    const auto& held = item.moreSlots[number - 1];
    for (const auto& rack : racks)
      if (rack.id == held.rackId) return rackTitle(rack) + ", " + held.slot;
  }
  return look::placeText(item, racks);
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
    const auto& item = items[index];
    const auto held = heldSlots(item);
    const auto& facts = found.facts[index];
    for (size_t number = 0; number < held.size(); ++number) {
      const auto slot = look::slotAt(held[number].slot);
      const auto store = byId.find(held[number].rackId);
      if (!slot || store == byId.end()) continue;
      look::SlotFace face;
      face.value = facts.value;
      face.rating = facts.rating;
      face.package = facts.package;
      face.count = to_string(piecesInSlot(item, number));
      face.low = item.quantity <= 0 || isLowStock(item, settings_.lowStockThreshold);
      stores[store->second].slots[*slot] = move(face);
    }
  }
  if (withHits && !trim(ui_.query).empty()) {
    for (const auto index : found.parts) {
      for (const auto& held : heldSlots(items[index])) {
        const auto slot = look::slotAt(held.slot);
        const auto store = byId.find(held.rackId);
        if (slot && store != byId.end()) stores[store->second].lit.insert(*slot);
      }
    }
  }
  return stores;
}

vector<look::KeyHint> App::racksKeys(bool otherRacks) const {
  using Mode = PageState::Mode;
  const auto* item = selectedRackItem();
  if (ui_.mode == Mode::Deleting) return {{"Enter", "delete it"}, {"Esc", "keep it"}};
  if (ui_.mode == Mode::Moving && store_.findById(ui_.movingId) != nullptr) {
    const bool free = item == nullptr || item->id == ui_.movingId;
    vector<look::KeyHint> keys = {{"Arrows", "choose"}, {"[ ]", "other rack"}};
    // A part that has no slot of its own has nowhere to send the other one.
    const bool swaps = ui_.movingIndex == 0 && slotOf(*store_.findById(ui_.movingId));
    if (free || swaps) keys.push_back({"Enter", free ? "move here" : "swap"});
    keys.push_back({"e", "type a location"});
    keys.push_back({"Esc", "cancel"});
    return keys;
  }
  if (ui_.mode == Mode::Amount) {
    return {{"Up/Down", "more or less"},
            {"Enter", ui_.amountKind == PageState::Amount::Take ? "take" : "set"},
            {"Esc", "cancel"}};
  }
  if (ui_.mode == Mode::Typing) return {{"Enter", "go to the first"}, {"Esc", "clear"}};
  vector<look::KeyHint> keys = {{"Arrows", "move"}};
  if (otherRacks) keys.push_back({"[ ]", "other rack"});
  if (item != nullptr) {
    keys.push_back({"Enter", "open"});
    keys.push_back({"t", "take"});
  } else {
    keys.push_back({"Enter", "put a part here"});
  }
  keys.push_back({"/", "search"});
  keys.push_back({"Space", "all actions"});
  return keys;
}

// A number or a question was about the slot the cursor was on. Returns whether there was one.
bool App::leaveSlotQuestion() {
  const bool asked = ui_.mode == PageState::Mode::Amount || ui_.mode == PageState::Mode::Deleting;
  if (asked) ui_.mode = PageState::Mode::Browse;
  dirty_ = true;
  return asked;
}

void App::clickRackSlot(const SlotAt& slot, const SlotAt& chosen) {
  const bool asked = leaveSlotQuestion();
  // The second click on a slot does what Enter does.
  if (slot == chosen && !asked) {
    KeyEvent key;
    key.type = KeyType::Enter;
    handlePageKey(key);
    return;
  }
  jumpToRackSlot(slot.first, slot.second);
}

void App::drawRacks(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  const auto* moving = ui_.mode == PageState::Mode::Moving ? store_.findById(ui_.movingId) : nullptr;
  auto stores = storeFaces(ui_.mode != PageState::Mode::Moving);
  const auto* rack = selectedRack();
  if (stores.empty() || rack == nullptr) {
    about.hint = "Search lights up the slots";
    about.note = "No racks";
    about.keys = {{"n", "add a rack"}, {"Space", "all actions"}};
    page.canvas.put(page.text, page.top + 1, "No racks yet.", Ink::Text, true);
    page.canvas.put(page.text, page.top + 2, "Add one and every part can have its own slot.", Ink::Muted);
    page.buttons(page.text, page.top + 4, {{"Add a rack", "n", look::ButtonKind::Main}});
    return;
  }
  const auto active = min(rackSelection_, stores.size() - 1);
  const SlotAt here{rackRow_, rackColumn_};
  about.keys = racksKeys(stores.size() > 1);

  size_t litSlots = 0;
  for (auto& store : stores) {
    if (!store.lit.empty()) store.extra = to_string(store.lit.size());
    litSlots += store.lit.size();
  }
  look::storeLine(page, page.top, stores, active, [self](size_t index) {
    self->leaveSlotQuestion();
    self->selectRackAt(index);
    self->dirty_ = true;
  });

  auto& store = stores[active];
  if (moving != nullptr) {
    const auto facts = factsOf(moving->id, moving->partName);
    about.text = "Moving " + trim(facts.name() + " " + facts.rating + " " + facts.package);
    about.searchable = false;
    about.note = "Choose a slot";
    litSlots = lightFreeSlots(store);
  } else {
    const bool searched = ui_.mode != PageState::Mode::Moving && !trim(ui_.query).empty();
    about.text = ui_.query;
    about.hint = "Search lights up the slots";
    about.typing = ui_.mode == PageState::Mode::Typing;
    about.note = searched
                     ? voiceCount(static_cast<int>(litSlots), "slot", "slots")
                     : to_string(store.slots.size()) + " of " + to_string(store.across * store.down) + " slots used";
  }
  look::slotGrid(page, page.top + (page.small ? 1 : 5), store, here, litSlots > 0,
                 [self, here](SlotAt slot) { self->clickRackSlot(slot, here); });

  if (ui_.mode == PageState::Mode::Deleting) {
    const int y = look::openSlotStrip(page, Ink::Warn);
    page.canvas.put(page.text, y, look::fit("Delete " + rackTitle(*rack) + "?", 60), Ink::Text, true);
    page.canvas.put(page.text, y + 1, "It is empty.", Ink::Muted);
    page.buttonsRight(y + 1, {{"Delete it", "Enter", look::ButtonKind::Main}, {"Keep it", "Esc"}});
    return;
  }
  const int y = look::openSlotStrip(page);
  page.canvas.put(page.text, y, look::slotName(here), Ink::Accent, true);
  if (moving != nullptr) drawMoveHere(page, y, *moving);
  else drawChosenSlot(page, y);
}

// Which rack of this move is for another kind of part than the one that would go in, if any.
string App::wrongKindOfRack(const InventatoryRack& target, const InventoryItem& moving,
                            const InventoryItem* other) const {
  const InventatoryRack* wrong = rackIsForAnotherKind(target, moving) ? &target : nullptr;
  if (wrong == nullptr && other != nullptr) {
    for (const auto& rack : store_.racks())
      if (rack.id == moving.rackId && rackIsForAnotherKind(rack, *other)) wrong = &rack;
  }
  return wrong == nullptr ? string() : rackTitle(*wrong) + " is for " + toLower(wrong->componentType);
}

void App::drawMoveHere(look::PageCanvas& page, int y, const InventoryItem& moving) const {
  auto& canvas = page.canvas;
  const int words = page.text + 4;
  const auto* item = selectedRackItem();
  const auto from = movingFrom(moving, ui_.movingIndex, store_.racks());
  const auto* rack = selectedRack();
  const bool warned = rack != nullptr && ui_.movingWarned == rack->id + " " + look::slotName({rackRow_, rackColumn_});
  const auto warning = warned ? wrongKindOfRack(*rack, moving, item) : string();
  if (item == &moving) {
    canvas.put(words, y, "It is here now", Ink::Text, true);
    canvas.put(words, y + 1, "Choose another slot.", Ink::Muted);
  } else if (item == nullptr) {
    const bool placed = look::hasPlace(moving, store_.racks());
    canvas.put(words, y, warning.empty() ? string("Free slot") : look::fit(warning, 68),
               warning.empty() ? Ink::Text : Ink::Warn, true);
    if (!warning.empty()) canvas.put(words, y + 1, "Press Enter again if you still want it here.", Ink::Warn);
    else
      canvas.put(words, y + 1, placed ? look::fit("Moves here from " + from + ".", 60) : string("Gets this slot."),
                 Ink::Muted);
    page.buttonsRight(y + 1, {{"Move here", "Enter", look::ButtonKind::Main}});
  } else {
    canvas.put(words, y, look::fit(described(factsOf(item->id, item->partName)), 68), Ink::Text, true);
    if (slotOf(moving) && ui_.movingIndex == 0) {
      if (warning.empty()) canvas.put(words, y + 1, look::fit("This one goes to " + from + ".", 60), Ink::Muted);
      else canvas.put(words, y + 1, look::fit(warning, 56), Ink::Warn);
      page.buttonsRight(y + 1, {{warning.empty() ? "Swap the two" : "Swap anyway", "Enter", look::ButtonKind::Main}});
    } else {
      canvas.put(words, y + 1, "This slot is taken. Choose a free one.", Ink::Warn);
    }
  }
}

void App::drawChosenSlot(look::PageCanvas& page, int y) const {
  auto& canvas = page.canvas;
  const int words = page.text + 4;
  const auto* item = selectedRackItem();
  if (item == nullptr) {
    canvas.put(words, y, "Free slot", Ink::Text, true);
    page.buttonsRight(y + 1, {{"Put a part here", "Enter", look::ButtonKind::Main}});
    return;
  }
  const auto facts = factsOf(item->id, item->partName);
  canvas.put(words, y, look::fit(described(facts), 70), Ink::Text, true);
  const auto countInk = item->quantity <= 0                              ? Ink::Bad
                        : isLowStock(*item, settings_.lowStockThreshold) ? Ink::Warn
                                                                         : Ink::Text;
  canvas.putRight(page.right, y, to_string(item->quantity) + " pcs", countInk, true);
  if (ui_.mode == PageState::Mode::Amount) {
    drawAmount(page, words, y + 1, true);
    return;
  }
  canvas.put(words, y + 1,
             look::fit(trim((facts.maker == "Unknown" ? string() : facts.maker) + "  " + facts.number), 54),
             Ink::Muted);
  page.buttonsRight(y + 1, {{"Take", "t", look::ButtonKind::Main}, {"Move", "m"}, {"Print", "p"}});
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
    default: break;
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
  ui_.movingWarned.clear();
  // With the cursor on one of the part's later slots, that one moves.
  ui_.movingIndex = 0;
  const auto* rack = selectedRack();
  const auto* moved = store_.findById(itemId);
  if (!fromParts && rack != nullptr && moved != nullptr) {
    for (size_t index = 0; index < moved->moreSlots.size(); ++index) {
      const auto& held = moved->moreSlots[index];
      if (held.rackId == rack->id && held.slot == look::slotName({rackRow_, rackColumn_})) ui_.movingIndex = index + 1;
    }
  }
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
  } else if (ui_.movingIndex == 0) {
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
  if (ui_.movingIndex > item->moreSlots.size()) {
    leaveMove();
    setMessage("That tube is empty now, so there's nothing to move", 5, UiMessageSeverity::Warning);
    return;
  }
  const bool later = ui_.movingIndex > 0;
  const bool otherIsLater = other != nullptr && (other->rackId != rack->id || other->rackSlot != slot);
  if (other != nullptr && (later || otherIsLater || !slotOf(*item))) {
    setMessage("This slot is taken. Choose a free one", 5, UiMessageSeverity::Warning);
    return;
  }
  const auto asked = rack->id + " " + slot;
  if (ui_.movingWarned != asked && !wrongKindOfRack(*rack, *item, other).empty()) {
    ui_.movingWarned = asked;
    dirty_ = true;
    return;
  }
  const auto from = movingFrom(*item, ui_.movingIndex, store_.racks());
  const bool hadPlace = look::hasPlace(*item, store_.racks());
  const auto itemBefore = *item;
  const auto otherBefore = other == nullptr ? InventoryItem{} : *other;
  const auto name = look::partFacts(*item).name();
  string error;
  bool moved = false;
  if (later) {
    item->moreSlots[ui_.movingIndex - 1] = {rack->id, slot};
    moved = true;
  } else if (other == nullptr) {
    moved = moveItemToRackSlot(store_, *item, *rack, slot, error);
  } else {
    const auto& racks = store_.racks();
    const auto oldRack = find_if(racks.begin(), racks.end(),
                                 [&](const InventatoryRack& each) { return each.id == itemBefore.rackId; });
    if (oldRack == racks.end()) {
      setMessage("This slot is taken. Choose a free one", 5, UiMessageSeverity::Warning);
      return;
    }
    unassignItemFromRack(*other);
    moved = moveItemToRackSlot(store_, *item, *rack, slot, error) &&
            moveItemToRackSlot(store_, *other, *oldRack, itemBefore.rackSlot, error);
    // Its later tubes stay where they are on the shelf.
    other->moreSlots = otherBefore.moreSlots;
  }
  if (!moved) {
    *item = itemBefore;
    if (other != nullptr) *other = otherBefore;
    setMessage(error, 6, UiMessageSeverity::Warning);
    return;
  }
  const auto now = time(nullptr);
  item->lastUpdated = now;
  const auto to = later ? rackTitle(*rack) + ", " + slot : look::placeText(*item, store_.racks());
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
