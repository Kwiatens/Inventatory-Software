// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The Parts page: finds a part, shows where it is, and changes how many there are.

#include "App.h"

#include "core/inventory/VendorProvider.h"
#include "core/text/Voice.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <functional>
#include <limits>
#include <set>

namespace inventatory {

using namespace std;
using look::Ink;

namespace {

constexpr size_t kCloseParts = 6;
constexpr double kCloseDecades = 1.0;  // ten times more or less
constexpr size_t kRoomyResults = 8;  // up to this many results also show the maker
constexpr const char* kTabs[] = {"Specs", "Buy", "History", "Notes"};
constexpr const char* kOutside = " \xE2\x86\x97";

void mix(size_t& stamp, size_t value) { stamp ^= value + 0x9e3779b9U + (stamp << 6U) + (stamp >> 2U); }

string makerAndNumber(const look::PartFacts& facts) {
  const auto maker = facts.maker == "Unknown" ? string() : facts.maker;
  return trim(maker + "  " + facts.number);
}

Ink countInk(const InventoryItem& item, int threshold) {
  if (item.quantity <= 0) return Ink::Bad;
  return isLowStock(item, threshold) ? Ink::Warn : Ink::Text;
}

vector<string> wrapped(const string& text, size_t columns, size_t lines) {
  vector<string> rows;
  string row;
  string word;
  const auto endWord = [&] {
    if (word.empty()) return;
    if (!row.empty() && displayWidth(row) + 1 + displayWidth(word) > columns) {
      rows.push_back(row);
      row.clear();
    }
    row += (row.empty() ? "" : " ") + word;
    word.clear();
  };
  for (const char ch : text) {
    if (ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t') endWord();
    else word += ch;
    if (ch == '\n' && !row.empty()) {
      rows.push_back(row);
      row.clear();
    }
  }
  endWord();
  if (!row.empty()) rows.push_back(row);
  if (rows.size() > lines) {
    rows.resize(lines);
    rows.back() += " ...";
  }
  return rows;
}

}  // namespace

string App::lookStamp() const {
  if (!look_.frameStamp.empty()) return look_.frameStamp;
  size_t stamp = store_.items().size();
  const hash<string> hashed;
  for (const auto& item : store_.items()) {
    mix(stamp, hashed(item.id));
    mix(stamp, static_cast<size_t>(item.quantity));
    mix(stamp, static_cast<size_t>(item.lastUpdated));
    mix(stamp, hashed(item.partName));
    mix(stamp, hashed(item.rackId));
    mix(stamp, hashed(item.rackSlot));
    mix(stamp, hashed(item.location));
    mix(stamp, item.parameters.size());
  }
  for (const auto& rack : store_.racks()) mix(stamp, hashed(rack.id + rack.code));
  return to_string(stamp) + (inventoryCommits_.empty() ? string() : inventoryCommits_.front().id);
}

const NewLook::Found& App::lookFound() const {
  const auto query = trim(look_.query);
  const auto stamp = lookStamp() + "|" + to_string(settings_.lowStockThreshold) + "|" + query;
  if (look_.foundFor == stamp) return look_.found;
  look_.foundFor = stamp;
  look_.found = findLookParts(query);
  return look_.found;
}

NewLook::Found App::findLookParts(const string& query) const {
  NewLook::Found found;
  const auto& items = store_.items();
  for (const auto& item : items) found.facts.push_back(look::partFacts(item));

  const auto bySize = [&](size_t lhs, size_t rhs) {
    const auto& left = found.facts[lhs];
    const auto& right = found.facts[rhs];
    if (left.group != right.group) {
      if ((left.group == "Other parts") != (right.group == "Other parts")) return right.group == "Other parts";
      return left.group < right.group;
    }
    if (left.measured != right.measured) return left.measured;
    if (left.size != right.size) return left.size < right.size;
    if (left.value != right.value) return left.value < right.value;
    if (left.package != right.package) return left.package < right.package;
    return items[lhs].id < items[rhs].id;
  };
  if (query.empty()) {
    for (size_t index = 0; index < items.size(); ++index) found.parts.push_back(index);
    sort(found.parts.begin(), found.parts.end(), bySize);
    return found;
  }

  const auto matches = rankedFilterItems(items, query, store_.racks(), settings_.lowStockThreshold);
  const bool byValue = any_of(matches.begin(), matches.end(), [](const InventorySearchMatch& match) { return match.hasPhysicalComparison; });
  for (const auto& match : matches) {
    const auto& facts = found.facts[match.itemIndex];
    // A transistor with a leakage current of 100 nA is no answer to "100n".
    const bool named = containsInsensitive(facts.number + " " + items[match.itemIndex].partName, query);
    if (match.hasPhysicalComparison ? match.band == PhysicalValueMatchBand::Exact : !byValue || named) found.parts.push_back(match.itemIndex);
  }
  sort(found.parts.begin(), found.parts.end(), [&](size_t lhs, size_t rhs) {
    if (!byValue) return bySize(lhs, rhs);
    if (items[lhs].quantity != items[rhs].quantity) return items[lhs].quantity > items[rhs].quantity;
    return items[lhs].id < items[rhs].id;
  });

  const auto wanted = look::typedValue(query, found.parts.empty() ? PhysicalValueType::Unknown : found.facts[found.parts.front()].kind);
  if (!wanted.has_value()) return found;
  found.value = look::typedValueText(query, *wanted);
  const auto distance = [&](size_t index) { return abs(log10(found.facts[index].size / wanted->value)); };
  vector<size_t> near;
  for (size_t index = 0; index < items.size(); ++index) {
    const auto& facts = found.facts[index];
    if (!facts.measured || facts.kind != wanted->type || facts.size <= 0.0 || distance(index) > kCloseDecades) continue;
    if (find(found.parts.begin(), found.parts.end(), index) == found.parts.end()) near.push_back(index);
  }
  sort(near.begin(), near.end(), [&](size_t lhs, size_t rhs) {
    if (distance(lhs) != distance(rhs)) return distance(lhs) < distance(rhs);
    if (items[lhs].quantity != items[rhs].quantity) return items[lhs].quantity > items[rhs].quantity;
    return items[lhs].id < items[rhs].id;
  });
  if (near.size() > kCloseParts) near.resize(kCloseParts);
  found.closeTo = move(near);
  return found;
}

vector<size_t> App::lookPartOrder() const {
  const auto& found = lookFound();
  auto order = found.parts;
  order.insert(order.end(), found.closeTo.begin(), found.closeTo.end());
  return order;
}

const InventoryItem* App::lookPart() const {
  if (page_ == Page::Racks) return selectedRackItem();
  const auto order = lookPartOrder();
  if (order.empty()) return nullptr;
  for (const auto index : order) {
    if (store_.items()[index].id == look_.partId) return &store_.items()[index];
  }
  // Nothing was found, only parts that are close to it, so none of them is the answer yet.
  if (lookFound().parts.empty()) return nullptr;
  return &store_.items()[order.front()];
}

look::PartRow App::lookRow(size_t itemIndex) const {
  const auto& item = store_.items()[itemIndex];
  look::PartRow row;
  row.facts = lookFound().facts[itemIndex];
  row.place = look::placeText(item, store_.racks());
  row.placed = look::hasPlace(item, store_.racks());
  row.count = item.quantity;
  row.countInk = countInk(item, settings_.lowStockThreshold);
  return row;
}

look::PartFacts App::lookFactsOf(const string& itemId, const string& nameThen) const {
  const auto& items = store_.items();
  const auto& facts = lookFound().facts;
  for (size_t index = 0; index < items.size(); ++index) {
    if (items[index].id == itemId) return facts[index];
  }
  look::PartFacts gone;
  gone.value = nameThen;
  return gone;
}

string App::lookUsedIn(const InventoryItem& item) const {
  string names;
  size_t more = 0;
  for (const auto& project : bomProjects_) {
    if (lookProjectFacts(project).itemIds.count(item.id) == 0) continue;
    if (names.empty()) names = project.name;
    else ++more;
  }
  return more == 0 ? names : look::fit(names, 24) + ", " + to_string(more) + " more";
}

void App::selectLookPart(const string& itemId, bool opened) {
  const auto order = lookPartOrder();
  const bool listed = any_of(order.begin(), order.end(), [&](size_t index) { return store_.items()[index].id == itemId; });
  if (!listed) look_.query.clear();
  if (!look_.open || !opened) look_.tab = 0;
  look_.partId = itemId;
  look_.open = opened;
  look_.mode = NewLook::Mode::Browse;
  // Editing, deleting and the shop offers work on the part that is selected on the old page.
  selectStockItemById(itemId);
  dirty_ = true;
}

int App::lookOpenPartRows(bool small) const { return small ? 13 : 17; }

void App::drawLookOpenPart(look::PageCanvas& page, int y, const InventoryItem& item) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto facts = lookFactsOf(item.id, item.partName);
  const int details = page.text + 11;
  const int values = page.text + 24;
  const int first = page.small ? y : y + 1;
  page.opened(y, lookOpenPartRows(page.small), look_.mode == NewLook::Mode::Deleting ? Ink::Warn : Ink::Accent);

  canvas.put(page.text, first, look::fit(facts.value, facts.type.empty() ? 24 : 10), Ink::Text, true);
  canvas.put(details, first, look::fit(facts.type, 13));
  canvas.put(page.text + 25, first, look::fit(facts.package, 8));
  canvas.put(page.text + 34, first, look::fit(facts.rating, 24));
  page.pieces(first, item.quantity, countInk(item, settings_.lowStockThreshold));
  canvas.put(details, first + 1, look::fit(makerAndNumber(facts), 56), Ink::Muted);

  const int tabRow = first + 3;
  int x = details;
  for (int tab = 0; tab < 4; ++tab) {
    const string name = kTabs[tab];
    const string id = "tab." + name;
    const bool here = tab == look_.tab;
    const int from = x;
    x = canvas.put(x, tabRow, name, here || canvas.hovered(id) ? Ink::Text : Ink::Muted, here);
    if (here) {
      for (int column = from; column < x; ++column) canvas.put(column, tabRow + 1, "\xE2\x94\x81", Ink::Accent);
    }
    canvas.click(from, tabRow, x - from, 1, id, [self, tab] {
      self->look_.tab = tab;
      self->dirty_ = true;
    });
    x += 3;
  }

  const int body = page.small ? tabRow + 2 : tabRow + 3;
  if (look_.tab == 0) {
    auto specs = look::partSpecs(item);
    const auto usedIn = lookUsedIn(item);
    const size_t room = page.small ? 4 : 5;
    if (specs.size() > room - (usedIn.empty() ? 0 : 1)) specs.resize(room - (usedIn.empty() ? 0 : 1));
    if (!usedIn.empty()) specs.emplace_back("Used in", usedIn);
    int row = body;
    for (const auto& [label, value] : specs) {
      canvas.put(details, row, label, Ink::Muted);
      canvas.put(values, row, look::fit(value, 32));
      ++row;
    }
    if (specs.empty()) canvas.put(details, row++, "No specs saved for this part.", Ink::Muted);
    const int linkRow = max(row + (page.small ? 0 : 1), page.small ? first + 10 : first + 11);
    int at = details;
    const auto link = [&](const string& words, const string& url, const string& what) {
      if (url.empty()) return;
      const string id = "link." + what;
      const int from = at;
      at = canvas.put(at, linkRow, words + kOutside, canvas.hovered(id) ? Ink::Text : Ink::Link);
      canvas.click(from, linkRow, at - from, 1, id, [self, url, what] { self->openCurrentUrl(url, what); });
      at = max(at + 3, values);
    };
    link("Datasheet", item.datasheetUrl, "datasheet");
    const auto store = vendorDisplayName(item.vendorMetadata.provider);
    link(store.empty() ? "Product page" : store, item.productUrl, "product");
  } else if (look_.tab == 1) {
    const auto* selected = selectedItem();
    const auto offers = selected != nullptr && selected->id == item.id ? selectedItemOffers() : vector<VendorOffer>();
    int row = body;
    set<string> shown;
    for (const auto& offer : offers) {
      if (row >= body + 5) break;
      const auto store = vendorDisplayName(offer.provider);
      const auto price = offer.breaks.empty() ? string() : formatPriceMicros(offer.breaks.front().unitMicros) + " " + offer.currency;
      const auto smallest = max(offer.minimumOrder, offer.breaks.empty() ? uint64_t{1} : offer.breaks.front().quantity);
      // The same part on a cut tape and on a small reel costs the same.
      if (!shown.insert(store + price + to_string(smallest)).second) continue;
      const string id = "offer." + to_string(row - body);
      canvas.put(details, row, store, canvas.hovered(id) ? Ink::Link : Ink::Text, true);
      canvas.put(values, row, look::fit(price, 12));
      canvas.put(values + 13, row, look::fit("from " + to_string(smallest), 11), Ink::Muted);
      const bool gone = !offer.orderable || (offer.stock.has_value() && *offer.stock == 0);
      canvas.put(values + 25, row, gone ? "sold out" : offer.stock.has_value() ? "in stock" : "", gone ? Ink::Warn : Ink::Muted);
      if (!offer.productUrl.empty()) {
        canvas.click(details, row, 46, 1, id, [self, url = offer.productUrl] { self->openCurrentUrl(url, "shop"); });
      }
      ++row;
    }
    if (offers.empty()) canvas.put(details, row, "No shop prices for this part yet.", Ink::Muted);
  } else if (look_.tab == 2) {
    int row = body;
    for (const auto& movement : inventoryMovements_) {
      if (movement.itemId != item.id) continue;
      if (row >= body + (page.small ? 5 : 6)) break;
      canvas.put(details, row, shortTimestampString(movement.occurredAt), Ink::Muted);
      const auto change = to_string(movement.quantityBefore) + " to " + to_string(movement.quantityAfter);
      canvas.put(details + 19, row, look::fit(change, 14));
      const auto words = movementText(movement);
      const auto why = words.rfind(", ");
      canvas.put(details + 34, row, look::fit(why == string::npos ? string() : words.substr(why + 2), 13), Ink::Muted);
      ++row;
    }
    if (row == body) canvas.put(details, row, "Nothing has happened to this part yet.", Ink::Muted);
  } else {
    int row = body;
    for (const auto& line : wrapped(item.notes, 46, page.small ? 5 : 6)) canvas.put(details, row++, line);
    if (row == body) canvas.put(details, row, "No notes. Press e to write one.", Ink::Muted);
  }

  const auto& racks = store_.racks();
  const auto rack = find_if(racks.begin(), racks.end(), [&](const InventatoryRack& candidate) { return candidate.id == item.rackId; });
  if (rack != racks.end() && isValidRackSlot(item.rackSlot)) {
    look::StoreFace face;
    face.name = rackTitle(*rack);
    face.across = storageGridRows(*rack);
    face.down = storageGridColumns(*rack);
    for (const auto& other : store_.items()) {
      if (other.rackId != rack->id || !isValidRackSlot(other.rackSlot)) continue;
      face.slots[{other.rackSlot[0] - 'A', atoi(other.rackSlot.c_str() + 1) - 1}] = {};
    }
    const look::SlotAt here{item.rackSlot[0] - 'A', atoi(item.rackSlot.c_str() + 1) - 1};
    look::placePicture(page, first + 1, face, here);
    canvas.click(page.text + 60, first + 1, 27, page.small ? 12 : 13, "place", [self, id = item.id] {
      const auto* part = self->store_.findById(id);
      if (part == nullptr) return;
      self->openLookPage(1);
      self->showLookPlace(*part);
    });
  } else if (look::hasPlace(item, racks)) {
    look::StoreFace face;
    face.name = look::placeText(item, racks);
    look::placePicture(page, first + 1, face, {});
  } else {
    canvas.put(page.text + 67, first + 1, "No place yet", Ink::Dim);
  }

  const int buttonRow = page.small ? y + 12 : y + 15;
  if (look_.mode == NewLook::Mode::Deleting) {
    // A small window has the rack picture beside the buttons, so the question starts further left.
    const int at = canvas.put(page.small ? page.text : details, buttonRow, item.quantity == 0 ? string("Delete this part?")
                                                                     : "Delete it and its " + voiceCount(item.quantity, "piece", "pieces") + "?", Ink::Text, true) + 2;
    page.buttons(at, buttonRow, {{"Delete", "Enter", look::ButtonKind::Main}, {"Keep it", "Esc"}});
  } else if (look_.mode == NewLook::Mode::Amount) {
    drawLookAmount(page, details, buttonRow, false);
  } else {
    page.buttons(details, buttonRow,
                 {{"Take", "t", look::ButtonKind::Main}, {"Set count", "a"}, {"Move", "m"}, {"Print", "p"}, {"Edit", "e"}});
  }
}

void App::drawLookParts(look::PageCanvas& page, look::FrameText& about) const {
  using Mode = NewLook::Mode;
  auto* self = const_cast<App*>(this);
  const auto& found = lookFound();
  const auto& items = store_.items();
  const bool searched = !trim(look_.query).empty();
  const auto* part = lookPart();
  const bool typing = look_.mode == Mode::Typing;
  const bool open = look_.open && part != nullptr && !typing;

  about.text = look_.query;
  about.hint = "Search a value, a part number or a place";
  about.typing = typing;
  about.note = voiceCount(static_cast<int>(found.parts.size()), "part", "parts");
  if (look_.mode == Mode::Deleting) {
    about.keys = {{"Enter", "delete it"}, {"Esc", "keep it"}};
  } else if (look_.mode == Mode::Amount) {
    about.keys = {{"Up/Down", "more or less"}, {"Enter", look_.amountKind == NewLook::Amount::Take ? "take" : "set"}, {"Esc", "cancel"}};
  } else if (searched && part == nullptr) {
    about.keys = {{"Enter", "add it"}, {"Esc", "clear"}};
    if (!found.closeTo.empty()) about.keys.insert(about.keys.begin() + 1, {"Up/Down", "choose"});
  } else if (typing) {
    about.keys = {{"Enter", searched ? "open it" : "done"}, {"Up/Down", "choose"}, {"Esc", "clear"}};
  } else if (open) {
    about.keys = {{"t", "take"}, {"Esc", look_.cameFromRacks ? "back to the rack" : "close"}, {"Up/Down", "next part"},
                  {"/", "search"}, {"Space", "all actions"}};
    if (!look_.resultCommit.empty() && time(nullptr) <= look_.resultUntil) about.keys[0] = {"u", "undo"};
  } else {
    about.keys = {{"/", "search"}, {"Up/Down", "choose"}, {"Enter", "open"}, {"t", "take"}, {"n", "add parts"}, {"Space", "all actions"}};
  }

  look::Flow flow;
  const auto addPart = [&](size_t index, bool faint, bool roomy, bool repeated, int headingAbove) {
    const auto& item = items[index];
    const bool chosen = part != nullptr && part->id == item.id;
    if (chosen && open) {
      flow.cursorInNext(-headingAbove, lookOpenPartRows(page.small));
      flow.add(lookOpenPartRows(page.small), [this, &page, &item](int y) { drawLookOpenPart(page, y, item); });
      return;
    }
    const int rows = roomy ? 2 : 1;
    if (chosen) flow.cursorInNext(-headingAbove, rows - 1);
    flow.add(rows, [this, self, &page, index, faint, roomy, repeated, chosen, rows](int y) {
      const auto row = lookRow(index);
      const string id = "part." + store_.items()[index].id;
      if (chosen || page.canvas.hovered(id)) page.canvas.fill(page.left, y, look::kColumnWidth, rows, Ink::Panel);
      look::partRow(page, y, row, chosen ? look::RowLook::Chosen : faint ? look::RowLook::Faint : look::RowLook::Plain, repeated);
      if (roomy) {
        if (chosen) page.canvas.fill(page.left, y + 1, 1, 1, Ink::Accent);
        page.canvas.put(page.text + 11, y + 1, look::fit(makerAndNumber(row.facts), 56), Ink::Muted);
      }
      page.canvas.click(page.left, y, look::kColumnWidth, rows, id,
                        [self, itemId = store_.items()[index].id] { self->selectLookPart(itemId, true); });
    });
  };
  const auto isOpen = [&](size_t index) { return open && items[index].id == part->id; };

  if (!searched) {
    string group;
    string valueAbove;
    for (size_t position = 0; position < found.parts.size(); ++position) {
      const auto index = found.parts[position];
      const auto& facts = found.facts[index];
      const bool first = facts.group != group;
      if (first) {
        group = facts.group;
        valueAbove.clear();
        if (position > 0) flow.gap(1);
        const auto count = count_if(found.parts.begin(), found.parts.end(), [&](size_t other) { return found.facts[other].group == group; });
        flow.addHeading(page.small ? 0 : 1, [&page, group, count](int y) { page.heading(y, group, voiceCount(static_cast<int>(count), "part", "parts")); });
      }
      if (!first && isOpen(index)) flow.gap(1);
      addPart(index, false, false, facts.value == valueAbove, first ? (page.small ? 1 : 2) : 0);
      if (isOpen(index)) flow.gap(1);
      valueAbove = isOpen(index) ? string() : facts.value;
    }
  } else {
    const bool roomy = !page.small && found.parts.size() <= kRoomyResults;
    if (found.parts.empty()) {
      flow.gap(page.small ? 0 : 1);
      flow.add(3, [&page, words = trim(look_.query), value = found.value, chosen = part != nullptr](int y) {
        page.canvas.put(page.text, y, look::fit(value.empty() ? "Nothing here is called " + words + "." : "You have no " + value + ".", 80), Ink::Text, true);
        if (!chosen) page.buttons(page.text, y + 2, {{"Add it", "Enter", look::ButtonKind::Main}});
      });
      flow.gap(1);
    } else if (!page.small && !isOpen(found.parts.front())) {
      flow.gap(1);
    }
    for (const auto index : found.parts) {
      addPart(index, false, roomy, false, 1);
      if (isOpen(index)) flow.gap(page.small ? 1 : 2);
      else if (roomy) flow.gap(1);
    }
    if (!found.closeTo.empty()) {
      flow.gap(1);
      flow.addHeading(page.small ? 0 : 1, [&page](int y) { page.canvas.put(page.text, y, "Close to it", Ink::Muted); });
      for (const auto index : found.closeTo) {
        addPart(index, true, false, false, 0);
        if (isOpen(index)) flow.gap(1);
      }
    }
  }
  flow.draw(page, page.top, page.bottom, look_.partScroll);
}

void App::handleLookPartsKey(const KeyEvent& key) {
  // An empty inventory shows the ways to add a part.
  if (store_.items().empty() && (key.type == KeyType::Up || key.type == KeyType::Down || key.type == KeyType::Enter)) {
    handleLookAddKey(key);
    return;
  }
  const auto* part = lookPart();
  switch (key.type) {
    case KeyType::Up: moveLookCursor(-1); return;
    case KeyType::Down: moveLookCursor(1); return;
    case KeyType::PageUp: moveLookCursor(-10); return;
    case KeyType::PageDown: moveLookCursor(10); return;
    case KeyType::Home: moveLookCursor(-numeric_limits<int>::max() / 2); return;
    case KeyType::End: moveLookCursor(numeric_limits<int>::max() / 2); return;
    case KeyType::Enter:
      if (part == nullptr) beginLookAdd();
      else if (look_.open) beginLookAmount(NewLook::Amount::Take);
      else selectLookPart(part->id, true);
      return;
    case KeyType::Escape:
      if (look_.open) {
        look_.open = false;
        if (look_.cameFromRacks) {
          openLookPage(1);
          if (const auto* shown = store_.findById(look_.partId)) showLookPlace(*shown);
        }
      } else {
        look_.query.clear();
      }
      return;
    case KeyType::Left:
    case KeyType::Right:
    case KeyType::Tab:
      if (look_.open) look_.tab = (look_.tab + (key.type == KeyType::Left ? 3 : 1)) % 4;
      return;
    default:
      break;
  }
  if (key.type == KeyType::Character && (key.ch == 'n' || key.ch == 'N')) {
    beginLookAdd();
    return;
  }
  handleLookPartKey(key);
}

bool App::handleLookPartKey(const KeyEvent& key) {
  const auto* item = lookPart();
  if (item == nullptr) return false;
  const auto itemId = item->id;
  if (key.type == KeyType::Delete) {
    if (page_ != Page::Stock) changePage(Page::Stock);
    selectLookPart(itemId, true);
    askLookDelete(itemId);
    return true;
  }
  if (key.type != KeyType::Character) return false;
  switch (key.ch) {
    case 't': case 'T': beginLookAmount(NewLook::Amount::Take); return true;
    case 'a': case 'A': beginLookAmount(NewLook::Amount::Count); return true;
    case 'm': case 'M': beginLookMove(page_ == Page::Stock); return true;
    case 'p': case 'P': printLabelForItem(*item, "Printed label for ", false); return true;
    case 'e': case 'E': {
      const bool fromRacks = page_ == Page::Racks;
      selectStockItemById(itemId);
      beginEditCurrentItem(false);
      partFormFromRacks_ = fromRacks;
      beginLookPartForm();
      return true;
    }
    default: return false;
  }
}

void App::leaveToOldPage(const function<void()>& open) {
  look_.mode = NewLook::Mode::Browse;
  open();
  dirty_ = true;
}

void App::beginLookAmount(NewLook::Amount kind) {
  const auto* item = lookPart();
  if (item == nullptr) return;
  if (kind == NewLook::Amount::Take && item->quantity <= 0) {
    setMessage("There are none left to take. Press a if you found some", 5, UiMessageSeverity::Warning);
    return;
  }
  const int count = item->quantity;
  if (page_ == Page::Stock) selectLookPart(string(item->id), true);
  look_.mode = NewLook::Mode::Amount;
  look_.amountKind = kind;
  look_.amountText = kind == NewLook::Amount::Take ? "1" : to_string(count);
  look_.amountUntouched = true;
  look_.amountFrom = count;
  message_.clear();
}

int App::lookAmountResult(bool& valid) const {
  const auto* item = lookPart();
  valid = false;
  if (item == nullptr || look_.amountText.empty()) return 0;
  const long long typed = atoll(look_.amountText.c_str());
  // The user has counted what was there. What a scan has added or taken since then is not in that number.
  const long long result = look_.amountKind == NewLook::Amount::Take ? item->quantity - typed
                                                                     : typed + item->quantity - look_.amountFrom;
  valid = result >= 0 && result <= numeric_limits<int>::max() && (look_.amountKind == NewLook::Amount::Count || typed > 0);
  return valid ? static_cast<int>(result) : 0;
}

void App::drawLookAmount(look::PageCanvas& page, int x, int y, bool buttonRight) const {
  const auto* item = lookPart();
  if (item == nullptr) return;
  auto& canvas = page.canvas;
  const bool take = look_.amountKind == NewLook::Amount::Take;
  bool valid = false;
  const int result = lookAmountResult(valid);
  int at = canvas.put(x, y, take ? "Take" : "You count", Ink::Text, true) + 1;
  page.field(at, y, 9, look_.amountText, true);
  at += 11;
  if (!valid) {
    const bool tooMany = take && atoll(look_.amountText.c_str()) > item->quantity;
    canvas.put(at, y, tooMany ? "There are only " + to_string(item->quantity) : string("Type how many"), Ink::Warn);
    return;
  }
  if (result != item->quantity) {
    at = canvas.put(at, y, to_string(item->quantity) + " to ", Ink::Muted);
    at = canvas.put(at, y, to_string(result), Ink::Accent, true);
  } else {
    at = canvas.put(at, y, "same as before", Ink::Muted);
  }
  const vector<look::Button> done{{take ? "Take " + look_.amountText : "Set to " + to_string(result), "Enter", look::ButtonKind::Main}};
  if (buttonRight) page.buttonsRight(y, done);
  else page.buttons(at + 3, y, done);
}

void App::handleLookAmountKey(const KeyEvent& key) {
  const auto* item = lookPart();
  if (item == nullptr || key.type == KeyType::Escape) {
    look_.mode = NewLook::Mode::Browse;
    return;
  }
  auto& typed = look_.amountText;
  if (key.type == KeyType::Up || key.type == KeyType::Down) {
    const bool take = look_.amountKind == NewLook::Amount::Take;
    const long long most = take ? item->quantity : numeric_limits<int>::max();
    typed = to_string(clamp<long long>(atoll(typed.c_str()) + (key.type == KeyType::Up ? 1 : -1), take ? 1 : 0, most));
    look_.amountUntouched = false;
  } else if (key.type == KeyType::Backspace) {
    eraseLastCharacter(typed);
    look_.amountUntouched = false;
  } else if (key.type == KeyType::Character && key.ch >= '0' && key.ch <= '9') {
    if (look_.amountUntouched) typed.clear();
    look_.amountUntouched = false;
    if (typed == "0") typed.clear();
    if (typed.size() < 7) typed += key.ch;
  } else if (key.type == KeyType::Enter) {
    bool valid = false;
    const int result = lookAmountResult(valid);
    if (!valid) return;
    look_.mode = NewLook::Mode::Browse;
    const auto name = look::partFacts(*item).name();
    if (result == item->quantity) return;
    if (look_.amountKind == NewLook::Amount::Take) {
      const auto words = "Took " + to_string(item->quantity - result) + " of " + name;
      setLookCount(item->id, result, words + ", " + to_string(result) + " left", words);
    } else {
      const auto from = to_string(item->quantity);
      setLookCount(item->id, result, name + ": " + from + " to " + to_string(result), "Set " + name + " from " + from + " to " + to_string(result));
    }
  }
}

bool App::setLookCount(const string& itemId, int count, const string& said, const string& forHistory) {
  auto* item = store_.findById(itemId);
  if (item == nullptr) return false;
  const int before = item->quantity;
  item->quantity = count;
  item->lastUpdated = time(nullptr);
  logActivity(count > before ? "stock" : "usage", item->partName + " quantity set to " + to_string(count));
  InventoryCommitDraft draft;
  draft.message = forHistory;
  const bool saved = saveInventoryState(draft);
  if (projects_.analysisValid) refreshBomAnalysis();
  if (saved) lookSaid(said);
  dirty_ = true;
  return saved;
}

}  // namespace inventatory
