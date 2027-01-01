// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "ui/look/Pieces.h"

#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>

namespace inventatory::look {

using namespace std;

namespace {

constexpr array<const char*, 5> kPages = {"Parts", "Racks", "Projects", "History", "Settings"};
constexpr int kTallRows = 40;   // the tall line on top and the small rack pictures need this many
constexpr int kGridWidth = 89;  // from the first slot to the edge of the column
constexpr const char* kUpperHalf = "\xE2\x96\x80";
constexpr const char* kCursorEdge = "\xE2\x96\x8C";

int width(const string& text) { return static_cast<int>(displayWidth(text)); }

optional<KeyEvent> keyFor(const string& name) {
  const auto special = [](KeyType type) { return KeyEvent{type, '\0', {}}; };
  if (name == "Enter") return special(KeyType::Enter);
  if (name == "Esc") return special(KeyType::Escape);
  if (name == "Tab") return special(KeyType::Tab);
  if (name == "Del") return special(KeyType::Delete);
  if (name == "Bksp") return special(KeyType::Backspace);
  if (name == "Space") return KeyEvent{KeyType::Character, ' ', " "};
  if (name.size() == 1) return KeyEvent{KeyType::Character, name.front(), name};
  return nullopt;
}

string letter(int index) { return string(1, static_cast<char>('A' + index)); }

}  // namespace

string fit(const string& words, int columns) {
  return columns <= 0 ? string() : ellipsize(words, static_cast<size_t>(columns));
}

string fitPlace(const string& place, int columns) {
  const auto comma = place.rfind(", ");
  if (width(place) <= columns || comma == string::npos || !isValidRackSlot(place.substr(comma + 2)))
    return fit(place, columns);
  const auto slot = place.substr(comma);
  return fit(place.substr(0, comma), columns - width(slot)) + slot;
}

PageCanvas::PageCanvas(int width, int height, string hovered, function<void(const KeyEvent&)> press,
                       function<void(int)> openPage)
    : canvas(width, height),
      left(max(0, (width - kColumnWidth) / 2)),
      text(left + 3),
      right(left + 89),
      small(height < kTallRows),
      top(small ? 4 : 7),
      bottom(height - (small ? 3 : 4)),
      press_(move(press)),
      openPage_(move(openPage)) {
  canvas.setHovered(move(hovered));
}

void PageCanvas::press(const string& key) const {
  if (const auto event = keyFor(key)) press_(*event);
}

void PageCanvas::frame(const FrameText& about) {
  const int tabRow = small ? 0 : 1;
  int x = left;
  for (int index = 0; about.pages && index < static_cast<int>(kPages.size()); ++index) {
    const bool here = index == about.page;
    const auto number = to_string(index + 1);
    const string id = "page." + number;
    const int from = x;
    canvas.put(x, tabRow, number, here ? Ink::Accent : Ink::Dim, here);
    const auto ink = here || canvas.hovered(id) ? Ink::Text : Ink::Muted;
    x = canvas.put(x + 2, tabRow, kPages[static_cast<size_t>(index)], ink, here);
    canvas.click(from, tabRow, x - from, 1, id, [open = openPage_, index] { open(index); });
    x += 2;
  }
  const int columnEnd = left + kColumnWidth - 1;
  canvas.putRight(columnEnd, tabRow, fit(about.state, columnEnd - x), about.stateInk);

  const int lineTop = small ? 2 : 3;
  const int lineHeight = small ? 1 : 3;
  const int lineRow = small ? 2 : 4;
  canvas.fill(left, lineTop, kColumnWidth, lineHeight, Ink::Raised);
  int at = text;
  if (about.searchable && about.text.empty() && !about.typing) at = canvas.put(at, lineRow, "/", Ink::Accent, true) + 2;
  const int room = right - at - (about.note.empty() ? 0 : width(about.note) + 3);
  if (!about.text.empty()) {
    const auto shown = fit(about.text, room);
    if (about.typing && about.chosen) canvas.fill(at, lineRow, width(shown), 1, Ink::Selected);
    at = canvas.put(at, lineRow, shown, Ink::Text, true);
  }
  if (about.typing) {
    canvas.fill(at, lineRow, 1, 1, Ink::Accent);
    at += 2;
  }
  if (about.text.empty()) canvas.put(at, lineRow, fit(about.hint, room), Ink::Muted);
  canvas.putRight(right, lineRow, about.note, Ink::Muted);
  if (about.searchable && !about.typing) {
    canvas.click(left, lineTop, kColumnWidth, lineHeight, "line",
                 [press = press_] { press(KeyEvent{KeyType::Character, '/', "/"}); });
  }

  if (!about.notice.empty())
    canvas.put(text, canvas.height() - (small ? 2 : 3), fit(about.notice, right - text + 1), about.noticeInk);

  const int keyRow = canvas.height() - (small ? 1 : 2);
  x = text;
  for (const auto& hint : about.keys) {
    if (x + width(hint.key) + 1 + width(hint.word) > columnEnd + 1) break;
    const int from = x;
    x = canvas.put(x, keyRow, hint.key, Ink::Accent, true);
    const string id = "key." + hint.key;
    x = canvas.put(x + 1, keyRow, hint.word, canvas.hovered(id) ? Ink::Text : Ink::Muted);
    if (const auto event = keyFor(hint.key)) {
      canvas.click(from, keyRow, x - from, 1, id, [press = press_, key = *event] { press(key); });
    }
    x += 3;
  }
}

void PageCanvas::opened(int y, int height, Ink edge) {
  canvas.fill(left, y, kColumnWidth, height, Ink::Panel);
  canvas.fill(left, y, 1, height, edge);
}

int PageCanvas::button(int x, int y, const Button& item) {
  const bool main = item.kind == ButtonKind::Main;
  const string id = "button." + item.label;
  const int columns = width(item.label) + 2 + (item.key.empty() ? 0 : width(item.key) + 1);
  const auto background = main                 ? (canvas.hovered(id) ? Ink::BarChosen : Ink::Lit)
                          : canvas.hovered(id) ? Ink::Selected
                                               : Ink::Raised;
  canvas.fill(x, y, columns, 1, background);
  int at = canvas.put(x + 1, y, item.label, main ? Ink::LitText : Ink::Text, main);
  if (!item.key.empty()) canvas.put(at + 1, y, item.key, main ? Ink::LitText : Ink::Muted);
  if (const auto event = keyFor(item.key)) {
    canvas.click(x, y, columns, 1, id, [press = press_, key = *event] { press(key); });
  }
  return x + columns;
}

int PageCanvas::buttons(int x, int y, const vector<Button>& items) {
  for (const auto& item : items) x = button(x, y, item) + 1;
  return x - 1;
}

void PageCanvas::buttonsRight(int y, const vector<Button>& items) {
  int columns = static_cast<int>(items.size()) - 1;
  for (const auto& item : items) columns += width(item.label) + 2 + (item.key.empty() ? 0 : width(item.key) + 1);
  buttons(right - columns + 1, y, items);
}

void PageCanvas::field(int x, int y, int columns, const string& value, bool typing, Ink ink) {
  canvas.fill(x, y, columns, 1, Ink::Raised);
  const int at = canvas.put(x + 1, y, fit(value, columns - 2), ink, typing);
  if (typing) canvas.fill(at, y, 1, 1, Ink::Accent);
}

void PageCanvas::editField(int x, int y, int columns, const TextEdit& edit, bool active) {
  const int room = columns - 2;
  if (!active) {
    field(x, y, columns, edit.text, false);
    return;
  }
  canvas.fill(x, y, columns, 1, Ink::Raised);
  const auto glyphs = ftxui::Utf8ToGlyphs(edit.text);
  const int cursor = static_cast<int>(ftxui::Utf8ToGlyphs(edit.text.substr(0, min(edit.at, edit.text.size()))).size());
  const int from = max(0, cursor - room + 1);
  if (edit.chosen) canvas.fill(x + 1, y, min(static_cast<int>(glyphs.size()), room), 1, Ink::Selected);
  else canvas.fill(x + 1 + cursor - from, y, 1, 1, Ink::Accent);
  for (int index = from; index < static_cast<int>(glyphs.size()) && index - from < room; ++index) {
    const bool under = !edit.chosen && index == cursor;
    canvas.put(x + 1 + index - from, y, glyphs[static_cast<size_t>(index)], under ? Ink::Page : Ink::Text, true);
  }
  if (edit.chosen) canvas.fill(x + 1 + min(static_cast<int>(glyphs.size()), room - 1), y, 1, 1, Ink::Accent);
}

void PageCanvas::pieces(int y, int count, Ink ink, bool bold) {
  canvas.putRight(right - 4, y, to_string(count), ink, bold);
  canvas.put(right - 2, y, "pcs", Ink::Muted);
}

void PageCanvas::heading(int y, const string& words, const string& count, Ink countInk) {
  canvas.put(text, y, words, Ink::Text, true);
  canvas.putRight(right, y, count, countInk, countInk != Ink::Muted);
}

void partHead(PageCanvas& page, int y, const PartFacts& facts) {
  auto& canvas = page.canvas;
  canvas.put(page.text, y, fit(facts.value, facts.type.empty() ? 24 : 10), Ink::Text, true);
  canvas.put(page.text + 11, y, fit(facts.type, 13));
  canvas.put(page.text + 25, y, fit(facts.package, 8));
  canvas.put(page.text + 34, y, fit(facts.rating, 24));
}

void partRow(PageCanvas& page, int y, const PartRow& part, RowLook look, bool repeated) {
  auto& canvas = page.canvas;
  const bool chosen = look == RowLook::Chosen;
  const bool faint = look == RowLook::Faint;
  if (chosen) {
    canvas.fill(page.left, y, kColumnWidth, 1, Ink::Panel);
    canvas.fill(page.left, y, 1, 1, Ink::Accent);
  }
  const auto ink = chosen ? Ink::Text : faint ? Ink::Muted : Ink::Second;
  const auto& facts = part.facts;
  const bool quietValue = repeated && !chosen;
  // A part without a type is known by its name, which may use the empty column too.
  const int valueRoom = facts.type.empty() ? 24 : 10;
  canvas.put(page.text, y, fit(facts.value, valueRoom),
             quietValue ? Ink::Dim
             : faint    ? Ink::Second
                        : Ink::Text,
             !quietValue);
  canvas.put(page.text + 11, y, fit(facts.type, 13), ink);
  canvas.put(page.text + 25, y, fit(facts.package, 8), ink);
  canvas.put(page.text + 34, y, fit(facts.rating, 24), ink);
  canvas.put(page.text + 59, y, fitPlace(part.place, 20), part.placed ? ink : Ink::Dim);
  page.pieces(y, part.count, faint && part.countInk == Ink::Text ? ink : part.countInk, !faint);
}

string slotName(const SlotAt& slot) { return letter(slot.first) + to_string(slot.second + 1); }

optional<SlotAt> slotAt(const string& name) {
  if (!isValidRackSlot(name)) return nullopt;
  return SlotAt{name[0] - 'A', atoi(name.c_str() + 1) - 1};
}

void storeLine(PageCanvas& page, int y, const vector<StoreFace>& stores, size_t active,
               const function<void(size_t)>& choose) {
  if (stores.empty()) return;
  auto& canvas = page.canvas;
  const auto shownName = [](const StoreFace& store) { return fit(store.name, 14); };
  const auto columns = [&](const StoreFace& store) { return max({store.across, width(shownName(store)), 5}) + 4; };
  const int room = page.right + 3 - page.text;
  size_t from = 0;
  size_t to = stores.size();
  const auto needed = [&] {
    int sum = 0;
    for (size_t index = from; index < to; ++index) sum += columns(stores[index]);
    return sum;
  };
  while (needed() > room - (from > 0 ? 9 : 0) - (to < stores.size() ? 7 : 0) + 4 && from + 1 < to) {
    if (to - 1 > active) --to;
    else ++from;
  }

  const int nameRow = page.small ? y : y + 3;
  int x = page.text;
  if (from > 0) {
    canvas.put(x, nameRow, to_string(from) + " more", Ink::Dim);
    canvas.click(x, nameRow, 7, 1, "store.before", [choose, from] { choose(from - 1); });
    x += 9;
  }
  for (size_t index = from; index < to; ++index) {
    const auto& store = stores[index];
    const bool here = index == active;
    const string id = "store." + to_string(index);
    if (!page.small) {
      // Five points high like a rack, whatever the size: rows of a tall organizer share a point.
      const int points = min(store.down, 5);
      const auto pointRow = [&](int number) { return store.down <= 5 ? number : number * 5 / store.down; };
      set<SlotAt> used;
      set<SlotAt> lit;
      for (const auto& [slot, face] : store.slots) used.insert({slot.first, pointRow(slot.second)});
      for (const auto& slot : store.lit) lit.insert({slot.first, pointRow(slot.second)});
      const auto ink = [&](int across, int number) {
        const SlotAt point{across, number};
        const bool even = (across + number) % 2 == 0;
        if (lit.count(point) != 0) return Ink::Accent;
        if (used.count(point) != 0) return even ? Ink::Used : Ink::UsedStripe;
        return even ? Ink::Empty : Ink::EmptyStripe;
      };
      for (int number = 0; number < points; number += 2) {
        for (int across = 0; across < store.across; ++across) {
          if (number + 1 < points) canvas.fill(x + across, y + number / 2, 1, 1, ink(across, number + 1));
          canvas.put(x + across, y + number / 2, kUpperHalf, ink(across, number));
        }
      }
    }
    const auto name = shownName(store);
    const int nameEnd = canvas.put(x, nameRow, name,
                                   here                 ? Ink::Accent
                                   : canvas.hovered(id) ? Ink::Text
                                                        : Ink::Muted,
                                   here);
    if (!store.extra.empty()) {
      if (page.small) canvas.put(nameEnd + 1, nameRow, store.extra, Ink::Text, true);
      else canvas.putRight(max(x + 6, nameEnd + width(store.extra)), nameRow, store.extra, Ink::Text, true);
    }
    const int areaTop = page.small ? nameRow : y;
    canvas.click(x, areaTop, columns(store) - 2, nameRow - areaTop + 1, id, [choose, index] { choose(index); });
    x += columns(store);
  }
  if (to < stores.size()) {
    canvas.putRight(page.right, nameRow, to_string(stores.size() - to) + " more", Ink::Dim);
    canvas.click(page.right - 6, nameRow, 7, 1, "store.after", [choose, to] { choose(to); });
  }
}

namespace {

struct GridSize {
  int cell = 0;
  int lines = 0;
  int gap = 0;
};

GridSize gridSize(const StoreFace& store) {
  constexpr int kRoom = 20;
  GridSize size;
  size.cell = min(17, (kGridWidth + 1) / store.across - 1);
  size.lines = store.down * 4 <= kRoom && size.cell >= 12 ? 3 : 2;
  size.gap = store.down * (size.lines + 1) <= kRoom ? 1 : 0;
  return size;
}

}  // namespace

// With the letters above it.
int slotGridRows(const StoreFace& store) {
  if (store.across <= 0 || store.down <= 0) return 0;
  const auto size = gridSize(store);
  return 1 + store.down * (size.lines + size.gap) - size.gap;
}

void slotGrid(PageCanvas& page, int y, const StoreFace& store, const SlotAt& active, bool dimOthers,
              const function<void(SlotAt)>& choose) {
  if (store.across <= 0 || store.down <= 0) return;
  auto& canvas = page.canvas;
  const auto [cell, lines, gap] = gridSize(store);
  const int x0 = page.text + (kGridWidth - (store.across * (cell + 1) - 1)) / 2;
  const int room = cell - (cell > 8 ? 2 : 1);

  for (int across = 0; across < store.across; ++across) {
    const bool here = active.first == across;
    canvas.put(x0 + across * (cell + 1) + 1, y, letter(across), here ? Ink::Accent : Ink::Muted, here);
  }
  for (int number = 0; number < store.down; ++number) {
    const int row = y + 1 + number * (lines + gap);
    const bool hereRow = active.second == number;
    canvas.putRight(x0 - 2, row, to_string(number + 1), hereRow ? Ink::Accent : Ink::Muted, hereRow);
    for (int across = 0; across < store.across; ++across) {
      const SlotAt slot{across, number};
      const int x = x0 + across * (cell + 1);
      const bool here = slot == active;
      const bool lit = store.lit.count(slot) != 0;
      const bool quiet = dimOthers && !lit;
      const string id = "slot." + slotName(slot);
      const auto plain = gap > 0 || number % 2 == 0 ? Ink::Panel : Ink::Stripe;
      const auto found = store.slots.find(slot);
      const bool counted = found != store.slots.end() && found->second.counted;
      canvas.fill(x, row, cell, lines,
                  lit                  ? Ink::Lit
                  : here               ? Ink::Selected
                  : canvas.hovered(id) ? Ink::Raised
                  : counted            ? Ink::Counted
                                       : plain);
      if (found != store.slots.end()) {
        const auto& face = found->second;
        const auto strong = lit ? Ink::LitText : quiet ? Ink::Dim : Ink::Text;
        const auto weak = lit ? Ink::LitText : quiet ? Ink::Dim : here ? Ink::Text : Ink::Muted;
        const auto countInk = !lit && !quiet && face.low ? Ink::Warn : strong;
        const int last = row + lines - 1;
        const int countEnd = x + room;
        // A long part number goes on in the second line, up to the count.
        const int below = room - (face.instead.empty() ? width(face.count) + 1 : width(face.instead) + 1);
        string value = shortNumber(face.value, room);
        string more;
        if (lines == 2 && face.rating.empty() && width(face.value) > room) {
          for (int cut = room; cut >= 3; --cut) {
            const auto at = static_cast<size_t>(cut);
            const bool boundary = isalpha(static_cast<unsigned char>(face.value[at - 1])) != 0 &&
                                  isdigit(static_cast<unsigned char>(face.value[at])) != 0;
            if (!boundary && face.value[at - 1] != ' ' && face.value[at] != ' ') continue;
            value = trim(face.value.substr(0, at));
            more = shortNumber(trim(face.value.substr(at)), below);
            break;
          }
        }
        canvas.put(x + 1, row, value, strong, !quiet);
        if (lines == 3) canvas.put(x + 1, row + 1, fit(face.rating, room), weak);
        if (!face.instead.empty()) {
          canvas.put(x + 1, last, face.instead, strong, true);
        } else {
          canvas.putRight(countEnd, last, face.count, countInk, lit || here);
          if (!face.note.empty())
            canvas.put(x + 1, last, width(face.note) < room - width(face.count) ? face.note : string(),
                       face.low ? Ink::Warn : weak);
          else if (lines == 3) canvas.put(x + 1, last, fit(face.package, room - width(face.count) - 1), weak);
          else if (!more.empty()) canvas.put(x + 1, last, more, strong, !quiet);
          else canvas.put(x + 1, last, width(face.rating) <= below ? face.rating : string(), weak);
        }
      }
      if (here) {
        for (int line = 0; line < lines; ++line)
          canvas.put(x, row + line, kCursorEdge, lit ? Ink::LitCursor : Ink::Accent);
      }
      canvas.click(x, row, cell, lines, id, [choose, slot] { choose(slot); });
    }
  }
}

int openSlotStrip(PageCanvas& page, Ink edge) {
  const int top = page.top + (page.small ? 22 : 26);
  page.opened(top, page.small ? 2 : 4, edge);
  return page.small ? top : top + 1;
}

void placePicture(PageCanvas& page, int y, const StoreFace& store, const SlotAt& here) {
  auto& canvas = page.canvas;
  const int left = page.text + 60;
  const int width = 27;
  if (store.across <= 0 || store.down <= 0) {
    const auto name = fit(store.name, width);
    canvas.put(left + (width - ftxui::string_width(name)) / 2, y, name, Ink::Text, true);
    return;
  }
  const bool somewhere = here.first >= 0;
  const bool wide = store.across <= 5;
  const bool tall = wide && store.down <= 5;
  const int point = wide ? 3 : 1;
  const int step = tall ? 2 : 1;

  // A part with several slots names them all while there is room, then says how many more.
  auto slot = somewhere ? slotName(here) : string();
  int unnamed = 0;
  for (const auto& more : store.lit) {
    if (!somewhere || more == here) continue;
    if (slot.size() < 9) slot += " " + slotName(more);
    else ++unnamed;
  }
  if (unnamed > 0) slot += " +" + to_string(unnamed);
  const int slotWidth = somewhere ? static_cast<int>(slot.size()) + 2 : 0;
  const auto name = fit(store.name, width - slotWidth);
  const int nameWidth = ftxui::string_width(name);
  const int from = left + (width - nameWidth - slotWidth) / 2;
  canvas.put(from, y, name, Ink::Text, true);
  canvas.put(from + nameWidth + 2, y, slot, Ink::Accent, true);

  const int x = left + (width - store.across * (point + 1) + 1) / 2;
  int row = y + (page.small ? 1 : 2);
  // Ten rows and the letters don't fit into the small window.
  if (!page.small || tall || store.down < 10) {
    for (int across = 0; across < store.across; ++across) {
      const bool active = across == here.first;
      canvas.put(x + across * (point + 1) + point / 2, row, string(1, static_cast<char>('A' + across)),
                 active ? Ink::Accent : Ink::Dim, active);
    }
    ++row;
  }
  for (int number = 0; number < store.down; ++number) {
    const int at = row + number * step;
    const bool active = number == here.second;
    canvas.putRight(x - 3, at, to_string(number + 1), active ? Ink::Accent : Ink::Dim, active);
    for (int across = 0; across < store.across; ++across) {
      const SlotAt place{across, number};
      const bool own = place == here || store.lit.count(place) != 0;
      const auto ink = own ? Ink::Accent : store.slots.count(place) != 0 ? Ink::Used : Ink::Empty;
      const int column = x + across * (point + 1);
      if (tall) canvas.fill(column, at, point, 1, ink);
      for (int more = 0; more < point; ++more) canvas.put(column + more, at + step - 1, kUpperHalf, ink);
    }
  }
}

void projectBar(PageCanvas& page, int y, const vector<BarPart>& parts) {
  int total = 0;
  for (const auto& part : parts) total += part.count;
  if (total <= 0) return;
  auto& canvas = page.canvas;
  int barAt = page.text;
  int before = 0;
  int wordAt = page.text;
  for (const auto& part : parts) {
    if (part.count <= 0) continue;
    before += part.count;
    const int end = page.text + (kGridWidth - 1) * before / total;
    // A single part out of a hundred still has to be seen.
    const int stop = max(end - 1, barAt + 1);
    for (int x = barAt; x < stop; ++x) canvas.put(x, y, kUpperHalf, part.ink);
    barAt = max(end, stop + 1);
    canvas.put(wordAt, y + 1, kUpperHalf, part.ink);
    wordAt = canvas.put(wordAt + 2, y + 1, to_string(part.count), Ink::Text, true);
    wordAt = canvas.put(wordAt + 1, y + 1, part.word, part.needsYou ? Ink::Warn : Ink::Muted) + 4;
  }
}

void Flow::add(int height, function<void(int)> draw, bool counted) {
  blocks_.push_back({height_, height, move(draw), counted, 1});
  height_ += height;
}

void Flow::addHeading(int gapBelow, function<void(int)> draw) {
  blocks_.push_back({height_, 1, move(draw), false, gapBelow + 2});
  height_ += 1 + gapBelow;
}

void Flow::cursorInNext(int from, int to) {
  cursorFrom_ = max(0, height_ + from);
  cursorTo_ = height_ + to;
}

int Flow::draw(PageCanvas& page, int top, int bottom, int& scroll) const {
  const int rows = bottom - top + 1;
  if (rows <= 0) return 0;
  if (cursorFrom_ >= 0) {
    if (cursorTo_ >= scroll + rows) scroll = cursorTo_ - rows + 1;
    if (cursorFrom_ < scroll) scroll = cursorFrom_;
  }
  scroll = clamp(scroll, 0, max(0, height_ - rows));
  int below = 0;
  page.canvas.clipRows(top, bottom);
  for (const auto& block : blocks_) {
    if (block.top + block.needs > scroll + rows) {
      if (block.counted) ++below;
      continue;
    }
    if (block.top + block.height > scroll) block.draw(top + block.top - scroll);
  }
  page.canvas.unclip();
  return below;
}

}  // namespace inventatory::look
