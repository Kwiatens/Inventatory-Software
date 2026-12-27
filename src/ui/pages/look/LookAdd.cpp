// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Adding parts: more of a part that is there already, or one of the other ways to get parts in.

#include "App.h"

#include "core/text/Voice.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <functional>
#include <limits>

namespace inventatory {

using namespace std;
using look::Ink;

namespace {

struct Way {
  const char* name;
  const char* words;
};
// The first one has no key: the scanner does it.
constexpr Way kWays[] = {
    {"Scan a bag", "The scanner reads DigiKey, TME and Mouser codes"},
    {"File", "An order from a store, or your own parts list"},
    {"By hand", "For parts without a number"},
    {"Connect a store", "Names and specs then fill in by themselves"},
};
constexpr size_t kOrderFile = 1;
constexpr size_t kByHand = 2;
constexpr size_t kConnectStore = 3;

bool sameNumber(const string& lhs, const string& rhs) { return !lhs.empty() && toLower(trim(lhs)) == toLower(trim(rhs)); }

}  // namespace

void App::beginLookAdd() {
  const auto typed = lookFound().parts.empty() ? trim(look_.query) : string();
  if (look::typedValue(typed).has_value()) {
    look_.query.clear();
    beginLookNewPart(typed);
    return;
  }
  if (page_ != Page::Stock) openLookPage(0);
  look_.open = false;
  look_.addText = typed;
  look_.addAmount = "1";
  look_.addAmountActive = false;
  look_.addWay = kOrderFile;
  look_.mode = NewLook::Mode::Adding;
  dirty_ = true;
}

const InventoryItem* App::lookPartToAddTo() const {
  const auto number = trim(look_.addText);
  if (number.empty()) return nullptr;
  const auto& items = store_.items();
  const auto found = find_if(items.begin(), items.end(), [&](const InventoryItem& item) {
    if (sameNumber(item.sku, number) || sameNumber(item.digikeyPartNumber, number) ||
        sameNumber(item.vendorMetadata.manufacturerPartNumber, number) ||
        sameNumber(item.vendorMetadata.providerProductNumber, number)) {
      return true;
    }
    return any_of(item.vendorSources.begin(), item.vendorSources.end(), [&](const VendorProductMetadata& source) {
      return sameNumber(source.providerProductNumber, number) || sameNumber(source.manufacturerPartNumber, number);
    });
  });
  return found == items.end() ? nullptr : &*found;
}

void App::drawLookAdd(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const bool empty = store_.items().empty();
  const bool adding = look_.mode == NewLook::Mode::Adding;
  const auto typed = trim(look_.addText);
  const auto* known = lookPartToAddTo();
  const bool amount = known != nullptr && look_.addAmountActive;

  about.text = look_.addText;
  about.hint = empty ? "Scan a bag, or type a part number" : "Type a part number";
  about.typing = adding && !amount;
  about.note = empty ? "0 parts" : "Add parts";
  if (amount) about.keys = {{"Enter", "add"}, {"Up/Down", "more or less"}, {"Esc", "back"}};
  else if (known != nullptr) about.keys = {{"Enter", "say how many"}, {"Esc", "cancel"}};
  else if (!typed.empty()) about.keys = {{"Enter", "add it"}, {"Esc", "cancel"}};
  else about.keys = {{"Enter", "start"}, {"Up/Down", "choose"}, {"Esc", empty ? "back" : "cancel"}};

  int y = page.top;
  if (known != nullptr) {
    const auto facts = lookFactsOf(known->id, known->partName);
    page.opened(y, 11);
    canvas.put(page.text, y + 1, look::fit(facts.value, facts.type.empty() ? 24 : 10), Ink::Text, true);
    canvas.put(page.text + 11, y + 1, look::fit(facts.type, 13));
    canvas.put(page.text + 25, y + 1, look::fit(facts.package, 8));
    canvas.put(page.text + 34, y + 1, look::fit(facts.rating, 24));
    canvas.put(page.text + 11, y + 2, look::fit(facts.maker + "  " + facts.number, 60), Ink::Muted);
    canvas.put(page.text + 11, y + 4,
               look::fit("You already have this one: " + voiceCount(known->quantity, "piece", "pieces") + " in " +
                             look::placeText(*known, store_.racks()), 74));
    int at = canvas.put(page.text + 11, y + 8, "Add", Ink::Text, true) + 1;
    page.field(at, y + 8, 9, look_.addAmount, amount);
    at += 11;
    const int more = atoi(look_.addAmount.c_str());
    if (more > 0 && known->quantity <= numeric_limits<int>::max() - more) {
      at = canvas.put(at, y + 8, to_string(known->quantity) + " to ", Ink::Muted);
      at = canvas.put(at, y + 8, to_string(known->quantity + more), Ink::Accent, true);
      page.buttons(at + 3, y + 8, {{amount ? "Add " + look_.addAmount : string("Say how many"), "Enter", look::ButtonKind::Main}});
    } else {
      canvas.put(at, y + 8, "Type how many", Ink::Warn);
    }
    y += 13;
  } else if (!typed.empty()) {
    const bool isValue = look::typedValue(typed).has_value();
    canvas.put(page.text, y + 1, look::fit("You don't have " + typed + " yet.", 80), Ink::Text, true);
    canvas.put(page.text, y + 2, isValue ? "Fill in the rest by hand." : "Add it by hand. Your stores can fill in the rest if you connected one.", Ink::Muted);
    page.buttons(page.text, y + 4, {{"Add it", "Enter", look::ButtonKind::Main}});
    y += 8;
  } else if (empty) {
    canvas.put(page.text, y + 1, "Nothing here yet. Add your first part:", Ink::Text, true);
    y += 4;
  }

  if (!empty) {
    canvas.put(page.text, y, known != nullptr || !typed.empty() ? "Other ways to add" : "Ways to add", Ink::Muted);
    y += 2;
  }
  const size_t ways = lookAnyStoreConnected() ? 3 : 4;
  for (size_t index = 0; index < ways; ++index) {
    const string id = "way." + to_string(index);
    const bool chosen = typed.empty() && index == look_.addWay;
    if (chosen || (index != 0 && canvas.hovered(id))) canvas.fill(page.left, y, look::kColumnWidth, 1, Ink::Panel);
    if (chosen) canvas.fill(page.left, y, 1, 1, Ink::Accent);
    canvas.put(page.text, y, kWays[index].name, Ink::Text, true);
    canvas.put(page.text + 20, y, kWays[index].words, Ink::Muted);
    if (index != 0) {
      canvas.click(page.left, y, look::kColumnWidth, 1, id, [self, index] {
        self->look_.addText.clear();
        self->look_.addWay = index;
        KeyEvent key;
        key.type = KeyType::Enter;
        self->handleLookAddKey(key);
      });
    }
    y += 2;
  }
}

void App::handleLookAddKey(const KeyEvent& key) {
  dirty_ = true;
  const auto* known = lookPartToAddTo();
  const auto typed = trim(look_.addText);
  if (known != nullptr && look_.addAmountActive) {
    auto& amount = look_.addAmount;
    if (key.type == KeyType::Escape) {
      look_.addAmountActive = false;
    } else if (key.type == KeyType::Up || key.type == KeyType::Down) {
      amount = to_string(clamp(atoi(amount.c_str()) + (key.type == KeyType::Up ? 1 : -1), 1, 9999999));
      look_.amountUntouched = false;
    } else if (key.type == KeyType::Backspace) {
      eraseLastCharacter(amount);
      look_.amountUntouched = false;
    } else if (key.type == KeyType::Character && key.ch >= '0' && key.ch <= '9') {
      if (look_.amountUntouched || amount == "0") amount.clear();
      look_.amountUntouched = false;
      if (amount.size() < 7) amount += key.ch;
    } else if (key.type == KeyType::Enter) {
      const int more = atoi(amount.c_str());
      if (more <= 0 || known->quantity > numeric_limits<int>::max() - more) return;
      const auto itemId = known->id;
      const auto name = look::partFacts(*known).name();
      const int count = known->quantity + more;
      look_.query.clear();
      selectLookPart(itemId, true);
      const auto words = "Added " + to_string(more) + " of " + name;
      setLookCount(itemId, count, words + ", " + to_string(count) + " now", words);
    }
    return;
  }

  if (key.type == KeyType::Escape) {
    look_.mode = NewLook::Mode::Browse;
    look_.addText.clear();
  } else if (key.type == KeyType::Up || key.type == KeyType::Down) {
    const size_t last = lookAnyStoreConnected() ? kByHand : kConnectStore;
    if (key.type == KeyType::Down) look_.addWay = min(look_.addWay + 1, last);
    else look_.addWay = max(look_.addWay, kOrderFile + 1) - 1;
  } else if (key.type == KeyType::Enter) {
    if (known != nullptr) {
      look_.addAmountActive = true;
      look_.amountUntouched = true;
      return;
    }
    const auto way = typed.empty() ? look_.addWay : kByHand;
    look_.addText.clear();
    if (way == kByHand) {
      beginLookNewPart(typed);
      return;
    }
    leaveToOldPage([this, way] {
      if (way == kOrderFile) beginCsvImport();
      else openSettings(SettingsCategory::Vendors);
    });
  } else if (look_.mode == NewLook::Mode::Adding) {
    if (handleLookLine(key, look_.addText)) look_.addAmount = "1";
  }
}

}  // namespace inventatory
