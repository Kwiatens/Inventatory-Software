// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// What a project still needs: choosing a part to buy, saying that you have it, ordering, receiving, and all lines.

#include "App.h"

#include "core/inventory/VendorProvider.h"
#include "core/text/Voice.h"
#include "import/bom/BomImport.h"
#include "ui/pages/bom/BomPageShared.h"
#include "ui/shared/NumericPrompt.h"

#include <algorithm>
#include <chrono>
#include <climits>

namespace inventatory {

using namespace std;
using look::Ink;
using Asking = NewLook::Buying::Asking;

namespace {

string joinedDesignators(const vector<string>& designators) {
  string text;
  for (const auto& each : designators) text += (text.empty() ? "" : " ") + each;
  return text;
}

string lineWords(const BomLine& line) {
  const auto package = packageFromFootprint(line.footprint);
  // A module has its own name as the package.
  return toLower(package).find(toLower(line.designation)) != string::npos ? package : trim(line.designation + " " + package);
}

const char* settingOf(const string& provider) {
  return provider == kVendorProviderDigiKey ? "digikey" : provider == kVendorProviderTme ? "tme" : "mouser";
}

string priceText(const VendorCandidate& candidate, uint64_t quantity) {
  const auto cost = vendorCandidateCost(candidate, quantity);
  if (!cost.has_value() || candidate.offers.empty()) return {};
  return formatMicros(cost->totalMicros) + " " + candidate.offers.front().currency;
}

string costText(const BomPurchase& row) {
  if (!row.buyable()) return "Sold out";
  // Mouser's prices are only known until the app closes.
  return row.cost->priced ? formatMicros(row.cost->totalMicros) + " " + row.offer->currency : "See " + vendorDisplayName(row.provider);
}

int orderedPieces(const BomPurchase& row) {
  return static_cast<int>(min<uint64_t>(row.order.has_value() ? row.order->quantity : row.toBuy, INT_MAX));
}

}  // namespace

bool App::lookBuyingPage() const {
  if (page_ != Page::Projects || !projects_.analysisValid || activeBomProject() == nullptr) return false;
  switch (projects_.view) {
    case BomView::Choose:
    case BomView::Order:
    case BomView::Receive:
    case BomView::Lines:
      return true;
    default:
      return false;
  }
}

bool App::lookStoreConnected(const string& provider) const {
  if (provider == kVendorProviderDigiKey) return digiKeyReady();
  if (provider == kVendorProviderTme) return settings_.tmeEnabled && hasStoredTmeToken_ && hasStoredTmeSecret_;
  return settings_.mouserEnabled && (hasStoredMouserKey_ || mouserKeyFromEnvironment_);
}

bool App::lookAnyStoreConnected() const {
  return lookStoreConnected(kVendorProviderDigiKey) || lookStoreConnected(kVendorProviderTme) || lookStoreConnected(kVendorProviderMouser);
}

void App::askLookBuying(Asking question) {
  look_.buying = {};
  look_.buying.asking = question;
  look_.mode = NewLook::Mode::Buying;
  message_.clear();
  dirty_ = true;
}

void App::beginLookOwnPart(const string& lineKey) {
  const auto index = bomMatchIndex(lineKey);
  if (index == string::npos || store_.items().empty()) return;
  askLookBuying(Asking::Own);
  look_.buying.lineKey = lineKey;
  // The value finds what is close to it. A name that finds nothing would only be in the way.
  look_.buying.words = projects_.analysis.lines[projects_.analysis.matches[index].lineIndex].designation;
  if (lookOwnParts().empty()) look_.buying.words.clear();
}

vector<size_t> App::lookOwnParts() const {
  const auto found = findLookParts(trim(look_.buying.words));
  auto parts = found.parts;
  parts.insert(parts.end(), found.closeTo.begin(), found.closeTo.end());
  return parts;
}

void App::useLookOwnPart() {
  const auto parts = lookOwnParts();
  auto* project = activeBomProject();
  const auto index = bomMatchIndex(look_.buying.lineKey);
  if (parts.empty() || project == nullptr || index == string::npos) return;
  const auto& item = store_.items()[parts[min(look_.buying.cursor, parts.size() - 1)]];
  const auto name = look::partFacts(item).name();
  const auto line = projects_.analysis.lines[projects_.analysis.matches[index].lineIndex].designation;
  project->overrides[look_.buying.lineKey] = encodeBomConfirmation({item.id, bomItemFingerprint(item)});
  projects_.suggestions.erase(look_.buying.lineKey);
  look_.mode = NewLook::Mode::Browse;
  look_.buying = {};
  const bool saved = saveBomProject(project->id);
  openBomOverview();
  if (saved) lookSaid(name + " is used for " + line, false);
  else setMessage("The answer isn't saved yet. Press R to try again", 6, UiMessageSeverity::Error);
}

void App::receiveLookOrder() {
  const auto rows = bomPurchasesIn(BomLineState::Ordered);
  const auto typed = look_.buying.words;
  if (rows.empty() || typed.empty() || stoi(typed) <= 0) return;
  look_.mode = NewLook::Mode::Browse;
  look_.buying = {};
  const auto before = inventoryCommits_.empty() ? string() : inventoryCommits_.front().id;
  beginBomReceive();
  inputBuffer_ = typed;
  handleBomReceiveKey({KeyType::Enter, '\0', {}});
  if (inventoryCommits_.empty() || inventoryCommits_.front().id == before) return;
  const auto where = message_;
  lookSaid("Received " + voiceCount(stoi(typed), "piece", "pieces"));
  setMessage(where, 8, UiMessageSeverity::Success);
}

void App::handleLookBuyingAnswer(const KeyEvent& key) {
  auto& buying = look_.buying;
  dirty_ = true;
  const bool yes = key.type == KeyType::Character && (key.ch == 'y' || key.ch == 'Y');
  const bool no = key.type == KeyType::Escape || (key.type == KeyType::Character && (key.ch == 'x' || key.ch == 'X'));
  if (key.type == KeyType::Escape) {
    look_.mode = NewLook::Mode::Browse;
    buying = {};
    return;
  }
  switch (buying.asking) {
    case Asking::Words:
      if (key.type == KeyType::Enter) {
        const auto words = buying.words;
        look_.mode = NewLook::Mode::Browse;
        buying = {};
        searchBomPartPicker(words);
      } else {
        handleLookLine(key, buying.words);
      }
      return;
    case Asking::Own: {
      const auto count = lookOwnParts().size();
      if (key.type == KeyType::Down) buying.cursor = min(buying.cursor + 1, count == 0 ? 0 : count - 1);
      else if (key.type == KeyType::Up) buying.cursor -= buying.cursor > 0 ? 1 : 0;
      else if (key.type == KeyType::Enter) useLookOwnPart();
      else if (handleLookLine(key, buying.words)) buying.cursor = 0;
      return;
    }
    case Asking::Arrived:
      if (key.type == KeyType::Enter) receiveLookOrder();
      else if (key.type == KeyType::Backspace) numeric_prompt::applyBackspace(buying.words, buying.untouched);
      else if (key.type == KeyType::Character) numeric_prompt::applyDigit(buying.words, key.ch, buying.untouched, 6U);
      return;
    case Asking::Ordered:
      if (!yes && !no) return;
      look_.mode = NewLook::Mode::Browse;
      buying = {};
      if (yes) markBomOrdered(true);
      return;
    case Asking::AllArrived: {
      if (!yes && !no) return;
      look_.mode = NewLook::Mode::Browse;
      buying = {};
      if (!yes) return;
      const auto parts = static_cast<int>(bomPurchasesIn(BomLineState::Ordered).size());
      const auto before = inventoryCommits_.empty() ? string() : inventoryCommits_.front().id;
      receiveAllBomOrders();
      if (inventoryCommits_.empty() || inventoryCommits_.front().id == before) return;
      const auto where = message_;
      lookSaid("Received " + voiceCount(parts, "part", "parts"));
      setMessage(where, 12, UiMessageSeverity::Success);
      return;
    }
    case Asking::None:
      look_.mode = NewLook::Mode::Browse;
      return;
  }
}

void App::handleLookBuyingKey(const KeyEvent& key) {
  const char ch = key.type == KeyType::Character ? asciiToLower(static_cast<unsigned char>(key.ch)) : '\0';
  if (key.type == KeyType::Escape) {
    openBomOverview();
    return;
  }
  if (projects_.view == BomView::Lines) {
    handleLookLinesKey(key);
    return;
  }
  if (key.type == KeyType::Up || key.type == KeyType::Down) {
    moveBomViewSelection(key.type == KeyType::Down ? 1 : -1);
    return;
  }
  if (projects_.view == BomView::Choose) {
    const auto lineKey = projects_.picker.lineKey;
    const auto leave = [&](bool chose) {
      const auto name = projects_.picker.designation;
      const bool found = chose && !projects_.picker.entries.empty();
      if (found) useBomPickerSelection();
      else advanceBomStep(chose);
      if (projects_.picker.lineKey == lineKey) return;
      // On to the next open question, not to the ones that are answered.
      const auto* project = activeBomProject();
      while (projects_.view == BomView::Choose && project != nullptr) {
        const auto index = bomMatchIndex(projects_.picker.lineKey);
        if (index == string::npos || bomLineState(projects_.analysis.matches[index], projects_.picker.lineKey, project->enrichment) != BomLineState::Chosen) break;
        advanceBomStep(false);
      }
      if (messageSeverity_ == UiMessageSeverity::Error) return;
      if (found) lookSaid("Chose a part for " + name, false);
      else message_.clear();
    };
    if (key.type == KeyType::Enter) {
      const auto* project = activeBomProject();
      const auto found = project->enrichment.find(lineKey);
      const bool kept = found != project->enrichment.end() && bomEnrichmentChosen(found->second);
      if (!projects_.picker.entries.empty() || (kept && !bomPickerFuture_.valid())) {
        leave(true);
      } else if (!bomPickerFuture_.valid() && !lookStoreConnected(projects_.picker.store)) {
        const string setting = settingOf(projects_.picker.store);
        openSettings(SettingsCategory::Vendors);
        openLookSetting(setting);
      }
    } else if (ch == 's') {
      leave(false);
    } else if (ch == 'i') {
      beginLookOwnPart(lineKey);
    } else if (ch == 'l') {
      openBomPartPage();
    } else if (ch == 'v') {
      cycleBomStore();
      message_.clear();
    }
    return;
  }
  if (projects_.view == BomView::Order) {
    if (key.type == KeyType::Enter) saveBomCartFiles();
    else if (ch == 'l') openBomOrderPage(false);
    else if (ch == 'x') dropLookChoice();
    else if (ch == 'f') askLookBuying(Asking::Ordered);
    return;
  }
  const auto rows = bomPurchasesIn(BomLineState::Ordered);
  if (rows.empty()) return;
  if (key.type == KeyType::Enter) {
    askLookBuying(Asking::Arrived);
    look_.buying.words = to_string(orderedPieces(*rows[min(projects_.receiveSelection, rows.size() - 1)]));
    look_.buying.untouched = true;
  } else if (ch == 'f') {
    askLookBuying(Asking::AllArrived);
  }
}

// The line goes back to the parts that still need a choice.
void App::dropLookChoice() {
  const auto rows = bomPurchasesIn(BomLineState::Chosen);
  auto* project = activeBomProject();
  if (rows.empty() || project == nullptr) return;
  const auto& row = *rows[min(projects_.orderSelection, rows.size() - 1)];
  const auto name = projects_.analysis.lines[projects_.analysis.matches[row.matchIndex].lineIndex].designation;
  project->enrichment.erase(string(row.lineKey));
  refreshBomProgress();
  const bool saved = saveBomProject(project->id);
  if (bomPurchasesIn(BomLineState::Chosen).empty()) openBomOverview();
  if (saved) lookSaid(name + " needs a new choice", false);
}

void App::drawLookChoose(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto& picker = projects_.picker;
  const auto index = bomMatchIndex(picker.lineKey);
  if (index == string::npos) return;
  const auto& line = projects_.analysis.lines[projects_.analysis.matches[index].lineIndex];
  const auto* project = activeBomProject();
  const auto store = vendorDisplayName(picker.store);
  const bool typing = look_.mode == NewLook::Mode::Buying && look_.buying.asking == Asking::Words;
  const bool searching = bomPickerFuture_.valid();
  const bool connected = lookStoreConnected(picker.store);
  const auto stored = project->enrichment.find(picker.lineKey);
  const string kept = stored != project->enrichment.end() && bomEnrichmentChosen(stored->second) ? bomEnrichmentPart(stored->second) : string();

  about.text = typing ? look_.buying.words : "Choosing " + lineWords(line);
  about.typing = typing;
  about.hint = "Other words for " + store + ", like " + look::fit(picker.query, 30);
  about.searchable = typing;
  about.note = typing ? string() : look::fit("Need " + to_string(picker.quantity) + ", for " + joinedDesignators(line.designators), 40);
  if (typing) {
    about.keys = {{"Enter", "search"}, {"Esc", "cancel"}};
  } else {
    if (!picker.entries.empty()) about.keys = {{"Enter", "choose"}, {"Up/Down", "compare"}, {"l", "see it at " + store}};
    else if (!kept.empty() && !searching) about.keys = {{"Enter", "keep it"}};
    for (const auto& hint : {look::KeyHint{"/", "other words"}, look::KeyHint{"v", "other store"}, look::KeyHint{"Esc", "back"}}) about.keys.push_back(hint);
  }

  const int footer = page.bottom;
  const auto waysOut = [&](int x, int y, vector<look::Button> buttons) {
    if (!store_.items().empty()) buttons.push_back({"I have this one", "i"});
    buttons.push_back({"Later", "s"});
    page.buttons(x, y, buttons);
  };
  if (picker.entries.empty()) {
    page.opened(page.top, 6, picker.statusWarns && !searching ? Ink::Warn : Ink::Accent);
    const int y = page.top + 1;
    if (searching) {
      const auto done = picker.progress ? picker.progress->done.load() : size_t{0};
      const auto total = picker.progress ? picker.progress->total.load() : size_t{0};
      const auto seconds = chrono::duration_cast<chrono::seconds>(chrono::steady_clock::now() - picker.searchStarted).count();
      canvas.put(page.text, y, "Asking " + store + " for " + look::fit(picker.query, 50), Ink::Text, true);
      canvas.put(page.text, y + 1, to_string(done) + " of " + to_string(total) + " answers, " + to_string(seconds) + " s", Ink::Muted);
    } else if (!kept.empty()) {
      canvas.put(page.text, y, "You chose " + look::fit(kept, 60), Ink::Text, true);
      canvas.put(page.text, y + 1, "Press / if you want to look for another one.", Ink::Muted);
    } else {
      canvas.put(page.text, y, connected ? look::fit(picker.status, 86) : store + " isn't connected yet", Ink::Text, true);
      canvas.put(page.text, y + 1, connected ? "Try other words with /, or another store with v." : "Connect it once, or press v for another store.", Ink::Muted);
    }
    vector<look::Button> first;
    if (kept.empty() && !connected && !searching) first.push_back({"Connect " + store, "Enter", look::ButtonKind::Main});
    if (!kept.empty() && !searching) first.push_back({"Keep it", "Enter", look::ButtonKind::Main});
    waysOut(page.text, y + 3, first);
    return;
  }

  look::Flow flow;
  const int lead = page.small ? 0 : 1;
  bool warned = false;
  for (size_t at = 0; at < picker.entries.size(); ++at) {
    const auto& entry = picker.entries[at];
    const auto& candidate = entry.candidate;
    if (!entry.fits && !warned) {
      warned = true;
      if (at > 0) flow.gap(1);
      flow.addHeading(lead, [&page](int y) {
        page.canvas.put(page.text, y, "These may not fit, so check them before you order", Ink::Warn, true);
      });
    }
    const auto head = [&page, &candidate, quantity = picker.quantity](int y, bool here) {
      auto& grid = page.canvas;
      grid.put(page.text, y, look::shortNumber(candidate.manufacturerPartNumber, 23), Ink::Text, true);
      grid.put(page.text + 25, y, look::fit(candidate.manufacturer, 14), here ? Ink::Text : Ink::Second);
      grid.put(page.text + 41, y, look::fit(bom_page::pickerDetails(candidate), 32), here ? Ink::Text : Ink::Second);
      grid.putRight(page.right, y, priceText(candidate, quantity), Ink::Text, here);
    };
    if (at != picker.selection) {
      const string id = "answer." + to_string(at);
      flow.add(1 + lead, [&page, head, id, self, at](int y) {
        if (page.canvas.hovered(id)) page.canvas.fill(page.left, y, look::kColumnWidth, 1, Ink::Panel);
        head(y, false);
        page.canvas.click(page.left, y, look::kColumnWidth, 1, id, [self, at] {
          self->projects_.picker.selection = at;
          self->dirty_ = true;
        });
      }, true);
      continue;
    }
    const bool old = candidateEndOfLife(candidate);
    const int height = (page.small ? 6 : 9) + (old ? 1 : 0);
    if (at > 0) flow.gap(lead);
    flow.cursorInNext(0, height - 1);
    flow.add(height, [&, head, height, old, lead](int y) {
      page.opened(y, height);
      auto& grid = page.canvas;
      int row = y + lead;
      head(row, true);
      row += 1 + lead;
      const auto fact = [&](const string& name, const string& words, Ink ink) {
        grid.put(page.text, row, name, Ink::Muted);
        grid.put(page.text + 25, row, look::fit(words, 60), ink);
        ++row;
      };
      fact("Fits", entry.fits ? "Yes, it has what the board asks for" : "Not sure, so check it first", entry.fits ? Ink::Good : Ink::Warn);
      if (old) fact("End of life", "The maker has stopped making it", Ink::Warn);
      fact("In the store", voiceCount(static_cast<int>(min<uint64_t>(vendorCandidateStock(candidate), INT_MAX)), "piece", "pieces"), Ink::Text);
      const auto cost = vendorCandidateCost(candidate, picker.quantity);
      if (cost.has_value()) {
        fact("You order", voiceCount(static_cast<int>(min<uint64_t>(cost->orderQuantity, INT_MAX)), "piece", "pieces") +
                              (cost->extra > 0 ? ", " + to_string(cost->extra) + " more than you need" : string()), Ink::Text);
      }
      waysOut(page.text, y + height - 1 - lead, {{"Choose", "Enter", look::ButtonKind::Main}});
    });
    flow.gap(lead);
  }
  int scroll = 0;
  const int below = flow.draw(page, page.top, footer - 2, scroll);
  const auto note = bomPickerStoreNote(picker.store);
  canvas.put(page.text, footer, look::fit(note.empty() ? picker.status : note, 76), note.empty() ? Ink::Muted : Ink::Warn);
  if (below > 0) canvas.putRight(page.right, footer, to_string(below) + " more", Ink::Dim);
}

void App::drawLookOwnPart(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto& buying = look_.buying;
  const auto index = bomMatchIndex(buying.lineKey);
  if (index == string::npos) return;
  const auto& match = projects_.analysis.matches[index];
  const auto& line = projects_.analysis.lines[match.lineIndex];
  const auto parts = lookOwnParts();
  about.text = buying.words;
  about.hint = "Search your parts";
  about.typing = true;
  about.keys = {{"Up/Down", "choose"}, {"Enter", "use it"}, {"Esc", "back"}};

  canvas.put(page.text, page.top, "Which of your parts is the " + look::fit(lineWords(line), 40) + "?", Ink::Text, true);
  canvas.putRight(page.right, page.top, "need " + to_string(match.needed), Ink::Muted);
  const int footer = page.bottom;
  const int top = page.top + (page.small ? 1 : 2);
  if (parts.empty()) {
    canvas.put(page.text, top, "Nothing found. Try other words.", Ink::Muted);
    return;
  }
  const int rows = footer - 1 - top;
  const int count = static_cast<int>(parts.size());
  const int cursor = min(static_cast<int>(buying.cursor), count - 1);
  const int from = clamp(cursor - rows + 2, 0, max(0, count - rows));
  for (int row = 0; row < rows && from + row < count; ++row) {
    const auto at = static_cast<size_t>(from + row);
    look::partRow(page, top + row, lookRow(parts[at]), from + row == cursor ? look::RowLook::Chosen : look::RowLook::Plain, false);
    canvas.click(page.left, top + row, look::kColumnWidth, 1, "own." + to_string(at), [self, at] {
      self->look_.buying.cursor = at;
      self->dirty_ = true;
    });
  }
  canvas.put(page.text, footer, "The board uses it from now on.", Ink::Muted);
  page.buttonsRight(footer, {{"Use it", "Enter", look::ButtonKind::Main}, {"Back", "Esc"}});
}

void App::drawLookOrder(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto rows = bomPurchasesIn(BomLineState::Chosen);
  const bool asking = look_.mode == NewLook::Mode::Buying;
  const auto soldOut = static_cast<int>(count_if(rows.begin(), rows.end(), [](const BomPurchase* row) { return !row->buyable(); }));
  const auto count = static_cast<int>(rows.size());
  about.text = "Order for " + activeBomProject()->name;
  about.searchable = false;
  about.note = voiceCount(count, "part", "parts");
  if (asking) about.keys = {{"y", "yes"}, {"x", "no"}};
  else about.keys = {{"Enter", "save a cart file"}, {"Up/Down", "choose"}, {"l", "open its page"}, {"x", "not this one"}, {"f", "ordered"}, {"Esc", "back"}};

  const int lead = page.small ? 0 : 1;
  const int height = 4 + lead * 2;
  page.opened(page.top, height, asking ? Ink::Warn : Ink::Accent);
  const int first = page.top + lead;
  if (asking) {
    canvas.put(page.text, first, "Did you order " + string(count - soldOut == 1 ? "this part" : "these " + to_string(count - soldOut) + " parts") + "?", Ink::Text, true);
    canvas.put(page.text, first + 1, soldOut > 0 ? "What is sold out stays on the list." : "They wait under \"On the way\" until they arrive.", Ink::Muted);
    page.buttons(page.text, first + 3, {{"Yes, they are ordered", "y", look::ButtonKind::Main}, {"Not yet", "x"}});
  } else {
    canvas.put(page.text, first, voiceCount(count, "part", "parts") + (projects_.orderStores.empty() ? string() : " from " + projects_.orderStores), Ink::Text, true);
    canvas.putRight(page.right, first, projects_.orderCost, Ink::Text, true);
    canvas.put(page.text, first + 1, "Save a cart file and upload it in the store's cart, or open the parts one by one.", Ink::Muted);
    page.buttons(page.text, first + 3, {{"Save a cart file", "Enter", look::ButtonKind::Main}, {"I ordered them", "f"}});
  }

  const int top = page.top + height + 1;
  const int space = page.bottom - top + 1;
  const int cursor = min(static_cast<int>(projects_.orderSelection), count - 1);
  const int from = clamp(cursor - space + 2, 0, max(0, count - space));
  for (int each = 0; each < space && from + each < count; ++each) {
    const auto at = static_cast<size_t>(from + each);
    const auto& row = *rows[at];
    const auto& line = projects_.analysis.lines[projects_.analysis.matches[row.matchIndex].lineIndex];
    const int y = top + each;
    const bool here = from + each == cursor && !asking;
    const string id = "order." + to_string(at);
    if (here || canvas.hovered(id)) canvas.fill(page.left, y, look::kColumnWidth, 1, Ink::Panel);
    if (here) canvas.fill(page.left, y, 1, 1, Ink::Accent);
    canvas.put(page.text, y, look::shortNumber(line.designation, 10), Ink::Text, true);
    canvas.put(page.text + 11, y, look::shortNumber(packageFromFootprint(line.footprint), 11), Ink::Second);
    canvas.put(page.text + 23, y, look::shortNumber(row.part, 22), Ink::Second);
    canvas.put(page.text + 46, y, vendorDisplayName(row.provider), Ink::Second);
    if (projects_.orderOpened.count(row.lineKey) > 0) canvas.put(page.text + 55, y, "opened", Ink::Good);
    if (row.buyable()) canvas.putRight(page.right - 16, y, to_string(row.cost->orderQuantity) + " pcs", Ink::Text);
    canvas.putRight(page.right, y, look::fit(costText(row), 15), row.buyable() ? Ink::Text : Ink::Warn, row.buyable());
    if (!asking) {
      canvas.click(page.left, y, look::kColumnWidth, 1, id, [self, at] {
        self->projects_.orderSelection = at;
        self->dirty_ = true;
      });
    }
  }
}

void App::drawLookReceive(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto rows = bomPurchasesIn(BomLineState::Ordered);
  const bool counting = look_.mode == NewLook::Mode::Buying && look_.buying.asking == Asking::Arrived;
  const bool all = look_.mode == NewLook::Mode::Buying && look_.buying.asking == Asking::AllArrived;
  const auto count = static_cast<int>(rows.size());
  about.text = "On the way for " + activeBomProject()->name;
  about.searchable = false;
  about.note = voiceCount(count, "part", "parts");
  if (counting) about.keys = {{"0-9", "how many"}, {"Enter", "put them in stock"}, {"Esc", "cancel"}};
  else if (all) about.keys = {{"y", "yes"}, {"x", "no"}};
  else about.keys = {{"Enter", "it arrived"}, {"Up/Down", "choose"}, {"f", "everything arrived"}, {"Esc", "back"}};

  const int lead = page.small ? 0 : 1;
  int top = page.top;
  if (all) {
    page.opened(top, 4 + lead * 2, Ink::Warn);
    canvas.put(page.text, top + lead, "Put all " + to_string(count) + " parts into your stock?", Ink::Text, true);
    canvas.put(page.text, top + lead + 1, "They go to the places below, with the counts you ordered.", Ink::Muted);
    page.buttons(page.text, top + lead + 3, {{"Yes, all of it is here", "y", look::ButtonKind::Main}, {"No", "x"}});
    top += 5 + lead * 2;
  }
  look::Flow flow;
  const auto cursor = min(projects_.receiveSelection, rows.empty() ? 0 : rows.size() - 1);
  for (size_t at = 0; at < rows.size(); ++at) {
    const auto& row = *rows[at];
    const auto& line = projects_.analysis.lines[projects_.analysis.matches[row.matchIndex].lineIndex];
    const auto head = [&page, &row, &line](int y, bool here) {
      auto& grid = page.canvas;
      grid.put(page.text, y, look::shortNumber(line.designation, 10), Ink::Text, true);
      grid.put(page.text + 11, y, look::shortNumber(packageFromFootprint(line.footprint), 11), Ink::Second);
      grid.put(page.text + 23, y, look::shortNumber(row.part, 22), Ink::Second);
      grid.put(page.text + 46, y, vendorDisplayName(row.provider), Ink::Second);
      grid.put(page.text + 59, y, look::fit(row.goesTo, 18), here ? Ink::Text : Ink::Second);
      page.pieces(y, orderedPieces(row), Ink::Text);
    };
    if (at != cursor || all) {
      const string id = "arrives." + to_string(at);
      flow.add(1, [&page, head, id, self, at, all](int y) {
        if (page.canvas.hovered(id)) page.canvas.fill(page.left, y, look::kColumnWidth, 1, Ink::Panel);
        head(y, false);
        if (all) return;
        page.canvas.click(page.left, y, look::kColumnWidth, 1, id, [self, at] {
          self->projects_.receiveSelection = at;
          self->look_.mode = NewLook::Mode::Browse;
          self->dirty_ = true;
        });
      }, true);
      continue;
    }
    const int height = page.small ? 3 : 6;
    if (at > 0) flow.gap(lead);
    flow.cursorInNext(0, height - 1);
    flow.add(height, [this, &page, &row, head, height, counting, lead](int y) {
      page.opened(y, height);
      head(y + lead, true);
      page.canvas.put(page.text + 11, y + lead + 1, look::fit(row.stockPart, 76), Ink::Muted);
      const int last = y + height - 1 - lead;
      if (!counting) {
        page.buttons(page.text + 11, last, {{"It arrived", "Enter", look::ButtonKind::Main}, {"Everything arrived", "f"}});
        return;
      }
      page.canvas.put(page.text + 11, last, "How many?", Ink::Text, true);
      page.field(page.text + 21, last, 9, look_.buying.words, true);
      page.buttons(page.text + 32, last, {{"Put them in stock", "Enter", look::ButtonKind::Main}, {"Cancel", "Esc"}});
    });
    flow.gap(lead);
  }
  int scroll = 0;
  const int below = flow.draw(page, top, page.bottom - 1, scroll);
  if (below > 0) canvas.put(page.text, page.bottom, to_string(below) + " more", Ink::Dim);
}

void App::handleLookLinesKey(const KeyEvent& key) {
  const auto& matches = projects_.analysis.matches;
  if (matches.empty()) return;
  auto& at = projects_.splitSelection;
  at = min(at, matches.size() - 1);
  if (key.type == KeyType::Up && at > 0) --at;
  if (key.type == KeyType::Down && at + 1 < matches.size()) ++at;
  const auto& match = matches[at];
  const auto lineKey = bomLineKey(projects_.analysis.lines[match.lineIndex]);
  auto* project = activeBomProject();
  if (key.type == KeyType::Enter) {
    const auto state = bomLineState(match, lineKey, project->enrichment);
    if (state == BomLineState::InStock) {
      const auto itemId = match.chosenItemId();
      changePage(Page::Stock);
      selectLookPart(itemId, true);
    } else if (state == BomLineState::ToConfirm || state == BomLineState::ToChoose) {
      openBomOverview();
      look_.lineKey = lineKey;
      look_.candidate = 0;
    } else {
      openBomStep(state == BomLineState::Chosen ? 1 : 3, lineKey);
    }
  } else if (key.type == KeyType::Character && (key.ch == 'x' || key.ch == 'X') && project->overrides.erase(lineKey) > 0) {
    refreshBomAnalysis();
    if (saveBomProject(project->id)) lookSaid("Your answer for " + projects_.analysis.lines[projects_.analysis.matches[at].lineIndex].designation + " is gone", false);
  }
}

void App::drawLookLines(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto& analysis = projects_.analysis;
  const auto* project = activeBomProject();
  const int count = static_cast<int>(analysis.matches.size());
  about.text = "Every line of " + project->name;
  about.searchable = false;
  about.note = voiceCount(count, "line", "lines");
  const int cursor = min(static_cast<int>(projects_.splitSelection), count - 1);
  const bool answered = cursor >= 0 && project->overrides.count(bomLineKey(analysis.lines[analysis.matches[static_cast<size_t>(cursor)].lineIndex])) > 0;
  about.keys = {{"Up/Down", "choose"}, {"Enter", "go to it"}};
  if (answered) about.keys.push_back({"x", "take your answer back"});
  about.keys.push_back({"Esc", "back"});

  const int rows = page.bottom - page.top - (count > page.bottom - page.top + 1 ? 1 : 0) + 1;
  const int from = clamp(cursor - rows + 2, 0, max(0, count - rows));
  for (int row = 0; row < rows && from + row < count; ++row) {
    const auto at = static_cast<size_t>(from + row);
    const auto& match = analysis.matches[at];
    const auto& line = analysis.lines[match.lineIndex];
    const int y = page.top + row;
    const bool here = from + row == cursor;
    const string id = "every." + to_string(at);
    if (here || canvas.hovered(id)) canvas.fill(page.left, y, look::kColumnWidth, 1, Ink::Panel);
    if (here) canvas.fill(page.left, y, 1, 1, Ink::Accent);
    canvas.put(page.text, y, look::shortNumber(line.designation, 10), Ink::Text, true);
    canvas.put(page.text + 11, y, look::shortNumber(packageFromFootprint(line.footprint), 13), Ink::Second);
    canvas.put(page.text + 25, y, look::fit(joinedDesignators(line.designators), 24), Ink::Muted);
    string words;
    Ink ink = Ink::Second;
    const auto lineKey = bomLineKey(line);
    switch (bomLineState(match, lineKey, project->enrichment)) {
      case BomLineState::InStock: {
        const auto* item = store_.findById(match.chosenItemId());
        words = item == nullptr ? string("In stock") : look::placeText(*item, store_.racks());
        break;
      }
      case BomLineState::ToConfirm: words = "To confirm"; ink = Ink::Warn; break;
      case BomLineState::ToChoose: words = "To choose"; ink = Ink::Warn; break;
      case BomLineState::Chosen: words = "Chosen, not ordered"; break;
      case BomLineState::Ordered: words = "On the way"; break;
    }
    canvas.put(page.text + 51, y, look::fit(words, 26), ink);
    page.pieces(y, match.needed, Ink::Text);
    canvas.click(page.left, y, look::kColumnWidth, 1, id, [self, at] {
      self->projects_.splitSelection = at;
      self->dirty_ = true;
    });
  }
  if (from + rows < count) canvas.put(page.text, page.bottom, to_string(count - from - rows) + " more", Ink::Dim);
}

void App::drawLookBuying(look::PageCanvas& page, look::FrameText& about) const {
  if (look_.mode == NewLook::Mode::Buying && look_.buying.asking == Asking::Own) drawLookOwnPart(page, about);
  else if (projects_.view == BomView::Choose) drawLookChoose(page, about);
  else if (projects_.view == BomView::Order) drawLookOrder(page, about);
  else if (projects_.view == BomView::Receive) drawLookReceive(page, about);
  else drawLookLines(page, about);
}

}  // namespace inventatory
