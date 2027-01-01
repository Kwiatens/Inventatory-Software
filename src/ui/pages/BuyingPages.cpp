// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// What a project still needs: choosing a part to buy, saying that you have it, ordering, receiving, and all lines.

#include "App.h"

#include "core/inventory/VendorProvider.h"
#include "core/parts/DecimalParse.h"
#include "core/text/Voice.h"
#include "import/bom/BomImport.h"
#include "ui/shared/NumericPrompt.h"

#include <algorithm>
#include <chrono>
#include <climits>

namespace inventatory {

using namespace std;
using look::Ink;
using Asking = PageState::Buying::Asking;

namespace {

// The parameters that tell parts in a picker apart, joined: "1 uF  0603  X7R  16V".
string pickerDetails(const VendorCandidate& candidate) {
  string text;
  for (const char* label :
       {"Resistance", "Capacitance", "Inductance", "Frequency", "Color", "Current Rating (Amps)", "Number of Positions",
        "Package / Case", "Tolerance", "Temperature Coefficient", "Voltage - Rated"}) {
    auto value = trim(vendorParameter(candidate, label));
    if (value.empty() || value == "-") continue;
    // "0805 (2012 Metric)" reads as "0805": the metric code only repeats the size.
    if (string(label) == "Package / Case") {
      if (const auto metric = value.find(" (");
          metric != string::npos && value.find("Metric)", metric) != string::npos) {
        value.erase(metric);
      }
    }
    text += (text.empty() ? "" : "  ") + value;
  }
  return text.empty() ? candidate.description : text;
}

string joinedDesignators(const vector<string>& designators) {
  string text;
  for (const auto& each : designators) text += (text.empty() ? "" : " ") + each;
  return text;
}

string lineWords(const BomLine& line) {
  const auto package = packageFromFootprint(line.footprint);
  // A module has its own name as the package.
  return toLower(package).find(toLower(line.designation)) != string::npos ? package
                                                                          : trim(line.designation + " " + package);
}

const char* settingOf(const string& provider) {
  return provider == kVendorProviderDigiKey ? "digikey" : provider == kVendorProviderTme ? "tme" : "mouser";
}

string priceText(const VendorCandidate& candidate, uint64_t quantity) {
  const auto cost = vendorCandidateCost(candidate, quantity);
  if (!cost.has_value() || candidate.offers.empty()) return {};
  return formatMicros(cost->totalMicros) + " " + candidate.offers.front().currency;
}

void answerHead(look::PageCanvas& page, int y, const VendorCandidate& candidate, uint64_t quantity, bool open) {
  auto& canvas = page.canvas;
  canvas.put(page.text, y, look::shortNumber(candidate.manufacturerPartNumber, 23), Ink::Text, true);
  canvas.put(page.text + 25, y, look::fit(candidate.manufacturer, 14), open ? Ink::Text : Ink::Second);
  canvas.put(page.text + 41, y, look::fit(pickerDetails(candidate), 32), open ? Ink::Text : Ink::Second);
  canvas.putRight(page.right, y, priceText(candidate, quantity), Ink::Text, open);
}

string costText(const BomPurchase& row) {
  if (!row.buyable()) return "Sold out";
  // Mouser's prices are only known until the app closes.
  return row.cost->priced ? formatMicros(row.cost->totalMicros) + " " + row.offer->currency
                          : "See " + vendorDisplayName(row.provider);
}

int orderedPieces(const BomPurchase& row) {
  return static_cast<int>(min<uint64_t>(row.order.has_value() ? row.order->quantity : row.toBuy, INT_MAX));
}

}  // namespace

bool App::buyingPage() const {
  if (page_ != Page::Projects || !projects_.analysisValid || activeBomProject() == nullptr) return false;
  switch (projects_.view) {
    case BomView::Choose:
    case BomView::Order:
    case BomView::Receive:
    case BomView::Lines: return true;
    default: return false;
  }
}

bool App::storeConnected(const string& provider) const {
  if (provider == kVendorProviderDigiKey) return digiKeyReady();
  if (provider == kVendorProviderTme) return settings_.tmeEnabled && hasStoredTmeToken_ && hasStoredTmeSecret_;
  return settings_.mouserEnabled && (hasStoredMouserKey_ || mouserKeyFromEnvironment_);
}

bool App::anyStoreConnected() const {
  return storeConnected(kVendorProviderDigiKey) || storeConnected(kVendorProviderTme) ||
         storeConnected(kVendorProviderMouser);
}

void App::askBuying(Asking question) {
  ui_.buying = {};
  ui_.buying.asking = question;
  ui_.mode = PageState::Mode::Buying;
  ui_.lineChosen = false;
  message_.clear();
  dirty_ = true;
}

void App::beginOwnPart(const string& lineKey) {
  const auto index = bomMatchIndex(lineKey);
  if (index == string::npos || store_.items().empty()) return;
  askBuying(Asking::Own);
  ui_.buying.lineKey = lineKey;
  // The value finds what is close to it. A name that finds nothing would only be in the way.
  ui_.buying.words = projects_.analysis.lines[projects_.analysis.matches[index].lineIndex].designation;
  if (ownParts().empty()) ui_.buying.words.clear();
  ui_.lineChosen = true;
}

vector<size_t> App::ownParts() const {
  const auto found = findParts(trim(ui_.buying.words));
  auto parts = found.parts;
  parts.insert(parts.end(), found.closeTo.begin(), found.closeTo.end());
  return parts;
}

// The chosen one of ownParts(). A scan can change their order.
size_t App::ownPartAt(const vector<size_t>& parts) const {
  const auto found = find_if(parts.begin(), parts.end(),
                             [&](size_t index) { return store_.items()[index].id == ui_.buying.partId; });
  return found == parts.end() ? 0 : static_cast<size_t>(found - parts.begin());
}

void App::useOwnPart() {
  const auto parts = ownParts();
  auto* project = activeBomProject();
  const auto index = bomMatchIndex(ui_.buying.lineKey);
  if (parts.empty() || project == nullptr || index == string::npos) return;
  const auto& item = store_.items()[parts[ownPartAt(parts)]];
  const auto name = look::partFacts(item).name();
  const auto& bomLine = projects_.analysis.lines[projects_.analysis.matches[index].lineIndex];
  const auto line = bomLine.designation;
  const auto asked = bomLineRatings(bomLine);
  const auto has = itemRatings(item);
  if (compareRatings(asked, has) == RatingFit::VoltageTooLow) {
    setMessage("The design says part should be " + formatClassicDecimal(*asked.volts, 4) + "V rated, but this one is " +
                   formatClassicDecimal(*has.volts, 4) + "V",
               6, UiMessageSeverity::Warning);
    return;
  }
  project->overrides[ui_.buying.lineKey] = encodeBomConfirmation({item.id, bomItemFingerprint(item)});
  projects_.suggestions.erase(ui_.buying.lineKey);
  ui_.mode = PageState::Mode::Browse;
  ui_.buying = {};
  const bool saved = saveBomProject(project->id);
  openBomOverview();
  if (saved) sayDone(name + " is used for " + line, false);
  else setMessage("The answer isn't saved yet. Press R to try again", 6, UiMessageSeverity::Error);
}

// The order that is being counted. A scan can give the project what it needs, and then its row is gone.
optional<size_t> App::arrivingRow() const {
  const auto rows = bomPurchasesIn(BomLineState::Ordered);
  const auto found = find_if(rows.begin(), rows.end(),
                             [&](const BomPurchase* row) { return row->lineKey == ui_.buying.lineKey; });
  return found == rows.end() ? nullopt : optional<size_t>(found - rows.begin());
}

// If the bag was scanned, its pieces are in stock already, and its row would only add them again.
void App::refreshWaitingOrders() {
  const auto before = bomPurchasesIn(BomLineState::Ordered);
  const auto chosen = projects_.receiveSelection < before.size() ? before[projects_.receiveSelection]->lineKey
                                                                 : string();
  refreshBomAnalysis();
  const auto rows = bomPurchasesIn(BomLineState::Ordered);
  const auto found = find_if(rows.begin(), rows.end(), [&](const BomPurchase* row) { return row->lineKey == chosen; });
  if (found != rows.end()) projects_.receiveSelection = static_cast<size_t>(found - rows.begin());
  else if (projects_.receiveSelection >= rows.size()) projects_.receiveSelection = rows.empty() ? 0 : rows.size() - 1;
  if (rows.empty() && ui_.mode != PageState::Mode::Buying) openBomOverview();
}

void App::receiveOrder() {
  auto& buying = ui_.buying;
  const int pieces = buying.words.empty() ? 0 : stoi(buying.words);
  if (pieces <= 0) {
    buying.problem = "Type how many came";
    return;
  }
  const auto row = arrivingRow();
  const auto lineKey = buying.lineKey;
  ui_.mode = PageState::Mode::Browse;
  buying = {};
  if (!row.has_value()) {
    if (bomPurchasesIn(BomLineState::Ordered).empty()) openBomOverview();
    setMessage("That order isn't waiting any more, so nothing was added", 6, UiMessageSeverity::Warning);
    return;
  }
  projects_.receiveSelection = *row;
  const auto where = receiveBomOrder(lineKey, pieces);
  if (where.has_value()) sayReceived(voiceCount(pieces, "piece", "pieces"), *where);
}

void App::sayReceived(const string& what, const string& where) {
  message_.clear();
  sayDone("Received " + what);
  if (!where.empty()) setMessage(where, 12, UiMessageSeverity::Success);
}

void App::handleBuyingAnswer(const KeyEvent& key) {
  auto& buying = ui_.buying;
  dirty_ = true;
  const bool yes = key.type == KeyType::Character && (key.ch == 'y' || key.ch == 'Y');
  const bool no = key.type == KeyType::Escape || (key.type == KeyType::Character && (key.ch == 'x' || key.ch == 'X'));
  if (key.type == KeyType::Escape) {
    ui_.mode = PageState::Mode::Browse;
    buying = {};
    return;
  }
  switch (buying.asking) {
    case Asking::Words:
      if (key.type == KeyType::Enter) {
        const auto words = buying.words;
        ui_.mode = PageState::Mode::Browse;
        buying = {};
        searchBomPartPicker(words);
      } else {
        handleLine(key, buying.words);
      }
      return;
    case Asking::Own: {
      const auto parts = ownParts();
      const auto at = ownPartAt(parts);
      if (key.type == KeyType::Down && at + 1 < parts.size()) buying.partId = store_.items()[parts[at + 1]].id;
      else if (key.type == KeyType::Up && at > 0) buying.partId = store_.items()[parts[at - 1]].id;
      else if (key.type == KeyType::Enter) useOwnPart();
      else if (handleLine(key, buying.words)) buying.partId.clear();
      return;
    }
    case Asking::Arrived:
      buying.problem.clear();
      if (key.type == KeyType::Enter) receiveOrder();
      else if (key.type == KeyType::Backspace) numeric_prompt::applyBackspace(buying.words, buying.untouched);
      else if (key.type == KeyType::Character) numeric_prompt::applyDigit(buying.words, key.ch, buying.untouched, 6U);
      return;
    case Asking::Ordered:
      if (!yes && !no) return;
      ui_.mode = PageState::Mode::Browse;
      buying = {};
      if (yes) markBomOrdered(true);
      return;
    case Asking::NotOrdered: {
      if (!yes && !no) return;
      const auto line = buying.lineKey;
      ui_.mode = PageState::Mode::Browse;
      buying = {};
      if (yes) dropOrder(line);
      return;
    }
    case Asking::AllArrived: {
      if (!yes && !no) return;
      ui_.mode = PageState::Mode::Browse;
      buying = {};
      if (!yes) return;
      const auto parts = static_cast<int>(bomPurchasesIn(BomLineState::Ordered).size());
      if (parts == 0) {
        openBomOverview();
        setMessage("Nothing is on the way any more, so nothing was added", 6, UiMessageSeverity::Warning);
        return;
      }
      const auto where = receiveAllBomOrders();
      if (where.has_value()) sayReceived(voiceCount(parts, "part", "parts"), *where);
      return;
    }
    case Asking::None: ui_.mode = PageState::Mode::Browse; return;
  }
}

void App::handleBuyingKey(const KeyEvent& key) {
  const char ch = key.type == KeyType::Character ? static_cast<char>(asciiToLower(static_cast<unsigned char>(key.ch)))
                                                 : '\0';
  if (key.type == KeyType::Escape) {
    openBomOverview();
    return;
  }
  if (projects_.view == BomView::Lines) {
    handleLinesKey(key);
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
        if (index == string::npos || bomLineState(projects_.analysis.matches[index], projects_.picker.lineKey,
                                                  project->enrichment) != BomLineState::Chosen)
          break;
        advanceBomStep(false);
      }
      if (messageSeverity_ == UiMessageSeverity::Error) return;
      if (found) sayDone("Chose a part for " + name, false);
      else message_.clear();
    };
    if (key.type == KeyType::Enter) {
      const auto* project = activeBomProject();
      const auto found = project->enrichment.find(lineKey);
      const bool kept = found != project->enrichment.end() && bomEnrichmentChosen(found->second);
      if (!projects_.picker.entries.empty() || (kept && !bomPickerFuture_.valid())) {
        leave(true);
      } else if (!bomPickerFuture_.valid() && !storeConnected(projects_.picker.store)) {
        const string setting = settingOf(projects_.picker.store);
        openSettings("digikey");
        openSettingRow(setting);
      }
    } else if (ch == 's') {
      leave(false);
    } else if (ch == 'i') {
      beginOwnPart(lineKey);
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
    else if (ch == 'x') dropChoice();
    else if (ch == 'f') {
      const auto chosen = bomPurchasesIn(BomLineState::Chosen);
      if (any_of(chosen.begin(), chosen.end(), [](const BomPurchase* row) { return row->buyable(); }))
        askBuying(Asking::Ordered);
      else setMessage("All of it is sold out. Press x on a part to choose another one", 6, UiMessageSeverity::Warning);
    }
    return;
  }
  const auto rows = bomPurchasesIn(BomLineState::Ordered);
  if (rows.empty()) return;
  if (key.type == KeyType::Enter) {
    const auto& row = *rows[min(projects_.receiveSelection, rows.size() - 1)];
    askBuying(Asking::Arrived);
    ui_.buying.lineKey = row.lineKey;
    ui_.buying.words = to_string(orderedPieces(row));
    ui_.buying.untouched = true;
  } else if (ch == 'f') {
    askBuying(Asking::AllArrived);
  } else if (ch == 'x') {
    const auto lineKey = rows[min(projects_.receiveSelection, rows.size() - 1)]->lineKey;
    askBuying(Asking::NotOrdered);
    ui_.buying.lineKey = lineKey;
  }
}

// It wasn't ordered after all. The part stays chosen, ready to order.
void App::dropOrder(const string& lineKey) {
  const auto index = bomMatchIndex(lineKey);
  auto* project = activeBomProject();
  if (index == string::npos || project == nullptr) return;
  const auto name = projects_.analysis.lines[projects_.analysis.matches[index].lineIndex].designation;
  if (project->enrichment.erase(bomOrderKey(lineKey)) == 0) return;
  refreshBomProgress();
  const bool saved = saveBomProject(project->id);
  if (bomPurchasesIn(BomLineState::Ordered).empty()) openBomOverview();
  if (saved) sayDone(name + " is back in the parts to order", false);
  else setMessage("The answer isn't saved yet. Press R to try again", 6, UiMessageSeverity::Error);
}

// The line goes back to the parts that still need a choice.
void App::dropChoice() {
  const auto rows = bomPurchasesIn(BomLineState::Chosen);
  auto* project = activeBomProject();
  if (rows.empty() || project == nullptr) return;
  const auto& row = *rows[min(projects_.orderSelection, rows.size() - 1)];
  const auto name = projects_.analysis.lines[projects_.analysis.matches[row.matchIndex].lineIndex].designation;
  project->enrichment.erase(string(row.lineKey));
  refreshBomProgress();
  const bool saved = saveBomProject(project->id);
  if (bomPurchasesIn(BomLineState::Chosen).empty()) openBomOverview();
  if (saved) sayDone(name + " needs a new choice", false);
}

vector<look::KeyHint> App::chooseKeys(const string& store, bool keeps) const {
  const auto& picker = projects_.picker;
  if (ui_.mode == PageState::Mode::Buying && ui_.buying.asking == Asking::Words)
    return {{"Enter", "search"}, {"Esc", "cancel"}};
  vector<look::KeyHint> keys;
  if (!picker.entries.empty()) keys = {{"Enter", "choose"}, {"Up/Down", "compare"}, {"l", "see it at " + store}};
  else if (keeps && !bomPickerFuture_.valid()) keys = {{"Enter", "keep it"}};
  keys.push_back({"/", "other words"});
  keys.push_back({"v", "other store"});
  keys.push_back({"Esc", "back"});
  return keys;
}

// The buttons for a line that isn't bought now stand behind `first`.
void App::drawWaysOut(look::PageCanvas& page, int y, vector<look::Button> first) const {
  if (!store_.items().empty()) first.push_back({"I have this one", "i"});
  first.push_back({"Later", "s"});
  page.buttons(page.text, y, first);
}

void App::drawChoose(look::PageCanvas& page, look::FrameText& about) const {
  const auto& picker = projects_.picker;
  const auto index = bomMatchIndex(picker.lineKey);
  if (index == string::npos) return;
  const auto& line = projects_.analysis.lines[projects_.analysis.matches[index].lineIndex];
  const auto store = vendorDisplayName(picker.store);
  const bool typing = ui_.mode == PageState::Mode::Buying && ui_.buying.asking == Asking::Words;
  const auto& enrichment = activeBomProject()->enrichment;
  const auto stored = enrichment.find(picker.lineKey);
  const string kept = stored != enrichment.end() && bomEnrichmentChosen(stored->second)
                          ? bomEnrichmentPart(stored->second)
                          : string();

  about.text = typing ? ui_.buying.words : "Choosing " + lineWords(line);
  about.typing = typing;
  about.chosen = typing && ui_.lineChosen;
  about.hint = "Other words for " + store + ", like " + look::fit(picker.query, 30);
  about.searchable = typing;
  about.note = typing ? string()
                      : look::fit("Need " + to_string(picker.quantity) + ", for " + joinedDesignators(line.designators),
                                  40);
  about.keys = chooseKeys(store, !kept.empty());
  if (picker.entries.empty()) {
    drawNoAnswers(page, store, kept);
    return;
  }

  look::Flow flow;
  const int lead = page.small ? 0 : 1;
  bool warned = false;
  for (size_t at = 0; at < picker.entries.size(); ++at) {
    if (!picker.entries[at].fits && !warned) {
      warned = true;
      if (at > 0) flow.gap(1);
      flow.addHeading(lead, [&page](int y) {
        page.canvas.put(page.text, y, "These may not fit, so check them before you order", Ink::Warn, true);
      });
    }
    if (at != picker.selection) {
      flow.add(1 + lead, [this, &page, at](int y) { drawClosedAnswer(page, y, at); }, true);
      continue;
    }
    const int height = (page.small ? 6 : 9) + (candidateEndOfLife(picker.entries[at].candidate) ? 1 : 0);
    if (at > 0) flow.gap(lead);
    flow.cursorInNext(0, height - 1);
    flow.add(height,
             [this, &page, &entry = picker.entries[at], height](int y) { drawOpenAnswer(page, y, height, entry); });
    flow.gap(lead);
  }
  int scroll = 0;
  const int below = flow.draw(page, page.top, page.bottom - 2, scroll);
  const auto note = bomPickerStoreNote(picker.store);
  page.canvas.put(page.text, page.bottom, look::fit(note.empty() ? picker.status : note, 76),
                  note.empty() ? Ink::Muted : Ink::Warn);
  if (below > 0) page.canvas.putRight(page.right, page.bottom, to_string(below) + " more", Ink::Dim);
}

// While the store is asked, when it has nothing, and when the line has its part already (`kept`).
void App::drawNoAnswers(look::PageCanvas& page, const string& store, const string& kept) const {
  auto& canvas = page.canvas;
  const auto& picker = projects_.picker;
  const bool searching = bomPickerFuture_.valid();
  const bool connected = storeConnected(picker.store);
  const int y = page.top + 1;
  page.opened(page.top, 6, picker.statusWarns && !searching ? Ink::Warn : Ink::Accent);
  vector<look::Button> first;
  if (searching) {
    const auto done = picker.progress ? picker.progress->done.load() : size_t{0};
    const auto total = picker.progress ? picker.progress->total.load() : size_t{0};
    const auto seconds =
        chrono::duration_cast<chrono::seconds>(chrono::steady_clock::now() - picker.searchStarted).count();
    canvas.put(page.text, y, "Asking " + store + " for " + look::fit(picker.query, 50), Ink::Text, true);
    canvas.put(page.text, y + 1, to_string(done) + " of " + to_string(total) + " answers, " + to_string(seconds) + " s",
               Ink::Muted);
  } else if (!kept.empty()) {
    canvas.put(page.text, y, "You chose " + look::fit(kept, 60), Ink::Text, true);
    canvas.put(page.text, y + 1, "Press / if you want to look for another one.", Ink::Muted);
    first.push_back({"Keep it", "Enter", look::ButtonKind::Main});
  } else if (connected) {
    canvas.put(page.text, y, look::fit(picker.status, 86), Ink::Text, true);
    canvas.put(page.text, y + 1, "Try other words with /, or another store with v.", Ink::Muted);
  } else {
    canvas.put(page.text, y, store + " isn't connected yet", Ink::Text, true);
    canvas.put(page.text, y + 1, "Connect it once, or press v for another store.", Ink::Muted);
    first.push_back({"Connect " + store, "Enter", look::ButtonKind::Main});
  }
  drawWaysOut(page, y + 3, move(first));
}

void App::drawClosedAnswer(look::PageCanvas& page, int y, size_t index) const {
  auto* self = const_cast<App*>(this);
  const auto& picker = projects_.picker;
  const string id = "answer." + to_string(index);
  if (page.canvas.hovered(id)) page.canvas.fill(page.left, y, look::kColumnWidth, 1, Ink::Panel);
  answerHead(page, y, picker.entries[index].candidate, picker.quantity, false);
  page.canvas.click(page.left, y, look::kColumnWidth, 1, id, [self, index] {
    self->projects_.picker.selection = index;
    self->dirty_ = true;
  });
}

void App::drawOpenAnswer(look::PageCanvas& page, int y, int height, const BomPickerEntry& entry) const {
  const auto quantity = projects_.picker.quantity;
  const auto& candidate = entry.candidate;
  const int lead = page.small ? 0 : 1;
  const auto pieces = [](uint64_t count) {
    return voiceCount(static_cast<int>(min<uint64_t>(count, INT_MAX)), "piece", "pieces");
  };
  page.opened(y, height);
  answerHead(page, y + lead, candidate, quantity, true);
  int row = y + lead + 1 + lead;
  const auto fact = [&](const string& name, const string& words, Ink ink) {
    page.canvas.put(page.text, row, name, Ink::Muted);
    page.canvas.put(page.text + 25, row, look::fit(words, 60), ink);
    ++row;
  };
  fact("Fits", entry.fits ? "Yes, it has what the board asks for" : "Not sure, so check it first",
       entry.fits ? Ink::Good : Ink::Warn);
  if (candidateEndOfLife(candidate)) fact("End of life", "The maker has stopped making it", Ink::Warn);
  fact("In the store", pieces(vendorCandidateStock(candidate)), Ink::Text);
  if (const auto cost = vendorCandidateCost(candidate, quantity)) {
    fact("You order",
         pieces(cost->orderQuantity) +
             (cost->extra > 0 ? ", " + to_string(cost->extra) + " more than you need" : string()),
         Ink::Text);
  }
  drawWaysOut(page, y + height - 1 - lead, {{"Choose", "Enter", look::ButtonKind::Main}});
}

void App::drawOwnPart(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto& buying = ui_.buying;
  const auto index = bomMatchIndex(buying.lineKey);
  if (index == string::npos) return;
  const auto& match = projects_.analysis.matches[index];
  const auto& line = projects_.analysis.lines[match.lineIndex];
  const auto parts = ownParts();
  about.text = buying.words;
  about.hint = "Search your parts";
  about.typing = true;
  about.keys = {{"Up/Down", "choose"}, {"Enter", "use it"}, {"Esc", "back"}};

  canvas.put(page.text, page.top, "Which of your parts is the " + look::fit(lineWords(line), 40) + "?", Ink::Text,
             true);
  canvas.putRight(page.right, page.top, "need " + to_string(match.needed), Ink::Muted);
  const int footer = page.bottom;
  const int top = page.top + (page.small ? 1 : 2);
  if (parts.empty()) {
    canvas.put(page.text, top, "Nothing found. Try other words.", Ink::Muted);
    return;
  }
  const int rows = footer - 1 - top;
  const int count = static_cast<int>(parts.size());
  const int cursor = static_cast<int>(ownPartAt(parts));
  const int from = clamp(cursor - rows + 2, 0, max(0, count - rows));
  for (int row = 0; row < rows && from + row < count; ++row) {
    const auto at = static_cast<size_t>(from + row);
    look::partRow(page, top + row, rowOf(parts[at]),
                  from + row == cursor ? look::RowLook::Chosen : look::RowLook::Plain, false);
    canvas.click(page.left, top + row, look::kColumnWidth, 1, "own." + to_string(at),
                 [self, id = store_.items()[parts[at]].id] {
                   self->ui_.buying.partId = id;
                   self->dirty_ = true;
                 });
  }
  canvas.put(page.text, footer, "The board uses it from now on.", Ink::Muted);
  page.buttonsRight(footer, {{"Use it", "Enter", look::ButtonKind::Main}, {"Back", "Esc"}});
}

void App::drawOrder(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto rows = bomPurchasesIn(BomLineState::Chosen);
  const bool asking = ui_.mode == PageState::Mode::Buying;
  const auto soldOut = static_cast<int>(
      count_if(rows.begin(), rows.end(), [](const BomPurchase* row) { return !row->buyable(); }));
  const auto count = static_cast<int>(rows.size());
  about.text = "Order for " + activeBomProject()->name;
  about.searchable = false;
  about.note = voiceCount(count, "part", "parts");
  if (asking) about.keys = {{"y", "yes"}, {"x", "no"}};
  else
    about.keys = {{"Enter", "save a cart file"}, {"Up/Down", "choose"}, {"l", "open its page"},
                  {"x", "not this one"},         {"f", "ordered"},      {"Esc", "back"}};

  const int lead = page.small ? 0 : 1;
  const int height = 4 + lead * 2;
  page.opened(page.top, height, asking ? Ink::Warn : Ink::Accent);
  const int first = page.top + lead;
  if (asking) {
    canvas.put(page.text, first,
               "Did you order " +
                   string(count - soldOut == 1 ? "this part" : "these " + to_string(count - soldOut) + " parts") + "?",
               Ink::Text, true);
    canvas.put(page.text, first + 1,
               soldOut > 0 ? "What is sold out stays on the list."
                           : "They wait under \"On the way\" until they arrive.",
               Ink::Muted);
    page.buttons(page.text, first + 3, {{"Yes, they are ordered", "y", look::ButtonKind::Main}, {"Not yet", "x"}});
  } else {
    canvas.put(page.text, first,
               voiceCount(count, "part", "parts") +
                   (projects_.orderStores.empty() ? string() : " from " + projects_.orderStores),
               Ink::Text, true);
    canvas.putRight(page.right, first, projects_.orderCost, Ink::Text, true);
    canvas.put(page.text, first + 1,
               "Save a cart file and upload it in the store's cart, or open the parts one by one.", Ink::Muted);
    page.buttons(page.text, first + 3,
                 {{"Save a cart file", "Enter", look::ButtonKind::Main}, {"I ordered them", "f"}});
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

// A yellow question above the list. Returns the rows it takes.
int App::drawYesNo(look::PageCanvas& page, int top, const string& question, const string& more,
                   const string& yes) const {
  const int lead = page.small ? 0 : 1;
  page.opened(top, 4 + lead * 2, Ink::Warn);
  page.canvas.put(page.text, top + lead, question, Ink::Text, true);
  page.canvas.put(page.text, top + lead + 1, more, Ink::Muted);
  page.buttons(page.text, top + lead + 3, {{yes, "y", look::ButtonKind::Main}, {"No", "x"}});
  return 5 + lead * 2;
}

void App::drawReceive(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto rows = bomPurchasesIn(BomLineState::Ordered);
  const bool counting = ui_.mode == PageState::Mode::Buying && ui_.buying.asking == Asking::Arrived;
  const bool all = ui_.mode == PageState::Mode::Buying && ui_.buying.asking == Asking::AllArrived;
  const bool notOrdered = ui_.mode == PageState::Mode::Buying && ui_.buying.asking == Asking::NotOrdered;
  const auto count = static_cast<int>(rows.size());
  about.text = "On the way for " + activeBomProject()->name;
  about.searchable = false;
  about.note = voiceCount(count, "part", "parts");
  if (counting) about.keys = {{"0-9", "how many"}, {"Enter", "put them in stock"}, {"Esc", "cancel"}};
  else if (all || notOrdered) about.keys = {{"y", "yes"}, {"x", "no"}};
  else
    about.keys = {{"Enter", "it arrived"},
                  {"Up/Down", "choose"},
                  {"f", "everything arrived"},
                  {"x", "not ordered"},
                  {"Esc", "back"}};

  const int lead = page.small ? 0 : 1;
  int top = page.top;
  if (all) {
    top += drawYesNo(page, top,
                     count == 1 ? "Put this part into your stock?"
                                : "Put all " + to_string(count) + " parts into your stock?",
                     count == 1 ? "It goes to the slot below, with the count you ordered."
                                : "They go to the slots below, with the counts you ordered.",
                     "Yes, all of it is here");
  }
  if (notOrdered) {
    const auto index = bomMatchIndex(ui_.buying.lineKey);
    const auto name = index == string::npos
                          ? string()
                          : projects_.analysis.lines[projects_.analysis.matches[index].lineIndex].designation;
    top += drawYesNo(page, top, "You didn't order " + look::fit(name, 40) + "?",
                     "It goes back to the parts you still have to order.", "Yes, I didn't order it");
  }
  look::Flow flow;
  const auto cursor = counting ? arrivingRow().value_or(rows.size())
                               : min(projects_.receiveSelection, rows.empty() ? 0 : rows.size() - 1);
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
      flow.add(
          1,
          [&page, head, id, self, at, all](int y) {
            if (page.canvas.hovered(id)) page.canvas.fill(page.left, y, look::kColumnWidth, 1, Ink::Panel);
            head(y, false);
            if (all) return;
            page.canvas.click(page.left, y, look::kColumnWidth, 1, id, [self, at] {
              self->projects_.receiveSelection = at;
              self->ui_.mode = PageState::Mode::Browse;
              self->dirty_ = true;
            });
          },
          true);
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
        page.buttons(page.text + 11, last,
                     {{"It arrived", "Enter", look::ButtonKind::Main},
                      {"Everything arrived", "f"},
                      {"I didn't order it", "x"}});
        return;
      }
      page.canvas.put(page.text + 11, last, "How many?", Ink::Text, true);
      page.field(page.text + 21, last, 9, ui_.buying.words, true);
      if (!ui_.buying.problem.empty()) page.canvas.put(page.text + 32, last, ui_.buying.problem, Ink::Warn);
      else
        page.buttons(page.text + 32, last, {{"Put them in stock", "Enter", look::ButtonKind::Main}, {"Cancel", "Esc"}});
    });
    flow.gap(lead);
  }
  int scroll = 0;
  const int below = flow.draw(page, top, page.bottom - 1, scroll);
  if (below > 0) canvas.put(page.text, page.bottom, to_string(below) + " more", Ink::Dim);
}

void App::handleLinesKey(const KeyEvent& key) {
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
      selectPart(itemId, true);
    } else if (state == BomLineState::ToConfirm || state == BomLineState::ToChoose) {
      openBomOverview();
      ui_.lineKey = lineKey;
      ui_.candidateId.clear();
    } else {
      openBomStep(state == BomLineState::Chosen ? 1 : 3, lineKey);
    }
  } else if (key.type == KeyType::Character && (key.ch == 'x' || key.ch == 'X') &&
             project->overrides.erase(lineKey) > 0) {
    refreshBomAnalysis();
    if (saveBomProject(project->id))
      sayDone("Your answer for " + projects_.analysis.lines[projects_.analysis.matches[at].lineIndex].designation +
                  " is gone",
              false);
  }
}

void App::drawLines(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto& analysis = projects_.analysis;
  const auto* project = activeBomProject();
  const int count = static_cast<int>(analysis.matches.size());
  about.text = "Every line of " + project->name;
  about.searchable = false;
  about.note = voiceCount(count, "line", "lines");
  const int cursor = min(static_cast<int>(projects_.splitSelection), count - 1);
  const bool answered = cursor >= 0 &&
                        project->overrides.count(
                            bomLineKey(analysis.lines[analysis.matches[static_cast<size_t>(cursor)].lineIndex])) > 0;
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
      case BomLineState::ToConfirm:
        words = "To confirm";
        ink = Ink::Warn;
        break;
      case BomLineState::ToChoose:
        words = "To choose";
        ink = Ink::Warn;
        break;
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

void App::drawBuying(look::PageCanvas& page, look::FrameText& about) const {
  if (ui_.mode == PageState::Mode::Buying && ui_.buying.asking == Asking::Own) drawOwnPart(page, about);
  else if (projects_.view == BomView::Choose) drawChoose(page, about);
  else if (projects_.view == BomView::Order) drawOrder(page, about);
  else if (projects_.view == BomView::Receive) drawReceive(page, about);
  else drawLines(page, about);
}

}  // namespace inventatory
