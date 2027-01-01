// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Counting what is really there, rack by rack. The stock changes only when the counts are saved at the end.

#include "App.h"

#include "core/text/Voice.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <ctime>
#include <limits>

namespace inventatory {

using namespace std;
using look::Ink;
using look::SlotAt;

namespace {

string difference(int counted, int expected) {
  if (counted == expected) return "as expected";
  return to_string(abs(static_cast<long long>(counted) - expected)) + (counted < expected ? " less" : " more");
}

}  // namespace

bool App::isInSlot(const InventoryItem& item) const {
  const auto& racks = store_.racks();
  return isValidRackSlot(item.rackSlot) &&
         any_of(racks.begin(), racks.end(), [&](const InventatoryRack& rack) { return rack.id == item.rackId; });
}

vector<size_t> App::countList() const {
  vector<size_t> list;
  for (const auto index : searchResult().parts) {
    if (!isInSlot(store_.items()[index])) list.push_back(index);
  }
  return list;
}

const InventoryItem* App::countedPart() const {
  if (page_ == Page::Racks) return selectedRackItem();
  const auto* part = chosenPart();
  return part != nullptr && !isInSlot(*part) ? part : nullptr;
}

void App::beginCount(bool inRacks) {
  ui_.query.clear();
  ui_.open = false;
  goToPage(inRacks ? 1 : 0);
  if (page_ != (inRacks ? Page::Racks : Page::Stock)) return;
  ui_.mode = PageState::Mode::Counting;
  ui_.counting.review = false;
  if (!inRacks) {
    const auto list = countList();
    if (!list.empty()) ui_.partId = store_.items()[list.front()].id;
  }
  const auto* rack = inRacks ? selectedRack() : nullptr;
  // Also a rack that only holds later tubes of some part.
  const auto inThisRack = [&](const InventoryItem& item) {
    const auto held = heldSlots(item);
    return isInSlot(item) &&
           any_of(held.begin(), held.end(), [&](const ExtraSlot& slot) { return slot.rackId == rack->id; });
  };
  const bool nothing = inRacks ? rack == nullptr || none_of(store_.items().begin(), store_.items().end(), inThisRack)
                               : countList().empty();
  if (nothing) {
    ui_.mode = PageState::Mode::Browse;
    setMessage("There is nothing in here to count", 5, UiMessageSeverity::Warning);
    return;
  }
  const auto* part = countedPart();
  if (part == nullptr || ui_.counting.counts.count(part->id) != 0) nextCount();
  ui_.counting.typed.clear();
  message_.clear();
  dirty_ = true;
}

// The list of what saving would change. All counted parts are in it, so no search can hide one.
void App::reviewCounts() {
  const auto& counts = ui_.counting.counts;
  const bool inRacks = any_of(counts.begin(), counts.end(), [&](const auto& count) {
    const auto* item = store_.findById(count.first);
    return item != nullptr && isInSlot(*item);
  });
  ui_.query.clear();
  ui_.open = false;
  goToPage(inRacks ? 1 : 0);
  if (page_ != (inRacks ? Page::Racks : Page::Stock)) return;
  ui_.mode = PageState::Mode::Counting;
  ui_.counting.review = true;
  ui_.counting.cursor = 0;
  ui_.counting.typed.clear();
  message_.clear();
}

// The user has just said how many there are, so an older count of this part would only be in the way.
void App::replaceCount(const string& itemId, int count) {
  const auto waiting = ui_.counting.counts.find(itemId);
  if (waiting != ui_.counting.counts.end()) waiting->second = {count, count};
}

// They are about the parts of this inventory, so another one can't take them over.
string App::waitingCountsText() const {
  const auto counts = static_cast<int>(ui_.counting.counts.size());
  if (counts == 0) return {};
  return "Your " + voiceCount(counts, "count that isn't", "counts that aren't") + " saved will be gone";
}

void App::leaveCount() {
  ui_.mode = PageState::Mode::Browse;
  ui_.counting.review = false;
  ui_.counting.typed.clear();
  const auto counts = static_cast<int>(ui_.counting.counts.size());
  if (counts > 0) {
    setMessage("Your " + voiceCount(counts, "count is", "counts are") +
                   " kept until you close the app. Press Space to go on or save " + (counts == 1 ? "it" : "them"),
               8);
  }
}

// The next part without a count, after the one with the cursor and around the end.
bool App::nextCount() {
  const auto& counts = ui_.counting.counts;
  ui_.counting.typed.clear();
  if (page_ == Page::Racks) {
    const auto* rack = selectedRack();
    if (rack == nullptr) return false;
    const int across = storageGridRows(*rack);
    const int slots = across * storageGridColumns(*rack);
    const int here = rackColumn_ * across + rackRow_;
    for (int step = 1; step <= slots; ++step) {
      const int at = (here + step) % slots;
      const auto* item = itemAtRackSlot(store_, rack->id, look::slotName({at % across, at / across}));
      if (item == nullptr || counts.count(item->id) != 0) continue;
      jumpToRackSlot(at % across, at / across);
      return true;
    }
    return false;
  }
  const auto list = countList();
  const auto here = find_if(list.begin(), list.end(),
                            [&](size_t index) { return store_.items()[index].id == ui_.partId; });
  const auto from = here == list.end() ? list.size() - 1 : static_cast<size_t>(here - list.begin());
  for (size_t step = 1; step <= list.size(); ++step) {
    const auto& item = store_.items()[list[(from + step) % list.size()]];
    if (counts.count(item.id) != 0) continue;
    ui_.partId = item.id;
    return true;
  }
  return false;
}

void App::keepCount() {
  auto& counting = ui_.counting;
  const auto* part = countedPart();
  if (part == nullptr) {
    nextCount();
    return;
  }
  const auto known = counting.counts.find(part->id);
  if (!counting.typed.empty()) {
    const long long typed = atoll(counting.typed.c_str());
    if (typed > numeric_limits<int>::max()) return;
    counting.counts[part->id] = {static_cast<int>(typed), counting.inStock};
  } else if (known == counting.counts.end()) {
    counting.counts[part->id] = {part->quantity, part->quantity};
  }
  if (nextCount()) return;
  const bool more = page_ == Page::Racks && store_.racks().size() > 1;
  setMessage(more ? "Everything here is counted. Press ] for the next rack, or f to finish"
                  : "Everything here is counted. Press f to finish",
             8, UiMessageSeverity::Success);
}

void App::saveCounts() {
  StocktakeCounts counts;
  // A part can be deleted by a scan or by hand after it was counted.
  for (const auto& [id, count] : ui_.counting.counts) {
    if (store_.findById(id) != nullptr) counts[id] = count;
  }
  const auto counted = voiceCount(static_cast<int>(counts.size()), "part", "parts");
  const int changed = applyStocktakeCounts(counts, store_, time(nullptr));
  ui_.counting = {};
  ui_.mode = PageState::Mode::Browse;
  message_.clear();
  logActivity("stocktake", "Physical count completed, " + to_string(changed) + " parts adjusted");
  if (changed == 0) {
    sayDone("Counted " + counted + ", all as expected", false);
    return;
  }
  InventoryCommitDraft draft;
  draft.source = "stocktake";
  draft.reference = makeId();
  draft.message = "Counted " + counted + ", " + to_string(changed) +
                  (changed == 1 ? " was different" : " were different");
  const bool saved = saveInventoryState(draft);
  if (projects_.analysisValid) refreshBomAnalysis();
  if (saved) sayDone("Counted " + counted + ", " + to_string(changed) + " changed");
}

void App::handleCountKey(const KeyEvent& key) {
  dirty_ = true;
  auto& counting = ui_.counting;
  if (counting.review) {
    if (key.type == KeyType::Enter) saveCounts();
    else if (key.type == KeyType::Escape) counting.review = false;
    else if (key.type == KeyType::Up || key.type == KeyType::Down)
      counting.cursor = max(0, counting.cursor + (key.type == KeyType::Down ? 1 : -1));
    return;
  }
  const bool racks = page_ == Page::Racks;
  const auto left = [&] { counting.typed.clear(); };
  switch (key.type) {
    case KeyType::Escape: leaveCount(); return;
    case KeyType::Enter: keepCount(); return;
    case KeyType::Backspace:
      if (!counting.typed.empty()) counting.typed.pop_back();
      return;
    case KeyType::Left:
    case KeyType::Right:
      if (racks) moveRackSlot(key.type == KeyType::Right ? 1 : -1, 0);
      left();
      return;
    case KeyType::Up:
    case KeyType::Down: {
      const int step = key.type == KeyType::Down ? 1 : -1;
      left();
      if (racks) {
        moveRackSlot(0, step);
        return;
      }
      const auto list = countList();
      if (list.empty()) return;
      const auto here = find_if(list.begin(), list.end(),
                                [&](size_t index) { return store_.items()[index].id == ui_.partId; });
      const auto at = here == list.end() ? 0 : static_cast<int>(here - list.begin()) + step;
      ui_.partId = store_.items()[list[static_cast<size_t>(clamp(at, 0, static_cast<int>(list.size()) - 1))]].id;
      return;
    }
    case KeyType::PageUp:
    case KeyType::PageDown:
      if (racks) moveRackPage(key.type == KeyType::PageDown ? 1 : -1);
      left();
      return;
    default: break;
  }
  if (key.type != KeyType::Character) return;
  if (key.ch >= '0' && key.ch <= '9') {
    const auto* part = countedPart();
    if (part == nullptr) return;
    // What a scan adds from now on is not in the number that is being typed.
    if (counting.typed.empty()) counting.inStock = part->quantity;
    if (counting.typed == "0") counting.typed.clear();
    if (counting.typed.size() < 7) counting.typed += key.ch;
  } else if (racks && (key.ch == '[' || key.ch == ']')) {
    moveRackPage(key.ch == ']' ? 1 : -1);
    left();
  } else if (key.ch == 'f' || key.ch == 'F') {
    if (counting.counts.empty()) {
      setMessage("Nothing is counted yet", 4, UiMessageSeverity::Warning);
      return;
    }
    left();
    counting.review = true;
    counting.cursor = 0;
    message_.clear();
  }
}

void App::drawCountLine(look::PageCanvas& page, int x, int y, const InventoryItem& item) const {
  auto& canvas = page.canvas;
  const auto& counting = ui_.counting;
  const auto known = counting.counts.find(item.id);
  const int expected = !counting.typed.empty() ? counting.inStock : item.quantity;
  const int shown = !counting.typed.empty()          ? atoi(counting.typed.c_str())
                    : known != counting.counts.end() ? known->second.result(item.quantity)
                                                     : item.quantity;
  // The number is for the whole part, wherever its pieces are.
  const auto words = item.moreSlots.empty() ? string("You count")
                                            : "You count in " + to_string(item.moreSlots.size() + 1) + " slots";
  int at = canvas.put(x, y, words, Ink::Text, true) + 1;
  look::TextEdit number;
  number.set(to_string(shown), counting.typed.empty());
  page.editField(at, y, 10, number, true);
  at += 12;
  canvas.put(at, y, difference(shown, expected), shown == expected ? Ink::Muted : Ink::Warn);
  page.buttonsRight(y, {{"Next", "Enter", look::ButtonKind::Main}, {"Finish", "f"}});
}

void App::drawCount(look::PageCanvas& page, look::FrameText& about) const {
  about.searchable = false;
  if (ui_.counting.review) drawCountReview(page, about);
  else if (page_ == Page::Racks) drawCountRack(page, about);
  else drawCountList(page, about);
}

// Puts the counts in the slots of a rack. Returns how many slots are counted.
size_t App::markCounted(look::StoreFace& store, const string& rackId) const {
  const auto& counts = ui_.counting.counts;
  size_t done = 0;
  for (auto& [slot, face] : store.slots) {
    face.low = false;
    const auto* item = itemAtRackSlot(store_, rackId, look::slotName(slot));
    const auto count = item == nullptr ? counts.end() : counts.find(item->id);
    if (count == counts.end()) continue;
    ++done;
    const int now = count->second.result(item->quantity);
    face.counted = true;
    // The count is for the whole part, so a slot of several keeps showing its share.
    if (item->moreSlots.empty()) face.count = to_string(now);
    face.low = now != item->quantity;
    face.note = face.low ? "was " + to_string(item->quantity) : "counted";
  }
  if (done > 0) store.extra = to_string(done);
  return done;
}

void App::drawCountRack(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto stores = storeFaces(false);
  const auto* rack = selectedRack();
  if (stores.empty() || rack == nullptr) return;
  const auto active = min(rackSelection_, stores.size() - 1);
  const auto indices = sortedRackIndices();
  size_t doneHere = 0;
  for (size_t index = 0; index < stores.size() && index < indices.size(); ++index) {
    const auto done = markCounted(stores[index], store_.racks()[indices[index]].id);
    if (index == active) doneHere = done;
  }
  about.text = "Counting " + rackTitle(*rack);
  about.note = to_string(doneHere) + " of " + to_string(stores[active].slots.size()) + " counted";
  about.keys = {{"Enter", "next slot"},
                {"Arrows", "jump"},
                {"[ ]", "other rack"},
                {"f", "finish"},
                {"Esc", "stop, your counts stay"}};
  look::storeLine(page, page.top, stores, active, [self](size_t index) {
    self->ui_.counting.typed.clear();
    self->selectRackAt(index);
    self->dirty_ = true;
  });
  const SlotAt here{rackRow_, rackColumn_};
  look::slotGrid(page, page.top + (page.small ? 1 : 5), stores[active], here, false, [self](SlotAt slot) {
    self->ui_.counting.typed.clear();
    self->jumpToRackSlot(slot.first, slot.second);
  });

  auto& canvas = page.canvas;
  const int y = look::openSlotStrip(page);
  const int words = page.text + 4;
  canvas.put(page.text, y, look::slotName(here), Ink::Accent, true);
  const auto* item = selectedRackItem();
  if (item == nullptr) {
    canvas.put(words, y, "Free slot", Ink::Text, true);
    page.buttonsRight(y + 1, {{"Next", "Enter", look::ButtonKind::Main}, {"Finish", "f"}});
    return;
  }
  const auto facts = factsOf(item->id, item->partName);
  canvas.put(words, y,
             look::fit(trim(facts.value + "  " + facts.type + "  " + facts.package + "  " + facts.rating), 60),
             Ink::Text, true);
  canvas.putRight(page.right, y, "should be " + to_string(item->quantity), Ink::Muted);
  drawCountLine(page, words, y + 1, *item);
}

void App::drawCountList(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  const auto& counts = ui_.counting.counts;
  const auto list = countList();
  size_t done = 0;
  for (const auto index : list) done += counts.count(store_.items()[index].id);
  about.text = store_.racks().empty() ? "Counting all parts" : "Counting the parts outside racks";
  about.note = to_string(done) + " of " + to_string(list.size()) + " counted";
  about.keys = {{"Enter", "next part"}, {"Up/Down", "jump"}, {"f", "finish"}, {"Esc", "stop, your counts stay"}};
  if (list.empty()) {
    page.canvas.put(page.text, page.top + 1, "Every part has a slot in a rack.", Ink::Text, true);
    return;
  }
  look::Flow flow;
  for (const auto index : list) {
    const auto& item = store_.items()[index];
    if (item.id == ui_.partId) {
      flow.cursorInNext(0, 3);
      flow.add(4, [this, &page, &item, index](int y) {
        const auto facts = rowOf(index).facts;
        page.opened(y, 4);
        page.canvas.put(page.text, y + 1, look::fit(facts.value, facts.type.empty() ? 24 : 10), Ink::Text, true);
        page.canvas.put(page.text + 11, y + 1, look::fit(facts.type + "  " + facts.package + "  " + facts.rating, 46));
        page.canvas.putRight(page.right, y + 1, "should be " + to_string(item.quantity), Ink::Muted);
        drawCountLine(page, page.text + 11, y + 2, item);
      });
      continue;
    }
    flow.add(1, [this, self, &page, &counts, &item, index](int y) {
      auto row = rowOf(index);
      const auto count = counts.find(item.id);
      if (count != counts.end()) {
        row.count = count->second.result(item.quantity);
        row.countInk = row.count == item.quantity ? Ink::Text : Ink::Warn;
        row.place = row.count == item.quantity ? "counted" : "was " + to_string(item.quantity);
        row.placed = true;
      }
      look::partRow(page, y, row, count == counts.end() ? look::RowLook::Plain : look::RowLook::Faint, false);
      page.canvas.click(page.left, y, look::kColumnWidth, 1, "count." + item.id, [self, id = item.id] {
        self->ui_.counting.typed.clear();
        self->ui_.partId = id;
        self->dirty_ = true;
      });
    });
  }
  flow.draw(page, page.top, page.bottom, ui_.counting.scroll);
}

// What saving the counts would change, before it does.
void App::drawCountReview(look::PageCanvas& page, look::FrameText& about) const {
  auto& canvas = page.canvas;
  const auto& counting = ui_.counting;
  vector<pair<size_t, int>> different;
  int same = 0;
  const auto& items = store_.items();
  for (const auto index : searchResult().parts) {
    const auto count = counting.counts.find(items[index].id);
    if (count == counting.counts.end()) continue;
    const int now = count->second.result(items[index].quantity);
    if (now == items[index].quantity) ++same;
    else different.emplace_back(index, now);
  }
  about.text = "Finish counting";
  about.note = voiceCount(static_cast<int>(counting.counts.size()), "part", "parts") + " counted";
  about.keys = {{"Enter", different.empty() ? "done" : "save the counts"}, {"Esc", "keep counting"}};
  if (different.size() > 8) about.keys.insert(about.keys.begin(), {"Up/Down", "see them all"});

  const int left = static_cast<int>(items.size()) - same - static_cast<int>(different.size());
  string rest = different.empty() ? "Everything you counted is as expected."
                : same == 0       ? string()
                                  : voiceCount(same, "other is", "others are") + " as expected.";
  if (left > 0)
    rest += (rest.empty() ? "" : " ") + voiceCount(left, "part isn't", "parts aren't") + " counted and won't change.";
  const int footer = page.bottom - 1;
  canvas.put(page.text, different.empty() ? page.top + 1 : footer - 1, look::fit(rest, 86), Ink::Muted);
  page.buttonsRight(footer, {{different.empty() ? "Done" : "Save the counts", "Enter", look::ButtonKind::Main},
                             {"Keep counting", "Esc"}});
  if (different.empty()) return;

  page.heading(page.top, "Different", to_string(different.size()));
  const int top = page.top + (page.small ? 1 : 2);
  const int rows = footer - 2 - top;
  const int most = max(0, static_cast<int>(different.size()) - rows);
  const int from = min(counting.cursor, most);
  for (int row = 0; row < rows && from + row < static_cast<int>(different.size()); ++row) {
    const auto& [index, now] = different[static_cast<size_t>(from + row)];
    auto part = rowOf(index);
    const auto& facts = part.facts;
    const int y = top + row;
    canvas.put(page.text, y, look::fit(facts.value, facts.type.empty() ? 24 : 10), Ink::Text, true);
    canvas.put(page.text + 11, y, look::fit(facts.type, 13), Ink::Second);
    canvas.put(page.text + 25, y, look::fit(facts.package, 8), Ink::Second);
    canvas.put(page.text + 34, y, look::fit(facts.rating, 20), Ink::Second);
    canvas.put(page.text + 55, y, look::fitPlace(part.place, 18), Ink::Second);
    const auto after = to_string(now);
    canvas.putRight(page.right, y, after, Ink::Warn, true);
    canvas.putRight(page.right - static_cast<int>(after.size()), y, to_string(items[index].quantity) + " to ",
                    Ink::Muted);
  }
}

}  // namespace inventatory
