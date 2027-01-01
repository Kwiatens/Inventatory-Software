// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// An order file: what is in it before it is added, and where everything goes afterwards.

#include "App.h"

#include "core/text/Voice.h"
#include "import/csv/CsvFormat.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <limits>
#include <functional>

namespace inventatory {

using namespace std;
using look::Ink;

namespace {

int piecesOf(const vector<CsvImportCandidate>& rows) {
  long long sum = 0;
  for (const auto& row : rows) sum += row.item.quantity;
  return static_cast<int>(min<long long>(sum, 2147483647));
}

// To check, then the parts that are there already, then the new ones.
int groupOf(const CsvImportCandidate& row) {
  return !row.warnings.empty() || row.backordered > 0 ? 0 : row.hasConflict ? 1 : 2;
}

const char* fieldWords(StockCsvField field) {
  switch (field) {
    case StockCsvField::PartName: return "Name";
    case StockCsvField::Quantity: return "Count";
    case StockCsvField::Manufacturer: return "Maker";
    case StockCsvField::ManufacturerPart: return "Part number";
    case StockCsvField::Sku: return "SKU";
    case StockCsvField::Category: return "Type";
    case StockCsvField::Value: return "Value";
    case StockCsvField::Package: return "Package";
    case StockCsvField::Location: return "Location";
    case StockCsvField::DigiKeyPart: return "DigiKey number";
    case StockCsvField::TmePart: return "TME number";
    case StockCsvField::MouserPart: return "Mouser number";
    case StockCsvField::Tags: return "Tags";
    case StockCsvField::Parameters: return "Specs";
    case StockCsvField::Notes: return "Notes";
    case StockCsvField::DatasheetUrl: return "Datasheet";
    case StockCsvField::ProductUrl: return "Shop page";
    case StockCsvField::ReorderAt: return "Low stock warning";
    case StockCsvField::InventatoryId: return "Inventatory ID";
    case StockCsvField::OnTheWay: return "On the way";
    case StockCsvField::Skip: break;
  }
  return "Left out";
}

}  // namespace

// The place that every row would get if all of them were added now.
const vector<string>& App::placesForArrivals() const {
  string stamp;
  for (const auto& row : import_.candidates) {
    stamp += row.item.id + '\x1f' + row.item.category + '\x1f' + to_string(row.item.parameters.size()) + '\x1f' +
             row.item.rackId + row.item.rackSlot + row.item.location + (row.hasConflict ? "+" : "-") + '\x1e';
  }
  if (stamp == ui_.arrivalsFor && ui_.arrivalPlaces.size() == import_.candidates.size()) return ui_.arrivalPlaces;
  ui_.arrivalsFor = stamp;
  ui_.arrivalPlaces.clear();
  ui_.arrivalRacks.clear();
  auto store = import_.stagedStore;
  for (const auto& row : import_.candidates) {
    bool merged = false;
    const auto id = putImportRow(store, row, merged);
    const auto* item = store.findById(id);
    ui_.arrivalPlaces.push_back(item == nullptr ? string() : look::placeText(*item, store.racks()));
  }
  for (const auto& rack : store.racks()) {
    const auto& known = store_.racks();
    if (none_of(known.begin(), known.end(), [&](const InventatoryRack& each) { return each.id == rack.id; }))
      ui_.arrivalRacks.push_back(rackTitle(rack));
  }
  return ui_.arrivalPlaces;
}

void App::beginColumns(const string& text, const filesystem::path& path) {
  PageState::Columns columns;
  string error;
  if (!readStockCsvColumns(text, columns.found, error)) {
    setMessage("There are no parts in this file: " + error, 7, UiMessageSeverity::Warning);
    return;
  }
  columns.active = true;
  columns.text = text;
  columns.path = path;
  columns.fields = guessStockCsvMapping(columns.found.headers, columns.found.samples);
  ui_.columns = move(columns);
  ui_.mode = PageState::Mode::Browse;
  import_ = {};
  inputMode_ = InputMode::None;
  page_ = Page::Import;
  message_.clear();
  dirty_ = true;
}

void App::handleColumnsKey(const KeyEvent& key) {
  auto& columns = ui_.columns;
  if (key.type == KeyType::Escape) {
    columns = {};
    changePage(Page::Stock);
  } else if (key.type == KeyType::Up || key.type == KeyType::Down) {
    const auto last = columns.fields.size() - 1;
    if (key.type == KeyType::Down) columns.cursor = min(columns.cursor + 1, last);
    else if (columns.cursor > 0) --columns.cursor;
  } else if (key.type == KeyType::Left || key.type == KeyType::Right) {
    const auto& all = stockCsvFields();
    const auto count = static_cast<int>(all.size());
    const auto now = static_cast<int>(find(all.begin(), all.end(), columns.fields[columns.cursor]) - all.begin());
    // What another column has is passed over, or walking to "Count" would take "Name" away on the way.
    int next = now;
    do {
      next = (next + (key.type == KeyType::Right ? 1 : count - 1)) % count;
    } while (all[static_cast<size_t>(next)] != StockCsvField::Skip && next != now &&
             find(columns.fields.begin(), columns.fields.end(), all[static_cast<size_t>(next)]) !=
                 columns.fields.end());
    columns.fields[columns.cursor] = all[static_cast<size_t>(next)];
  } else if (key.type == KeyType::Enter) {
    if (!stockCsvMappingProblem(columns.fields).empty()) return;
    auto result = parseStockCsvText(columns.text, columns.fields, store_);
    if (!result.ok) {
      setMessage("These parts can't be added: " + result.error, 7, UiMessageSeverity::Warning);
      return;
    }
    const auto path = columns.path;
    columns = {};
    startImportReview(result, path);
  }
}

void App::drawColumns(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto& columns = ui_.columns;
  const bool ready = stockCsvMappingProblem(columns.fields).empty();
  about.text = columns.path.filename().u8string();
  about.note = voiceCount(static_cast<int>(columns.found.dataRows), "row", "rows");
  about.keys = {{"Up/Down", "choose"}, {"Left/Right", "change"}, {"Esc", "cancel"}};
  if (ready) about.keys.insert(about.keys.begin(), {"Enter", "see the parts"});

  const int footer = page.bottom;
  canvas.put(page.text, page.top, "Column in your file", Ink::Muted);
  canvas.put(page.text + 28, page.top, "First row", Ink::Muted);
  canvas.put(page.text + 64, page.top, "Goes to", Ink::Muted);
  const int top = page.top + (page.small ? 1 : 2);
  const int rows = footer - 1 - top;
  const int count = static_cast<int>(columns.fields.size());
  const int cursor = static_cast<int>(columns.cursor);
  const int from = clamp(cursor - rows + 2, 0, max(0, count - rows));
  for (int row = 0; row < rows && from + row < count; ++row) {
    const auto index = static_cast<size_t>(from + row);
    const int y = top + row;
    const bool chosen = from + row == cursor;
    const string id = "column." + to_string(index);
    const bool used = columns.fields[index] != StockCsvField::Skip;
    if (chosen || canvas.hovered(id)) canvas.fill(page.left, y, look::kColumnWidth, 1, Ink::Panel);
    if (chosen) canvas.fill(page.left, y, 1, 1, Ink::Accent);
    canvas.put(page.text, y, look::fit(columns.found.headers[index], 26), used ? Ink::Text : Ink::Muted, used);
    canvas.put(page.text + 28, y, look::fit(columns.found.samples[index], 34), used ? Ink::Second : Ink::Dim);
    if (chosen) canvas.fill(page.text + 63, y, 20, 1, Ink::Raised);
    canvas.put(page.text + 64, y, used ? fieldWords(columns.fields[index]) : "Left out", used ? Ink::Text : Ink::Dim,
               used);
    canvas.click(page.left, y, look::kColumnWidth, 1, id, [self, index] {
      // The second click on a column does what Right does.
      if (self->ui_.columns.cursor == index) self->handleColumnsKey({KeyType::Right, '\0', {}});
      self->ui_.columns.cursor = index;
      self->dirty_ = true;
    });
  }
  if (ready) {
    canvas.put(page.text, footer, "Nothing changes yet. You see all parts first.", Ink::Muted);
    page.buttonsRight(footer, {{"See the parts", "Enter", look::ButtonKind::Main}});
  } else {
    const bool counted = find(columns.fields.begin(), columns.fields.end(), StockCsvField::Quantity) !=
                         columns.fields.end();
    canvas.put(page.text, footer,
               counted ? "Which column has the name or the part number?" : "Which column says how many there are?",
               Ink::Warn);
  }
}

void App::sortImport() {
  stable_sort(import_.candidates.begin(), import_.candidates.end(),
              [](const CsvImportCandidate& lhs, const CsvImportCandidate& rhs) { return groupOf(lhs) < groupOf(rhs); });
  import_.selection = 0;
}

void App::addImport() {
  ui_.arrived.clear();
  ui_.arrivedCursor = 0;
  import_.selection = 0;
  // The last row saves all of them at once.
  while (import_.stageActive && !import_.commitPending && !import_.candidates.empty()) {
    const int pieces = import_.candidates.front().item.quantity;
    const auto before = import_.acceptedItemIds.size();
    acceptImportCandidate();
    if (import_.acceptedItemIds.size() > before) ui_.arrived.emplace_back(import_.acceptedItemIds.back(), pieces);
  }
}

void App::endImport() {
  const auto parts = static_cast<int>(ui_.arrived.size());
  const int waiting = import_.piecesOnTheWay;
  const auto commitId = import_.commitId;
  finishCsvImport();
  if (page_ != Page::Stock) return;
  ui_.arrived.clear();
  message_.clear();
  if (parts > 0) {
    sayDone("Added " + voiceCount(parts, "part", "parts") +
            (waiting > 0 ? ", " + to_string(waiting) + " pcs on the way" : string()));
    // A scan can have changed something since then.
    ui_.resultCommit = commitId;
  }
}

// The file says they are on backorder, and the bag can know better.
void App::countBackorder(bool in) {
  auto* row = currentImportCandidate();
  if (row == nullptr || row->backordered == 0 || in != (row->item.onTheWay > 0)) return;
  auto& item = row->item;
  if (in) {
    item.quantity = static_cast<int>(
        min<long long>(static_cast<long long>(item.quantity) + item.onTheWay, numeric_limits<int>::max()));
    item.onTheWay = 0;
  } else {
    item.onTheWay = row->backordered;
    item.quantity = max(0, item.quantity - row->backordered);
  }
  ++import_.changes;
}

void App::handleImportKey(const KeyEvent& key) {
  dirty_ = true;
  if (ui_.columns.active) {
    handleColumnsKey(key);
    return;
  }
  const char ch = key.type == KeyType::Character ? static_cast<char>(asciiToLower(static_cast<unsigned char>(key.ch)))
                                                 : '\0';
  if (import_.commitPending) {
    if (key.type == KeyType::Character && key.ch == 'R') finishImportReview();
    else if (key.type == KeyType::Escape) leaveCancelledImport();
    return;
  }
  if (import_.repeatPrompt) {
    const bool rest = import_.piecesNotImportedThen > 0;
    if (key.type == KeyType::Escape) answerRepeatedImport(RepeatedImport::None);
    else if (key.type == KeyType::Enter && rest) answerRepeatedImport(RepeatedImport::OnlyTheRest);
    else if (ch == 'a') answerRepeatedImport(RepeatedImport::All);
    if (page_ == Page::Import) sortImport();
    return;
  }
  if (import_.showArrivals) {
    if (key.type == KeyType::Up || key.type == KeyType::Down) {
      const auto last = ui_.arrived.empty() ? 0 : ui_.arrived.size() - 1;
      if (key.type == KeyType::Down) ui_.arrivedCursor = min(ui_.arrivedCursor + 1, last);
      else if (ui_.arrivedCursor > 0) --ui_.arrivedCursor;
    } else if (ch == 'p' && ui_.arrivedCursor < ui_.arrived.size()) {
      if (const auto* item = store_.findById(ui_.arrived[ui_.arrivedCursor].first)) printAllLabels(*item, false);
    } else if (ch == 'f' && !import_.newRackIds.empty()) {
      printNewRackLabels();
    } else if (key.type == KeyType::Escape || key.type == KeyType::Enter) {
      endImport();
    }
    return;
  }
  if (!import_.stageActive) {
    changePage(Page::Stock);
    return;
  }

  if (key.type == KeyType::Up || key.type == KeyType::Down) {
    moveImportSelection(key.type == KeyType::Down ? 1 : -1);
  } else if (import_.lookup != ImportReview::Lookup::Done && (key.type == KeyType::Enter || ch == 'e')) {
    // The answers still go into the rows, so they are not added or typed over yet.
    setMessage("Still getting the part details. Press s to skip the rest", 4);
  } else if (ch == 's' && import_.lookup != ImportReview::Lookup::Done) {
    takeImportLookup();
    stopImportLookup();
    finishImportLookup();
    message_.clear();
  } else if (key.type == KeyType::Character && key.ch == 'R' && !import_.notFound.empty() &&
             import_.lookup == ImportReview::Lookup::Done) {
    beginImportLookup();
  } else if (key.type == KeyType::Enter) {
    addImport();
  } else if (key.type == KeyType::Delete || key.type == KeyType::Backspace) {
    skipImportCandidate();
    message_.clear();
  } else if (key.type == KeyType::Escape) {
    requestImportDiscard();
  } else if (ch == 'e') {
    beginEditImportCandidate();
  } else if (ch == '+' || ch == '=' || ch == '-') {
    countBackorder(ch != '-');
  } else if (ch == 'g') {
    auto* row = currentImportCandidate();
    if (row == nullptr || row->existingItemId.empty()) return;
    row->hasConflict = !row->hasConflict;
    ++import_.changes;
  }
}

void App::drawArrivals(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto& arrived = ui_.arrived;
  about.text = "Added " + voiceCount(static_cast<int>(arrived.size()), "part", "parts");
  about.note = importFileName(import_.reference);
  about.keys = {{"Up/Down", "choose"}, {"p", "print its label"}, {"Enter", "done"}};

  const int footer = page.bottom - 1;
  page.heading(page.top, "Where they go");
  if (const auto racks = static_cast<int>(import_.newRackIds.size()); racks > 0)
    page.buttonsRight(page.top, {{racks == 1 ? "Print the new rack's label" : "Print the new racks' labels", "f"}});
  const int top = page.top + (page.small ? 1 : 2);
  const int rows = footer - 1 - top;
  const int count = static_cast<int>(arrived.size());
  const int cursor = static_cast<int>(ui_.arrivedCursor);
  const int from = clamp(cursor - rows + 2, 0, max(0, count - rows));
  for (int row = 0; row < rows && from + row < count; ++row) {
    const auto at = static_cast<size_t>(from + row);
    const auto* item = store_.findById(arrived[at].first);
    if (item == nullptr) continue;
    look::PartRow part;
    part.facts = factsOf(item->id, item->partName);
    part.place = look::placeText(*item, store_.racks());
    part.placed = look::hasPlace(*item, store_.racks());
    part.count = arrived[at].second;
    look::partRow(page, top + row, part, from + row == cursor ? look::RowLook::Chosen : look::RowLook::Plain, false);
    canvas.click(page.left, top + row, look::kColumnWidth, 1, "arrived." + to_string(at), [self, at] {
      self->ui_.arrivedCursor = at;
      self->dirty_ = true;
    });
  }

  const int waiting = import_.piecesOnTheWay;
  canvas.put(page.text, footer,
             waiting > 0 ? to_string(waiting) + " pcs are on backorder, so they aren't in your stock yet."
                         : string("They are in your stock now."),
             Ink::Muted);
  page.buttonsRight(footer, {{"Done", "Enter", look::ButtonKind::Main}});
}

void App::drawImport(look::PageCanvas& page, look::FrameText& about) const {
  about.searchable = false;
  if (ui_.columns.active) {
    drawColumns(page, about);
    return;
  }
  about.text = import_.sourcePath.filename().u8string();
  if (import_.commitPending) drawUnsavedImport(page, about);
  else if (import_.repeatPrompt) drawRepeatedImport(page, about);
  else if (import_.showArrivals) drawArrivals(page, about);
  else drawImportRows(page, about);
}

void App::drawUnsavedImport(look::PageCanvas& page, look::FrameText& about) const {
  auto& canvas = page.canvas;
  about.keys = {{"R", "try again"}, {"Esc", "drop it"}};
  page.opened(page.top, 6, Ink::Warn);
  canvas.put(page.text, page.top + 1, "The parts aren't saved yet.", Ink::Text, true);
  canvas.put(page.text, page.top + 2, "The disk didn't take them. They stay here until you close the app.",
             Ink::Second);
  page.buttons(page.text, page.top + 4, {{"Try again", "R", look::ButtonKind::Main}, {"Drop them", "Esc"}});
}

void App::drawRepeatedImport(look::PageCanvas& page, look::FrameText& about) const {
  auto& canvas = page.canvas;
  about.keys = {{"a", "add it again"}, {"Esc", "cancel"}};
  vector<look::Button> buttons = {{"Add it again", "a"}, {"Cancel", "Esc"}};
  string words = "If you add it again, all of its pieces are counted twice.";
  if (import_.piecesNotImportedThen > 0) {
    about.keys.insert(about.keys.begin(), {"Enter", "add only the rest"});
    buttons.insert(buttons.begin(), {"Add only the rest", "Enter", look::ButtonKind::Main});
    words = voiceCount(import_.piecesNotImportedThen, "piece was", "pieces were") + " missing then.";
  }
  page.opened(page.top, 7, Ink::Warn);
  canvas.put(page.text, page.top + 1, "You have added this order before.", Ink::Text, true);
  canvas.put(page.text, page.top + 2, look::fit(import_.earlierImport, 86), Ink::Second);
  canvas.put(page.text, page.top + 3, words, Ink::Second);
  page.buttons(page.text, page.top + 5, buttons);
}

void App::drawImportRows(look::PageCanvas& page, look::FrameText& about) const {
  const auto& rows = import_.candidates;
  const auto& places = placesForArrivals();
  const auto cursor = rows.empty() ? 0 : min(import_.selection, rows.size() - 1);
  about.note = voiceCount(static_cast<int>(rows.size()), "part", "parts") + ", " +
               voiceCount(piecesOf(rows), "piece", "pieces");
  about.keys = {{"Enter", "add all"}, {"Up/Down", "choose"}, {"e", "edit"}, {"Del", "leave out"}, {"Esc", "cancel"}};
  if (cursor < rows.size() && !rows[cursor].existingItemId.empty()) {
    about.keys.insert(about.keys.begin() + 2, {"g", rows[cursor].hasConflict ? "keep apart" : "put together"});
  }

  if (cursor < rows.size() && rows[cursor].backordered > 0) {
    about.keys.insert(about.keys.begin() + 2, rows[cursor].item.onTheWay > 0 ? look::KeyHint{"+", "already here"}
                                                                             : look::KeyHint{"-", "not here yet"});
  }
  if (import_.lookup != ImportReview::Lookup::Done) about.keys.insert(about.keys.begin() + 1, {"s", "skip the rest"});
  else if (!import_.notFound.empty()) about.keys.insert(about.keys.begin() + 1, {"R", "try again"});

  constexpr const char* kGroups[] = {"Problems found", "Already in stock", "New"};
  look::Flow flow;
  int group = -1;
  for (size_t index = 0; index < rows.size(); ++index) {
    const auto& row = rows[index];
    const bool first = groupOf(row) != group;
    if (first) {
      group = groupOf(row);
      const auto count = count_if(rows.begin(), rows.end(),
                                  [&](const CsvImportCandidate& each) { return groupOf(each) == group; });
      if (index > 0) flow.gap(1);
      flow.addHeading(page.small ? 0 : 1, [&page, words = kGroups[group], count, group](int y) {
        page.heading(y, words, to_string(count), group == 0 ? Ink::Warn : Ink::Muted);
      });
    }
    if (index != cursor) {
      flow.add(1, [this, &page, &places, index](int y) { drawImportRow(page, y, 1, index, places[index], {}); });
      continue;
    }
    const auto words = importRowNote(row);
    const int height = words.empty() ? 3 : 4;
    if (!first) flow.gap(1);
    flow.cursorInNext(!first ? 0 : page.small ? -1 : -2, height - 1);
    flow.add(height, [this, &page, &places, height, index, words](int y) {
      page.opened(y, height);
      drawImportRow(page, y, height, index, places[index], words);
    });
    flow.gap(1);
  }
  flow.draw(page, page.top, page.bottom - 2, ui_.importScroll);
  drawImportFoot(page);
}

// What the chosen row says below itself. The most important thing wins.
string App::importRowNote(const CsvImportCandidate& row) const {
  if (row.item.onTheWay > 0)
    return to_string(row.item.onTheWay) + " more are on backorder. Press + if you already have them";
  if (row.backordered > 0)
    return "Includes the " + to_string(row.backordered) + " on backorder. Press - if they aren't here yet";
  if (!row.warnings.empty()) return row.warnings.front();
  if (row.hasConflict) return "You have " + to_string(row.existingQuantity) + " of " + row.existingPartName;
  const auto facts = look::partFacts(row.item);
  return trim((facts.maker == "Unknown" ? string() : facts.maker) + "  " + facts.number);
}

// A row that is higher than one line is the chosen one, with an empty line above it.
void App::drawImportRow(look::PageCanvas& page, int y, int height, size_t index, const string& place,
                        const string& note) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto& row = import_.candidates[index];
  const auto facts = look::partFacts(row.item);
  const bool chosen = height > 1;
  const int line = chosen ? y + 1 : y;
  const auto ink = chosen ? Ink::Text : Ink::Second;
  canvas.put(page.text, line, look::fit(facts.value, facts.type.empty() ? 24 : 10), Ink::Text, true);
  canvas.put(page.text + 11, line, look::fit(facts.type, 13), ink);
  canvas.put(page.text + 25, line, look::fit(facts.package, 8), ink);
  canvas.put(page.text + 34, line, look::fit(facts.rating, 24), ink);
  canvas.put(page.text + 59, line, look::fitPlace(place, 16), ink);
  if (row.item.quantity == 0 && row.item.onTheWay > 0)
    canvas.putRight(page.right, line, to_string(row.item.onTheWay) + " on the way", Ink::Muted);
  else canvas.putRight(page.right, line, "+ " + to_string(row.item.quantity) + " pcs", Ink::Text, true);
  if (!note.empty())
    canvas.put(page.text + 11, line + 1, look::fit(note, 76), groupOf(row) == 0 ? Ink::Warn : Ink::Muted);
  canvas.click(page.left, y, look::kColumnWidth, height, "row." + to_string(index), [self, index] {
    self->import_.selection = index;
    self->dirty_ = true;
  });
}

void App::drawImportFoot(look::PageCanvas& page) const {
  const auto& unread = import_.unreadRows;
  const auto missed = static_cast<int>(import_.notFound.size());
  const auto leftOut = voiceCount(static_cast<int>(unread.size()), "row", "rows") + " skipped. ";
  if (import_.lookup != ImportReview::Lookup::Done) {
    const auto answered = import_.asked - min(import_.asked, import_.waitingFor.size());
    page.canvas.put(page.text, page.bottom,
                    import_.lookup == ImportReview::Lookup::Waiting
                        ? string("Getting the part details.")
                        : "Getting the part details, " + to_string(answered) + " of " + to_string(import_.asked) + ".",
                    Ink::Muted);
  } else if (missed > 0) {
    const auto parts = voiceCount(missed, "part", "parts");
    const auto words = (import_.unanswered ? "Couldn't get details for " : "No store has details for ") + parts +
                       ", press R to retry";
    page.canvas.put(page.text, page.bottom, look::fit(unread.empty() ? words : leftOut + words, 70), Ink::Warn);
  } else if (unread.empty()) {
    const auto& racks = ui_.arrivalRacks;
    const auto added = racks.empty()       ? string()
                       : racks.size() == 1 ? " " + racks.front() + " will be new."
                                           : " " + to_string(racks.size()) + " racks will be new.";
    page.canvas.put(page.text, page.bottom, "Nothing changes until you add them." + added, Ink::Muted);
  } else {
    const auto words = (unread.size() == 1 ? string() : leftOut) + unread.front();
    page.canvas.put(page.text, page.bottom, look::fit(words, 70), Ink::Warn);
  }
  const auto count = import_.candidates.size();
  page.buttonsRight(page.bottom,
                    {{count == 1 ? "Add it" : "Add all " + to_string(count), "Enter", look::ButtonKind::Main}});
}

}  // namespace inventatory
