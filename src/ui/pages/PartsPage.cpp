// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The Parts page: finds a part, shows where it is, and changes how many there are.

#include "App.h"

#include "core/inventory/VendorProvider.h"
#include "core/vendor/VendorPurchase.h"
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

string App::contentStamp() const {
  if (!ui_.frameStamp.empty()) return ui_.frameStamp;
  size_t stamp = store_.items().size();
  const hash<string> hashed;
  for (const auto& item : store_.items()) {
    mix(stamp, hashed(item.id));
    mix(stamp, static_cast<size_t>(item.quantity));
    mix(stamp, static_cast<size_t>(item.lastUpdated));
    mix(stamp, hashed(item.partName));
    mix(stamp, hashed(item.rackId));
    mix(stamp, hashed(item.rackSlot));
    for (const auto& held : item.moreSlots) mix(stamp, hashed(held.rackId + held.slot));
    mix(stamp, hashed(item.location));
    mix(stamp, item.parameters.size());
  }
  for (const auto& rack : store_.racks()) mix(stamp, hashed(rack.id + rack.code));
  return to_string(stamp) + (inventoryCommits_.empty() ? string() : inventoryCommits_.front().id);
}

const PageState::Found& App::searchResult() const {
  const auto query = trim(ui_.query);
  const auto stamp = contentStamp() + "|" + to_string(settings_.lowStockThreshold) + "|" + query;
  if (ui_.foundFor == stamp) return ui_.found;
  const bool sameSearch = ui_.foundQuery == query;
  ui_.foundFor = stamp;
  ui_.foundQuery = query;
  ui_.found = findParts(query);
  if (sameSearch && ui_.open) {
    // A scan can change the opened part so that the search doesn't find it any more. It stays, and so does what is
    // being typed about it.
    auto& found = ui_.found;
    const auto& items = store_.items();
    const auto opened = find_if(items.begin(), items.end(),
                                [&](const InventoryItem& item) { return item.id == ui_.partId; });
    const auto index = static_cast<size_t>(opened - items.begin());
    const auto listed = [&](const vector<size_t>& parts) {
      return find(parts.begin(), parts.end(), index) != parts.end();
    };
    if (opened != items.end() && !listed(found.parts) && !listed(found.closeTo))
      found.parts.insert(found.parts.begin(), index);
  }
  return ui_.found;
}

namespace {

// "22 ohm" is one value and not two words.
string valuesTogether(const string& query) {
  string joined;
  string number;
  for (const auto& word : tokenizeQuery(query)) {
    const bool isNumber = word.find_first_not_of("0123456789.") == string::npos;
    const bool together = !number.empty() && look::typedValue(number + word).has_value();
    joined += (joined.empty() || together ? "" : " ") + word;
    number = isNumber ? word : string();
  }
  return joined;
}

}  // namespace

PageState::Found App::findParts(const string& typed) const {
  const auto query = typed.find('"') == string::npos ? valuesTogether(typed) : typed;
  PageState::Found found;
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
  const bool byValue = any_of(matches.begin(), matches.end(),
                              [](const InventorySearchMatch& match) { return match.hasPhysicalComparison; });
  const auto value = look::typedValue(query);
  const bool ofAPassivePart = value.has_value() && (value->type == PhysicalValueType::Capacitance ||
                                                    value->type == PhysicalValueType::Resistance ||
                                                    value->type == PhysicalValueType::Inductance);
  const bool valueOnly = byValue || ofAPassivePart;
  for (const auto& match : matches) {
    const auto& facts = found.facts[match.itemIndex];
    // A transistor with a leakage current of 100 nA is no answer to "100n", and "100 ppm" is none to "100p".
    const bool named = containsInsensitive(facts.number + " " + items[match.itemIndex].partName, query);
    if (match.hasPhysicalComparison ? match.band == PhysicalValueMatchBand::Exact : !valueOnly || named)
      found.parts.push_back(match.itemIndex);
  }
  sort(found.parts.begin(), found.parts.end(), [&](size_t lhs, size_t rhs) {
    if (!byValue) return bySize(lhs, rhs);
    if (items[lhs].quantity != items[rhs].quantity) return items[lhs].quantity > items[rhs].quantity;
    return items[lhs].id < items[rhs].id;
  });

  const auto wanted = look::typedValue(query, found.parts.empty() ? PhysicalValueType::Unknown
                                                                  : found.facts[found.parts.front()].kind);
  if (!wanted.has_value()) return found;
  found.value = look::typedValueText(query, *wanted);
  const auto distance = [&](size_t index) { return abs(log10(found.facts[index].size / wanted->value)); };
  vector<size_t> closest;
  for (size_t index = 0; index < items.size(); ++index) {
    const auto& facts = found.facts[index];
    if (!facts.measured || facts.kind != wanted->type || facts.size <= 0.0 || distance(index) > kCloseDecades) continue;
    if (find(found.parts.begin(), found.parts.end(), index) == found.parts.end()) closest.push_back(index);
  }
  sort(closest.begin(), closest.end(), [&](size_t lhs, size_t rhs) {
    if (distance(lhs) != distance(rhs)) return distance(lhs) < distance(rhs);
    if (items[lhs].quantity != items[rhs].quantity) return items[lhs].quantity > items[rhs].quantity;
    return items[lhs].id < items[rhs].id;
  });
  if (closest.size() > kCloseParts) closest.resize(kCloseParts);
  found.closeTo = move(closest);
  return found;
}

vector<size_t> App::partOrder() const {
  const auto& found = searchResult();
  auto order = found.parts;
  order.insert(order.end(), found.closeTo.begin(), found.closeTo.end());
  return order;
}

const InventoryItem* App::chosenPart() const {
  if (page_ == Page::Racks) return selectedRackItem();
  const auto order = partOrder();
  if (order.empty()) return nullptr;
  for (const auto index : order) {
    if (store_.items()[index].id == ui_.partId) return &store_.items()[index];
  }
  // Nothing was found, only parts that are close to it, so none of them is the answer yet.
  if (searchResult().parts.empty()) return nullptr;
  return &store_.items()[order.front()];
}

look::PartRow App::rowOf(size_t itemIndex) const {
  const auto& item = store_.items()[itemIndex];
  look::PartRow row;
  row.facts = searchResult().facts[itemIndex];
  row.place = look::placeText(item, store_.racks());
  row.placed = look::hasPlace(item, store_.racks());
  row.count = item.quantity;
  row.countInk = countInk(item, settings_.lowStockThreshold);
  return row;
}

look::PartFacts App::factsOf(const string& itemId, const string& nameThen) const {
  const auto& items = store_.items();
  const auto& facts = searchResult().facts;
  for (size_t index = 0; index < items.size(); ++index) {
    if (items[index].id == itemId) return facts[index];
  }
  look::PartFacts gone;
  gone.value = nameThen;
  return gone;
}

string App::projectsUsing(const InventoryItem& item) const {
  string names;
  size_t more = 0;
  for (const auto& project : bomProjects_) {
    if (projectFacts(project).itemIds.count(item.id) == 0) continue;
    if (names.empty()) names = project.name;
    else ++more;
  }
  return more == 0 ? names : look::fit(names, 24) + ", " + to_string(more) + " more";
}

void App::selectPart(const string& itemId, bool opened) {
  const auto order = partOrder();
  const bool listed = any_of(order.begin(), order.end(),
                             [&](size_t index) { return store_.items()[index].id == itemId; });
  if (!listed) ui_.query.clear();
  if (!ui_.open || !opened) ui_.tab = 0;
  ui_.partId = itemId;
  ui_.open = opened;
  ui_.mode = PageState::Mode::Browse;
  dirty_ = true;
}

int App::openPartRows(bool small) const { return small ? 13 : 17; }

void App::drawOpenPart(look::PageCanvas& page, int y, const InventoryItem& item) const {
  auto& canvas = page.canvas;
  const bool deleting = ui_.mode == PageState::Mode::Deleting;
  const auto facts = factsOf(item.id, item.partName);
  const int details = page.text + 11;
  const int first = page.small ? y : y + 1;
  page.opened(y, openPartRows(page.small), deleting ? Ink::Warn : Ink::Accent);

  look::partHead(page, first, facts);
  page.pieces(first, item.quantity, countInk(item, settings_.lowStockThreshold));
  canvas.put(details, first + 1, look::fit(makerAndNumber(facts), 56), Ink::Muted);
  if (item.onTheWay > 0) {
    const int at = canvas.put(details, first + 2, to_string(item.onTheWay) + " on the way", Ink::Second) + 2;
    // Beside the number, because the row of buttons below has no room left in a small window.
    if (ui_.mode == PageState::Mode::Browse) page.buttons(at, first + 2, {{"Receive", "r"}});
  }

  const int tabRow = first + 3;
  drawPartTabs(page, tabRow);
  const int body = page.small ? tabRow + 2 : tabRow + 3;
  switch (ui_.tab) {
    case 0: drawPartSpecs(page, body, first + (page.small ? 10 : 11), item); break;
    case 1: drawPartOffers(page, body, item, facts.number); break;
    case 2: drawPartHistory(page, body, item); break;
    default: drawPartNotes(page, body, item); break;
  }
  drawPartPlace(page, first + 1, item);

  const int buttonRow = page.small ? y + 12 : y + 15;
  if (deleting) {
    // A small window has the rack picture beside the buttons, so the question starts further left.
    const int at = canvas.put(page.small ? page.text : details, buttonRow,
                              item.quantity == 0
                                  ? string("Delete this part?")
                                  : "Delete it and its " + voiceCount(item.quantity, "piece", "pieces") + "?",
                              Ink::Text, true) +
                   2;
    page.buttons(at, buttonRow, {{"Delete", "Enter", look::ButtonKind::Main}, {"Keep it", "Esc"}});
  } else if (ui_.mode == PageState::Mode::Amount) {
    drawAmount(page, details, buttonRow, false);
  } else if (ui_.mode == PageState::Mode::Receiving) {
    const int at = canvas.put(page.small ? page.text : details, buttonRow,
                              "Did all " + to_string(item.onTheWay) + " arrive?", Ink::Text, true) +
                   2;
    page.buttons(at, buttonRow, {{"Yes", "y", look::ButtonKind::Main}, {"Not yet", "x"}, {"Not coming", "Del"}});
  } else {
    page.buttons(
        details, buttonRow,
        {{"Take", "t", look::ButtonKind::Main}, {"Set count", "a"}, {"Move", "m"}, {"Print", "p"}, {"Edit", "e"}});
  }
}

void App::drawPartTabs(look::PageCanvas& page, int y) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  int x = page.text + 11;
  for (int tab = 0; tab < static_cast<int>(size(kTabs)); ++tab) {
    const string name = kTabs[tab];
    const string id = "tab." + name;
    const bool here = tab == ui_.tab;
    const int from = x;
    x = canvas.put(x, y, name, here || canvas.hovered(id) ? Ink::Text : Ink::Muted, here);
    if (here) {
      for (int column = from; column < x; ++column) canvas.put(column, y + 1, "\xE2\x94\x81", Ink::Accent);
    }
    canvas.click(from, y, x - from, 1, id, [self, tab] {
      self->ui_.tab = tab;
      self->dirty_ = true;
    });
    x += 3;
  }
}

// The links stand in linksAt, or lower when the specs need the row.
void App::drawPartSpecs(look::PageCanvas& page, int y, int linksAt, const InventoryItem& item) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const int details = page.text + 11;
  const int values = page.text + 24;
  auto specs = look::partSpecs(item);
  const auto usedIn = projectsUsing(item);
  const size_t room = (page.small ? 4 : 5) - (usedIn.empty() ? 0 : 1);
  if (specs.size() > room) specs.resize(room);
  if (!usedIn.empty()) specs.emplace_back("Used in", usedIn);
  for (const auto& [label, value] : specs) {
    canvas.put(details, y, label, Ink::Muted);
    canvas.put(values, y, look::fit(value, 32));
    ++y;
  }
  if (specs.empty()) canvas.put(details, y++, "No specs saved for this part.", Ink::Muted);

  const int linkRow = max(y + (page.small ? 0 : 1), linksAt);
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
}

void App::drawPartOffers(look::PageCanvas& page, int y, const InventoryItem& item, const string& partNumber) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const int details = page.text + 11;
  const int values = page.text + 24;
  const auto& offers = itemOffers(item);
  if (offers.empty()) {
    const auto wayToPrices = [&](const string& id, const string& words, const string& store, const string& url) {
      const int at = canvas.put(details, y, words, Ink::Muted);
      const int end = canvas.put(at, y, store + kOutside, canvas.hovered(id) ? Ink::Link : Ink::Text);
      canvas.click(details, y, end - details, 1, id, [self, url] { self->openCurrentUrl(url, "shop"); });
    };
    const auto store = vendorDisplayName(item.vendorMetadata.provider);
    // Mouser's prices may not be saved, so after a restart there is only the way to them.
    if (!store.empty() && !item.productUrl.empty())
      wayToPrices("offer.page", "No prices yet. See them at ", store, item.productUrl);
    else if (!partNumber.empty())
      wayToPrices("offer.search", "No prices yet. Look for it at ", "DigiKey", digiKeySearchUrl(partNumber));
    else canvas.put(details, y, "No shop prices for this part yet.", Ink::Muted);
    return;
  }
  constexpr int kOffers = 5;
  int drawn = 0;
  set<string> shown;
  for (const auto& offer : offers) {
    if (drawn >= kOffers) break;
    const auto store = vendorDisplayName(offer.provider);
    const auto price = offer.breaks.empty() ? string()
                                            : formatPriceMicros(offer.breaks.front().unitMicros) + " " + offer.currency;
    const auto smallest = max(offer.minimumOrder, offer.breaks.empty() ? uint64_t{1} : offer.breaks.front().quantity);
    // The same part on a cut tape and on a small reel costs the same.
    if (!shown.insert(store + price + to_string(smallest)).second) continue;
    const int row = y + drawn;
    const string id = "offer." + to_string(drawn);
    canvas.put(details, row, store, canvas.hovered(id) ? Ink::Link : Ink::Text, true);
    canvas.put(values, row, look::fit(price, 12));
    canvas.put(values + 13, row, look::fit("from " + to_string(smallest), 11), Ink::Muted);
    const bool gone = !offer.orderable || (offer.stock.has_value() && *offer.stock == 0);
    canvas.put(values + 25, row,
               gone                      ? "sold out"
               : offer.stock.has_value() ? "in stock"
                                         : "",
               gone ? Ink::Warn : Ink::Muted);
    if (!offer.productUrl.empty()) {
      canvas.click(details, row, 46, 1, id, [self, url = offer.productUrl] { self->openCurrentUrl(url, "shop"); });
    }
    ++drawn;
  }
}

void App::drawPartHistory(look::PageCanvas& page, int y, const InventoryItem& item) const {
  auto& canvas = page.canvas;
  const int details = page.text + 11;
  const int end = y + (page.small ? 5 : 6);
  int row = y;
  for (const auto& movement : inventoryMovements_) {
    if (movement.itemId != item.id) continue;
    if (row >= end) break;
    canvas.put(details, row, shortTimestampString(movement.occurredAt), Ink::Muted);
    const auto change = to_string(movement.quantityBefore) + " to " + to_string(movement.quantityAfter);
    canvas.put(details + 19, row, look::fit(change, 14));
    canvas.put(details + 34, row, look::fit(movementWords(movement), 13), Ink::Muted);
    ++row;
  }
  if (row == y) canvas.put(details, row, "Nothing has happened to this part yet.", Ink::Muted);
}

void App::drawPartNotes(look::PageCanvas& page, int y, const InventoryItem& item) const {
  const int details = page.text + 11;
  const auto lines = wrapped(item.notes, 46, page.small ? 5 : 6);
  if (lines.empty()) page.canvas.put(details, y, "No notes. Press e to write one.", Ink::Muted);
  for (const auto& line : lines) page.canvas.put(details, y++, line);
}

optional<look::StoreFace> App::rackOf(const InventoryItem& item) const {
  const auto& racks = store_.racks();
  const auto rack = find_if(racks.begin(), racks.end(),
                            [&](const InventatoryRack& candidate) { return candidate.id == item.rackId; });
  if (rack == racks.end() || !isValidRackSlot(item.rackSlot)) return nullopt;
  look::StoreFace face;
  face.name = rackTitle(*rack);
  face.across = storageGridRows(*rack);
  face.down = storageGridColumns(*rack);
  for (const auto& other : store_.items()) {
    for (const auto& held : heldSlots(other)) {
      if (held.rackId != rack->id) continue;
      const auto slot = look::slotAt(held.slot);
      if (!slot) continue;
      face.slots[*slot] = {};
      if (other.id == item.id) face.lit.insert(*slot);
    }
  }
  return face;
}

// The picture of the rack with the slot of this part, beside its details.
void App::drawPartPlace(look::PageCanvas& page, int y, const InventoryItem& item) const {
  auto* self = const_cast<App*>(this);
  if (const auto rack = rackOf(item)) {
    look::placePicture(page, y, *rack, look::slotAt(item.rackSlot).value_or(look::SlotAt{}));
    page.canvas.click(page.text + 60, y, 27, page.small ? 12 : 13, "place", [self, id = item.id] {
      const auto* part = self->store_.findById(id);
      if (part == nullptr) return;
      self->goToPage(1);
      self->showPlace(*part);
    });
  } else if (look::hasPlace(item, store_.racks())) {
    look::StoreFace face;
    face.name = look::placeText(item, store_.racks());
    look::placePicture(page, y, face, {});
  } else {
    page.canvas.put(page.text + 67, y, "No location", Ink::Dim);
  }
}

vector<look::KeyHint> App::partsKeys(const InventoryItem* chosen) const {
  using Mode = PageState::Mode;
  const auto& found = searchResult();
  const bool searched = !trim(ui_.query).empty();
  if (ui_.mode == Mode::Deleting) return {{"Enter", "delete it"}, {"Esc", "keep it"}};
  if (ui_.mode == Mode::Receiving) return {{"y", "add them"}, {"x", "not yet"}, {"Del", "not coming"}};
  if (ui_.mode == Mode::Amount) {
    return {{"Up/Down", "more or less"},
            {"Enter", ui_.amountKind == PageState::Amount::Take ? "take" : "set"},
            {"Esc", "cancel"}};
  }
  if (searched && chosen == nullptr) {
    if (found.closeTo.empty()) return {{"Enter", "add it"}, {"Esc", "clear"}};
    return {{"Enter", "add it"}, {"Up/Down", "choose"}, {"Esc", "clear"}};
  }
  if (ui_.mode == Mode::Typing)
    return {{"Enter", searched ? "open it" : "done"}, {"Up/Down", "choose"}, {"Esc", "clear"}};
  if (ui_.open && chosen != nullptr) {
    const bool undoable = !ui_.resultCommit.empty() && time(nullptr) <= ui_.resultUntil;
    return {undoable ? look::KeyHint{"u", "undo"} : look::KeyHint{"t", "take"},
            {"Esc", ui_.cameFromRacks ? "back to the rack" : "close"},
            {"Up/Down", "next part"},
            {"/", "search"},
            {"Space", "all actions"}};
  }
  return {{"/", "search"}, {"Up/Down", "choose"}, {"Enter", "open"},
          {"t", "take"},   {"n", "add parts"},    {"Space", "all actions"}};
}

// `headingAbove` is how many rows of a heading have to stay in view with the part.
void App::addPartRow(look::PageCanvas& page, look::Flow& flow, size_t index, const PartRowKind& kind,
                     int headingAbove) const {
  auto* self = const_cast<App*>(this);
  const auto& item = store_.items()[index];
  if (kind.open) {
    flow.cursorInNext(-headingAbove, openPartRows(page.small));
    flow.add(openPartRows(page.small), [this, &page, &item](int y) { drawOpenPart(page, y, item); });
    return;
  }
  const int rows = kind.roomy ? 2 : 1;
  if (kind.chosen) flow.cursorInNext(-headingAbove, rows - 1);
  flow.add(rows, [this, self, &page, &item, index, kind, rows](int y) {
    const auto row = rowOf(index);
    const string id = "part." + item.id;
    if (kind.chosen || page.canvas.hovered(id)) page.canvas.fill(page.left, y, look::kColumnWidth, rows, Ink::Panel);
    look::partRow(page, y, row,
                  kind.chosen  ? look::RowLook::Chosen
                  : kind.faint ? look::RowLook::Faint
                               : look::RowLook::Plain,
                  kind.repeated);
    if (kind.roomy) {
      if (kind.chosen) page.canvas.fill(page.left, y + 1, 1, 1, Ink::Accent);
      page.canvas.put(page.text + 11, y + 1, look::fit(makerAndNumber(row.facts), 56), Ink::Muted);
    }
    page.canvas.click(page.left, y, look::kColumnWidth, rows, id,
                      [self, itemId = item.id] { self->selectPart(itemId, true); });
  });
}

App::PartRowKind App::partRowKind(size_t index, const InventoryItem* chosen) const {
  PartRowKind kind;
  kind.chosen = chosen != nullptr && store_.items()[index].id == chosen->id;
  kind.open = kind.chosen && ui_.open && ui_.mode != PageState::Mode::Typing;
  return kind;
}

// Every part, in groups such as Resistors.
void App::addAllParts(look::PageCanvas& page, look::Flow& flow, const InventoryItem* chosen) const {
  const auto& found = searchResult();
  string group;
  string valueAbove;
  for (size_t position = 0; position < found.parts.size(); ++position) {
    const auto index = found.parts[position];
    const auto& facts = found.facts[index];
    const bool first = facts.group != group;
    auto kind = partRowKind(index, chosen);
    if (first) {
      group = facts.group;
      valueAbove.clear();
      if (position > 0) flow.gap(1);
      const auto count = count_if(found.parts.begin(), found.parts.end(),
                                  [&](size_t other) { return found.facts[other].group == group; });
      flow.addHeading(page.small ? 0 : 1, [&page, group, count](int y) {
        page.heading(y, group, voiceCount(static_cast<int>(count), "part", "parts"));
      });
    } else if (kind.open) {
      flow.gap(1);
    }
    kind.repeated = facts.value == valueAbove;
    addPartRow(page, flow, index, kind, !first ? 0 : page.small ? 1 : 2);
    if (kind.open) flow.gap(1);
    valueAbove = kind.open ? string() : facts.value;
  }
}

// What the search found, and below it the parts with a value close to that.
void App::addFoundParts(look::PageCanvas& page, look::Flow& flow, const InventoryItem* chosen) const {
  const auto& found = searchResult();
  const bool roomy = !page.small && found.parts.size() <= kRoomyResults;
  if (found.parts.empty()) {
    flow.gap(page.small ? 0 : 1);
    flow.add(3, [&page, words = trim(ui_.query), value = found.value, chosen](int y) {
      page.canvas.put(page.text, y,
                      look::fit(value.empty() ? "Nothing here is called " + words + "." : "You have no " + value + ".",
                                80),
                      Ink::Text, true);
      if (chosen == nullptr) page.buttons(page.text, y + 2, {{"Add it", "Enter", look::ButtonKind::Main}});
    });
    flow.gap(1);
  } else if (!page.small && !partRowKind(found.parts.front(), chosen).open) {
    flow.gap(1);
  }
  for (const auto index : found.parts) {
    auto kind = partRowKind(index, chosen);
    kind.roomy = roomy;
    addPartRow(page, flow, index, kind, 1);
    if (kind.open) flow.gap(page.small ? 1 : 2);
    else if (roomy) flow.gap(1);
  }
  if (found.closeTo.empty()) return;
  flow.gap(1);
  flow.addHeading(page.small ? 0 : 1, [&page](int y) { page.canvas.put(page.text, y, "Close to it", Ink::Muted); });
  for (const auto index : found.closeTo) {
    auto kind = partRowKind(index, chosen);
    kind.faint = true;
    addPartRow(page, flow, index, kind, 0);
    if (kind.open) flow.gap(1);
  }
}

void App::drawParts(look::PageCanvas& page, look::FrameText& about) const {
  about.text = ui_.query;
  about.hint = "Search a value, a part number or a slot";
  about.typing = ui_.mode == PageState::Mode::Typing;
  about.note = voiceCount(static_cast<int>(searchResult().parts.size()), "part", "parts");
  const auto* chosen = chosenPart();
  about.keys = partsKeys(chosen);

  look::Flow flow;
  if (trim(ui_.query).empty()) addAllParts(page, flow, chosen);
  else addFoundParts(page, flow, chosen);
  flow.draw(page, page.top, page.bottom, ui_.partScroll);
}

void App::handlePartsKey(const KeyEvent& key) {
  // An empty inventory shows the ways to add a part.
  if (store_.items().empty() && (key.type == KeyType::Up || key.type == KeyType::Down || key.type == KeyType::Enter)) {
    handleAddKey(key);
    return;
  }
  const auto* part = chosenPart();
  switch (key.type) {
    case KeyType::Up: moveCursor(-1); return;
    case KeyType::Down: moveCursor(1); return;
    case KeyType::PageUp: moveCursor(-10); return;
    case KeyType::PageDown: moveCursor(10); return;
    case KeyType::Home: moveCursor(-numeric_limits<int>::max() / 2); return;
    case KeyType::End: moveCursor(numeric_limits<int>::max() / 2); return;
    case KeyType::Enter:
      if (part == nullptr) beginAdd();
      else if (ui_.open) beginAmount(PageState::Amount::Take);
      else selectPart(part->id, true);
      return;
    case KeyType::Escape:
      if (ui_.open) {
        ui_.open = false;
        if (ui_.cameFromRacks) {
          goToPage(1);
          if (const auto* shown = store_.findById(ui_.partId)) showPlace(*shown);
        }
      } else {
        ui_.query.clear();
      }
      return;
    case KeyType::Left:
    case KeyType::Right:
    case KeyType::Tab:
      if (ui_.open) ui_.tab = (ui_.tab + (key.type == KeyType::Left ? 3 : 1)) % 4;
      return;
    default: break;
  }
  if (key.type == KeyType::Character && (key.ch == 'n' || key.ch == 'N')) {
    beginAdd();
    return;
  }
  handlePartKey(key);
}

bool App::handlePartKey(const KeyEvent& key) {
  const auto* item = chosenPart();
  if (item == nullptr) return false;
  const auto itemId = item->id;
  if (key.type == KeyType::Delete) {
    if (page_ != Page::Stock) changePage(Page::Stock);
    selectPart(itemId, true);
    askDelete(itemId);
    return true;
  }
  if (key.type != KeyType::Character) return false;
  switch (key.ch) {
    case 't':
    case 'T': beginAmount(PageState::Amount::Take); return true;
    case 'a':
    case 'A': beginAmount(PageState::Amount::Count); return true;
    case 'm':
    case 'M': beginMove(page_ == Page::Stock); return true;
    case 'r':
      if (item->onTheWay == 0) return false;
      if (page_ != Page::Stock) changePage(Page::Stock);
      selectPart(itemId, true);
      ui_.mode = PageState::Mode::Receiving;
      ui_.amountFor = itemId;
      return true;
    case 'p':
    case 'P': printAllLabels(*item, true); return true;
    case 'e':
    case 'E': {
      const bool fromRacks = page_ == Page::Racks;
      beginEditPart(*item);
      workingCopy_.fromRacks = fromRacks;
      return true;
    }
    default: return false;
  }
}

void App::beginAmount(PageState::Amount kind) {
  const auto* item = chosenPart();
  if (item == nullptr) return;
  if (kind == PageState::Amount::Take && item->quantity <= 0) {
    setMessage("There are none left to take. Press a if you found some", 5, UiMessageSeverity::Warning);
    return;
  }
  const int count = item->quantity;
  if (page_ == Page::Stock) selectPart(string(item->id), true);
  ui_.mode = PageState::Mode::Amount;
  ui_.amountKind = kind;
  ui_.amountText = kind == PageState::Amount::Take ? "1" : to_string(count);
  ui_.amountUntouched = true;
  ui_.amountFrom = count;
  ui_.amountFor = item->id;
  message_.clear();
}

namespace {

// "+20" and "-10" in the count box change the count, a plain number replaces it.
bool isChange(const string& typed) { return !typed.empty() && (typed.front() == '+' || typed.front() == '-'); }

}  // namespace

int App::amountResult(bool& valid) const {
  const auto* item = chosenPart();
  valid = false;
  if (item == nullptr || ui_.amountText.empty()) return 0;
  const long long typed = atoll(ui_.amountText.c_str());
  // A plain number is a count of what was there. What a scan has added or taken since then is not in it.
  const long long result = ui_.amountKind == PageState::Amount::Take ? item->quantity - typed
                           : isChange(ui_.amountText)                ? item->quantity + typed
                                                                     : typed + item->quantity - ui_.amountFrom;
  const bool digits = ui_.amountText.find_first_of("0123456789") != string::npos;
  valid = digits && result >= 0 && result <= numeric_limits<int>::max() &&
          (ui_.amountKind == PageState::Amount::Count || typed > 0);
  return valid ? static_cast<int>(result) : 0;
}

void App::drawAmount(look::PageCanvas& page, int x, int y, bool buttonRight) const {
  const auto* item = chosenPart();
  if (item == nullptr) return;
  auto& canvas = page.canvas;
  const bool take = ui_.amountKind == PageState::Amount::Take;
  bool valid = false;
  const int result = amountResult(valid);
  int at = canvas.put(x, y, take ? "Take" : "Count", Ink::Text, true) + 1;
  page.field(at, y, 9, ui_.amountText, true);
  at += 11;
  if (!valid) {
    const long long typed = atoll(ui_.amountText.c_str());
    const bool tooMany = take ? typed > item->quantity : -typed > item->quantity;
    canvas.put(at, y, tooMany ? "There are only " + to_string(item->quantity) : string("Type how many"), Ink::Warn);
    return;
  }
  // With nothing to set there is no button, which also leaves the room for the hint.
  if (result == item->quantity) {
    canvas.put(at, y, ui_.amountUntouched ? "Type +5 to add or -5 to take out" : "same as before", Ink::Muted);
    return;
  }
  at = canvas.put(at, y, to_string(item->quantity) + " to ", Ink::Muted);
  at = canvas.put(at, y, to_string(result), Ink::Accent, true);
  const vector<look::Button> done{
      {take ? "Take " + ui_.amountText : "Set to " + to_string(result), "Enter", look::ButtonKind::Main}};
  if (buttonRight) page.buttonsRight(y, done);
  else page.buttons(at + 3, y, done);
}

void App::handleAmountKey(const KeyEvent& key) {
  const auto* item = chosenPart();
  if (item == nullptr || key.type == KeyType::Escape) {
    ui_.mode = PageState::Mode::Browse;
    return;
  }
  if (item->id != ui_.amountFor) {
    ui_.mode = PageState::Mode::Browse;
    setMessage("That part isn't here any more, so nothing was changed", 5, UiMessageSeverity::Warning);
    return;
  }
  auto& typed = ui_.amountText;
  const bool take = ui_.amountKind == PageState::Amount::Take;
  if (key.type == KeyType::Up || key.type == KeyType::Down) {
    const long long next = atoll(typed.c_str()) + (key.type == KeyType::Up ? 1 : -1);
    if (isChange(typed)) {
      typed = (next < 0 ? "" : "+") + to_string(next);
    } else {
      const long long most = take ? item->quantity : numeric_limits<int>::max();
      typed = to_string(clamp<long long>(next, take ? 1 : 0, most));
    }
    ui_.amountUntouched = false;
  } else if (!take && key.type == KeyType::Character && (key.ch == '+' || key.ch == '-')) {
    // A sign starts the number over, or swaps the sign that is there.
    if (ui_.amountUntouched || !isChange(typed)) typed = string(1, key.ch);
    else typed.front() = key.ch;
    ui_.amountUntouched = false;
  } else if (key.type == KeyType::Backspace) {
    eraseLastCharacter(typed);
    ui_.amountUntouched = false;
  } else if (key.type == KeyType::Character && key.ch >= '0' && key.ch <= '9') {
    if (ui_.amountUntouched) typed.clear();
    ui_.amountUntouched = false;
    if (typed == "0") typed.clear();
    if (typed.size() < (isChange(typed) ? 8u : 7u)) typed += key.ch;
  } else if (key.type == KeyType::Enter) {
    bool valid = false;
    const int result = amountResult(valid);
    if (!valid) return;
    ui_.mode = PageState::Mode::Browse;
    const auto name = look::partFacts(*item).name();
    if (ui_.amountKind == PageState::Amount::Count) replaceCount(item->id, result);
    if (result == item->quantity) return;
    if (ui_.amountKind == PageState::Amount::Take) {
      const auto words = "Took " + to_string(item->quantity - result) + " of " + name;
      saveCountOf(item->id, result, words + ", " + to_string(result) + " left", words);
    } else {
      const auto from = to_string(item->quantity);
      saveCountOf(item->id, result, name + ": " + from + " to " + to_string(result),
                  "Set " + name + " from " + from + " to " + to_string(result));
    }
  }
}

// The backordered pieces of one part: they have come, they are still to come, or they never will.
void App::handleReceiveKey(const KeyEvent& key) {
  const char ch = key.type == KeyType::Character ? static_cast<char>(asciiToLower(static_cast<unsigned char>(key.ch)))
                                                 : '\0';
  const bool gone = key.type == KeyType::Delete;
  if (ch != 'y' && ch != 'x' && !gone && key.type != KeyType::Escape) return;
  ui_.mode = PageState::Mode::Browse;
  dirty_ = true;
  if (ch != 'y' && !gone) return;
  auto* item = store_.findById(ui_.amountFor);
  if (item == nullptr || item->onTheWay == 0) {
    setMessage("Nothing is on the way for this part any more", 5, UiMessageSeverity::Warning);
    return;
  }
  const auto name = look::partFacts(*item).name();
  const auto pieces = to_string(item->onTheWay);
  const bool hadNone = item->quantity <= 0;
  const int arrived = gone ? 0 : item->onTheWay;
  item->onTheWay = 0;
  const auto count = static_cast<int>(
      min<long long>(static_cast<long long>(item->quantity) + arrived, numeric_limits<int>::max()));
  const auto itemId = item->id;
  const bool saved = saveCountOf(itemId, count,
                                 gone ? name + " isn't on the way any more"
                                      : "Added " + pieces + " of " + name + ", you have " + to_string(count) + " now",
                                 gone ? pieces + " of " + name + " aren't coming"
                                      : "Received " + pieces + " of " + name);
  // With none before, the part has no label yet.
  if (saved && !gone && hadNone && settings_.autoPrintScannedLabels && printerService_.hasConfiguredPrinter())
    waitingLabels_.push_back({itemId});
}

bool App::saveCountOf(const string& itemId, int count, const string& said, const string& forHistory) {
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
  if (saved) sayDone(said);
  dirty_ = true;
  return saved;
}

}  // namespace inventatory
