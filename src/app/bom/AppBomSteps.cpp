// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The project page's steps: confirm stock matches, choose parts to buy, order them and
// receive them. Find in racks never waits for these; they only get the parts a full build still lacks.

#include "App.h"

#include "core/inventory/InventoryInternals.h"
#include "core/inventory/VendorProvider.h"
#include "core/storage/AtomicFile.h"
#include "core/transfer/CsvExport.h"
#include "core/vendor/VendorOfferStore.h"
#include "core/vendor/VendorPurchase.h"
#include "platform/system/Console.h"
#include "ui/shared/NumericPrompt.h"

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace inventatory {

using namespace std;

namespace {

constexpr size_t kLastStep = 3;

string lineName(const BomLine& line) { return trim(line.designation + "  " + packageFromFootprint(line.footprint)); }

bool namedStore(const string& value) {
  return value == kVendorProviderDigiKey || value == kVendorProviderTme || value == kVendorProviderMouser;
}

// "TME", "DigiKey and TME".
string storeList(const set<string>& providers) {
  vector<string> names;
  for (const auto& provider : providers) names.push_back(vendorDisplayName(provider));
  string text;
  for (size_t index = 0; index < names.size(); ++index) {
    text += (index == 0 ? "" : index + 1 == names.size() ? " and " : ", ") + names[index];
  }
  return text;
}

string joinedDesignators(const BomLine& line) {
  string text;
  for (const auto& designator : line.designators) text += (text.empty() ? "" : " ") + designator;
  return text;
}

// The same order as chooseBestOffer: an offer the maker still makes comes before an obsolete one, then the
// cheaper total wins.
bool orderBeats(const VendorOffer& offer, const OfferCost& cost, const VendorOffer& current,
                const OfferCost& currentCost) {
  if (offerIsObsolete(offer) != offerIsObsolete(current)) return !offerIsObsolete(offer);
  return cost.totalMicros < currentCost.totalMicros;
}

}  // namespace

size_t App::bomMatchIndex(const string& lineKey) const {
  if (!projects_.analysisValid) return string::npos;
  for (size_t index = 0; index < projects_.analysis.matches.size(); ++index) {
    if (bomLineKey(projects_.analysis.lines[projects_.analysis.matches[index].lineIndex]) == lineKey) return index;
  }
  return string::npos;
}

void App::refreshBomProgress() {
  projects_.progress = {};
  projects_.purchases.clear();
  projects_.orderCost.clear();
  projects_.orderStores.clear();
  const auto* project = activeBomProject();
  if (project == nullptr || !projects_.analysisValid) return;
  projects_.progress = bomProjectProgress(projects_.analysis, project->enrichment, store_);

  map<string, int64_t> totals;
  set<string> withoutPrice;
  set<string> stores;
  for (size_t index = 0; index < projects_.analysis.matches.size(); ++index) {
    const auto& match = projects_.analysis.matches[index];
    const auto key = bomLineKey(projects_.analysis.lines[match.lineIndex]);
    const auto state = bomLineState(match, key, project->enrichment);
    if (state == BomLineState::InStock || state == BomLineState::ToConfirm) continue;
    BomPurchase purchase;
    purchase.matchIndex = index;
    purchase.lineKey = key;
    purchase.state = state;
    purchase.toBuy = bomQuantityToBuy(match);
    if (state == BomLineState::Ordered) {
      purchase.order = bomLineOrder(project->enrichment, key);
      purchase.provider = purchase.order->provider;
      purchase.part = purchase.order->part;
    } else if (state == BomLineState::Chosen) {
      const auto& stored = project->enrichment.at(key);
      purchase.provider = bomEnrichmentProvider(stored);
      purchase.part = bomEnrichmentPart(stored);
    }
    if (!purchase.provider.empty() && !purchase.part.empty()) {
      const auto offers = knownOffers(purchase.provider, purchase.part);
      // The cheapest order that can be bought now, by the same rule the part was chosen with.
      for (const auto& offer : offers) {
        const auto needed = max<uint64_t>(1, purchase.toBuy);
        auto cost = orderableOffer(offer, needed);
        // Mouser's price is not saved, so after a restart the pieces are known and the price is not.
        if (purchase.provider == kVendorProviderMouser && offer.breaks.empty() && offer.orderable) cost = offerCost(offer, needed);
        if (!cost.has_value() || cost->orderQuantity == 0) continue;
        if (!purchase.cost.has_value() || orderBeats(offer, *cost, *purchase.offer, *purchase.cost)) {
          purchase.offer = offer;
          purchase.cost = cost;
        }
      }
      // An ordered part keeps its store number and page even once the store has sold out.
      if (!purchase.offer.has_value() && !offers.empty()) purchase.offer = offers.front();
    }
    if (state == BomLineState::Chosen) {
      stores.insert(purchase.provider);
      if (purchase.cost.has_value() && purchase.cost->priced) {
        totals[purchase.offer->currency] += purchase.cost->totalMicros;
      } else if (purchase.cost.has_value()) {
        withoutPrice.insert(vendorDisplayName(purchase.provider));
      }
    }
    projects_.purchases.push_back(move(purchase));
  }
  for (const auto& [currency, total] : totals) {
    projects_.orderCost += (projects_.orderCost.empty() ? "" : " + ") + formatMicros(total) + " " + currency;
  }
  if (!projects_.orderCost.empty()) {
    for (const auto& store : withoutPrice) projects_.orderCost += " + " + store;
  }
  projects_.orderStores = storeList(stores);

  // Where each ordered part will go, received in list order into a copy of stock so slots never collide.
  if (none_of(projects_.purchases.begin(), projects_.purchases.end(),
              [](const BomPurchase& purchase) { return purchase.state == BomLineState::Ordered; })) {
    return;
  }
  InventoryStore preview = store_;
  auto overrides = project->overrides;
  for (auto& purchase : projects_.purchases) {
    if (purchase.state != BomLineState::Ordered) continue;
    string itemId;
    const auto quantity = static_cast<int>(min<uint64_t>(purchase.order->quantity, numeric_limits<int>::max()));
    const auto place = applyBomReceipt(preview, overrides, purchase, quantity, &itemId);
    const auto* existing = store_.findById(itemId);
    const auto* received = preview.findById(itemId);
    purchase.stockPart = existing != nullptr ? "adds to " + existing->partName
                                             : "new: " + (received == nullptr ? string() : received->partName);
    purchase.goesTo = place.empty() ? string("No location") : place;
  }
}

void App::applyBomChoicesFromOtherProjects() {
  auto* project = activeBomProject();
  if (project == nullptr || !projects_.analysisValid) return;
  // A part the user chose for the same line in another project is the choice here too.
  bool reused = false;
  for (const auto& match : projects_.analysis.matches) {
    // A similar part in the stock is offered first. A choice made elsewhere would hide it.
    if (match.sufficient || (match.needsConfirmation() && match.check == BomCheckReason::SimilarNumber)) continue;
    const auto key = bomLineKey(projects_.analysis.lines[match.lineIndex]);
    const auto current = project->enrichment.find(key);
    if (current != project->enrichment.end() && bomEnrichmentChosen(current->second)) continue;
    if (const auto elsewhere = bomChosenElsewhere(bomProjects_, project->id, key); !elsewhere.empty()) {
      project->enrichment[key] = elsewhere;
      reused = true;
    }
  }
  if (reused) saveBomProject(project->id);
  refreshBomProgress();
}

void App::openBomOverview() {
  projects_.stepFromBrowse = false;
  closeBomPartPicker();
  projects_.orderConfirm = false;
  projects_.view = BomView::Overview;
  refreshBomAnalysis();  // a scan may have changed stock while the step was open
  dirty_ = true;
}

void App::openBomStep(size_t step, const string& atLineKey) {
  auto* project = activeBomProject();
  if (project == nullptr || !projects_.analysisValid) return;
  step = min(step, kLastStep);
  projects_.stepFromBrowse = false;
  projects_.overviewSelection = step;
  projects_.stepKeys.clear();
  projects_.stepPosition = 0;
  projects_.stepDone = 0;
  projects_.stepSkipped = 0;
  const auto positionAt = [&](const string& key) {
    const auto found = find(projects_.stepKeys.begin(), projects_.stepKeys.end(), key);
    if (found != projects_.stepKeys.end()) {
      projects_.stepPosition = static_cast<size_t>(distance(projects_.stepKeys.begin(), found));
    }
  };

  if (step == 0) {
    for (const auto& match : projects_.analysis.matches) {
      const auto key = bomLineKey(projects_.analysis.lines[match.lineIndex]);
      if (bomLineState(match, key, project->enrichment) == BomLineState::ToConfirm) projects_.stepKeys.push_back(key);
    }
    if (projects_.stepKeys.empty()) {
      setMessage("Nothing to confirm", 2);
      return;
    }
    positionAt(atLineKey);
    projects_.view = BomView::Confirm;
    showBomStepLine();
    return;
  }

  if (step == 1) {
    string firstToChoose;
    for (const auto& purchase : projects_.purchases) {
      if (purchase.state != BomLineState::ToChoose && purchase.state != BomLineState::Chosen) continue;
      projects_.stepKeys.push_back(purchase.lineKey);
      if (firstToChoose.empty() && purchase.state == BomLineState::ToChoose) firstToChoose = purchase.lineKey;
    }
    if (projects_.stepKeys.empty()) {
      setMessage("Nothing to buy: every part is in stock or ordered", 3);
      return;
    }
    positionAt(atLineKey.empty() ? firstToChoose : atLineKey);
    // The store this project buys from is kept once the user starts choosing.
    if (!namedStore(bomPreferredVendor(project->enrichment))) {
      project->enrichment[kBomPreferredVendorKey] = bomProjectStore();
      saveBomProject(project->id);
    }
    projects_.view = BomView::Choose;
    showBomStepLine();
    return;
  }

  const auto state = step == 2 ? BomLineState::Chosen : BomLineState::Ordered;
  const auto rows = bomPurchasesIn(state);
  if (rows.empty()) {
    setMessage(step == 2 ? "Nothing chosen to order. Choose parts to buy first." : "Nothing ordered yet", 3);
    return;
  }
  size_t selection = 0;
  for (size_t index = 0; index < rows.size(); ++index) {
    if (rows[index]->lineKey == atLineKey) selection = index;
  }
  if (step == 2) {
    projects_.orderSelection = selection;
    projects_.orderConfirm = false;
    projects_.view = BomView::Order;
  } else {
    projects_.receiveSelection = selection;
    projects_.view = BomView::Receive;
  }
  dirty_ = true;
}

void App::openBomLine(size_t matchIndex) {
  const auto* project = activeBomProject();
  if (project == nullptr || matchIndex >= projects_.analysis.matches.size()) return;
  const auto& match = projects_.analysis.matches[matchIndex];
  const auto& line = projects_.analysis.lines[match.lineIndex];
  const auto key = bomLineKey(line);
  switch (bomLineState(match, key, project->enrichment)) {
    case BomLineState::InStock: {
      const auto* item = store_.findById(match.chosenItemId());
      const auto place = item == nullptr ? string() : bomItemPlace(*item, store_.racks());
      setMessage(lineName(line) + " is in stock" + (place.empty() ? string(", with no location") : ": " + place), 3);
      return;
    }
    case BomLineState::ToConfirm: openBomStep(0, key); return;
    case BomLineState::ToChoose:
    case BomLineState::Chosen: openBomStep(1, key); return;
    case BomLineState::Ordered: openBomStep(3, key); return;
  }
}

void App::openFirstOpenBomStep() {
  const auto& progress = projects_.progress;
  if (progress.toConfirm > 0) return openBomStep(0);
  if (progress.toChoose > 0) return openBomStep(1);
  if (progress.chosen > 0) return openBomStep(2);
  if (progress.ordered > 0) return openBomStep(3);
  openBomOverview();
}

void App::requestBomFindInRacks() {
  if (!projects_.analysisValid) return;
  refreshBomAnalysis();
  // Starting with gaps is allowed, but never without saying what is left out and what can get it.
  if (projects_.progress.notCovered() > 0 && projects_.view != BomView::StartNotice) {
    closeBomPartPicker();
    projects_.view = BomView::StartNotice;
    dirty_ = true;
    return;
  }
  beginBomBuild();
  if (projects_.view != BomView::Build) openBomOverview();
}

vector<const BomPurchase*> App::bomPurchasesIn(BomLineState state) const {
  vector<const BomPurchase*> rows;
  for (const auto& purchase : projects_.purchases) {
    if (purchase.state == state) rows.push_back(&purchase);
  }
  return rows;
}

void App::moveBomViewSelection(int delta) {
  const auto clampMove = [delta](size_t& selection, size_t count) {
    if (count == 0) {
      selection = 0;
      return;
    }
    selection = static_cast<size_t>(clamp(static_cast<int>(min(selection, count - 1)) + delta, 0, static_cast<int>(count) - 1));
  };
  switch (projects_.view) {
    case BomView::Overview: clampMove(projects_.overviewSelection, kLastStep + 1); break;
    case BomView::Confirm: {
      const auto index = projects_.stepPosition < projects_.stepKeys.size() ? bomMatchIndex(projects_.stepKeys[projects_.stepPosition]) : string::npos;
      clampMove(projects_.confirmSelection,
                index == string::npos ? 0 : projects_.analysis.matches[index].candidates.size());
      break;
    }
    case BomView::Choose: moveBomPickerSelection(delta); return;
    case BomView::Browse: clampMove(projects_.browseSelection, projects_.stepKeys.size()); break;
    case BomView::Order: clampMove(projects_.orderSelection, bomPurchasesIn(BomLineState::Chosen).size()); break;
    case BomView::Receive: clampMove(projects_.receiveSelection, bomPurchasesIn(BomLineState::Ordered).size()); break;
    default: moveBomSelection(delta); return;
  }
  dirty_ = true;
}

void App::showBomStepLine() {
  const auto* project = activeBomProject();
  if (project == nullptr) return;
  // Lines answered elsewhere since the step opened are passed over.
  while (projects_.stepPosition < projects_.stepKeys.size()) {
    const auto index = bomMatchIndex(projects_.stepKeys[projects_.stepPosition]);
    if (index != string::npos) {
      const auto state = bomLineState(projects_.analysis.matches[index], projects_.stepKeys[projects_.stepPosition],
                                      project->enrichment);
      const bool belongs = projects_.view == BomView::Confirm
                               ? state == BomLineState::ToConfirm
                               : state == BomLineState::ToChoose || state == BomLineState::Chosen;
      if (belongs) break;
    }
    ++projects_.stepPosition;
  }
  if (projects_.stepPosition >= projects_.stepKeys.size()) {
    const bool confirming = projects_.view == BomView::Confirm;
    string summary = to_string(projects_.stepDone) + (confirming ? " answered" : " chosen");
    if (projects_.stepSkipped > 0) summary += ", " + to_string(projects_.stepSkipped) + " skipped";
    openBomOverview();
    projects_.overviewSelection = confirming ? 1 : 2;
    setMessage(summary, 3, UiMessageSeverity::Success);
    return;
  }

  const auto key = projects_.stepKeys[projects_.stepPosition];
  const auto& match = projects_.analysis.matches[bomMatchIndex(key)];
  const auto& line = projects_.analysis.lines[match.lineIndex];
  if (projects_.view == BomView::Confirm) {
    projects_.confirmSelection = match.chosen;
    dirty_ = true;
    return;
  }

  projects_.picker = {};
  projects_.picker.open = true;
  projects_.picker.projectId = project->id;
  projects_.picker.lineKey = key;
  projects_.picker.designation = lineName(line);
  projects_.picker.quantity = max<uint64_t>(1, bomQuantityToBuy(match));
  projects_.picker.store = bomProjectStore();
  projects_.picker.query = bomPickerQuery(line);
  dirty_ = true;
  if (!bomPickerSearchable(projects_.picker.store)) {
    projects_.picker.status = "Search is not available for " + vendorDisplayName(projects_.picker.store) + " yet. Press v to change the store.";
    projects_.picker.statusWarns = true;
    return;
  }
  // A chosen part is kept without a search, so stepping through spends no requests.
  if (bomLineState(match, key, project->enrichment) == BomLineState::Chosen) {
    projects_.picker.status = "Chosen: " + bomEnrichmentPart(project->enrichment.at(key)) +
                              ". Press Enter to keep it, or / to search for another part.";
    return;
  }
  startBomPartPickerSearch(line, "");
}

void App::openBomBrowse() {
  if (projects_.view != BomView::Confirm && projects_.view != BomView::Choose) return;
  if (projects_.stepKeys.empty()) return;
  projects_.browseReturn = projects_.view;
  projects_.browseSelection = min(projects_.stepPosition, projects_.stepKeys.size() - 1);
  projects_.view = BomView::Browse;
  dirty_ = true;
}

void App::pickBomBrowseLine(size_t position) {
  const auto* project = activeBomProject();
  if (project == nullptr || position >= projects_.stepKeys.size()) return;
  const auto index = bomMatchIndex(projects_.stepKeys[position]);
  if (index == string::npos) return;
  const auto state = bomLineState(projects_.analysis.matches[index], projects_.stepKeys[position], project->enrichment);
  const bool confirming = projects_.browseReturn == BomView::Confirm;
  const bool belongs = confirming ? state == BomLineState::ToConfirm
                                  : state == BomLineState::ToChoose || state == BomLineState::Chosen;
  if (!belongs) {
    setMessage("That part is already done", 2);
    return;
  }
  projects_.stepPosition = position;
  projects_.view = projects_.browseReturn;
  projects_.stepFromBrowse = true;
  showBomStepLine();
}

void App::advanceBomStep(bool done) {
  ++(done ? projects_.stepDone : projects_.stepSkipped);
  ++projects_.stepPosition;
  showBomStepLine();
}

void App::useBomConfirmCandidate() {
  auto* project = activeBomProject();
  if (project == nullptr || projects_.stepPosition >= projects_.stepKeys.size()) return;
  const auto key = projects_.stepKeys[projects_.stepPosition];
  const auto index = bomMatchIndex(key);
  if (index == string::npos) return;
  const auto& match = projects_.analysis.matches[index];
  if (projects_.confirmSelection >= match.candidates.size()) return;
  const auto* item = store_.findById(match.candidates[projects_.confirmSelection].itemId);
  if (item == nullptr) {
    setMessage("That stock part is gone. Choose again.", 3);
    refreshBomAnalysis();
    showBomStepLine();
    return;
  }
  const auto name = item->partName;
  const auto line = lineName(projects_.analysis.lines[match.lineIndex]);
  project->overrides[key] = encodeBomConfirmation({item->id, bomItemFingerprint(*item)});
  projects_.suggestions.erase(key);
  refreshBomAnalysis();
  const bool saved = saveBomProject(project->id);
  setMessage(saved ? name + " is used for " + line : "Confirmation changed in memory; press R to retry saving the project",
             saved ? 3 : 5, saved ? UiMessageSeverity::Success : UiMessageSeverity::Error);
  advanceBomStep(true);
}

void App::markBomLineNotInStock() {
  auto* project = activeBomProject();
  if (project == nullptr || projects_.stepPosition >= projects_.stepKeys.size()) return;
  const auto key = projects_.stepKeys[projects_.stepPosition];
  const auto index = bomMatchIndex(key);
  if (index == string::npos) return;
  const auto line = lineName(projects_.analysis.lines[projects_.analysis.matches[index].lineIndex]);
  project->overrides[key] = kBomNotInStock;
  projects_.suggestions.erase(key);
  refreshBomAnalysis();
  saveBomProject(project->id);
  setMessage(line + " goes to the parts to buy", 3);
  advanceBomStep(true);
}

string App::bomProjectStore() const {
  const auto* project = activeBomProject();
  if (project != nullptr) {
    const auto chosen = bomPreferredVendor(project->enrichment);
    if (namedStore(chosen)) return chosen;
  }
  // A project with no store yet starts with the one used last.
  const BomProject* last = nullptr;
  for (const auto& other : bomProjects_) {
    if (project != nullptr && other.id == project->id) continue;
    if (!namedStore(bomPreferredVendor(other.enrichment))) continue;
    if (last == nullptr || other.lastOpened > last->lastOpened) last = &other;
  }
  if (last != nullptr) return bomPreferredVendor(last->enrichment);
  const auto choices = bomVendorChoices();
  return choices.empty() ? string(kVendorProviderDigiKey) : choices.front();
}

void App::cycleBomStore() {
  auto* project = activeBomProject();
  if (project == nullptr) return;
  auto choices = bomVendorChoices();
  if (choices.empty()) choices = {kVendorProviderDigiKey, kVendorProviderTme, kVendorProviderMouser};
  const auto current = bomProjectStore();
  const auto found = find(choices.begin(), choices.end(), current);
  const auto next = found == choices.end() || found + 1 == choices.end() ? choices.front() : *(found + 1);
  project->enrichment[kBomPreferredVendorKey] = next;
  saveBomProject(project->id);
  setMessage("Buying from " + vendorDisplayName(next), 2);
  if (projects_.view == BomView::Choose) showBomStepLine();
  dirty_ = true;
}

void App::saveBomCartFiles() {
  const auto* project = activeBomProject();
  if (project == nullptr) return;
  map<string, vector<const BomPurchase*>> byStore;
  for (const auto* row : bomPurchasesIn(BomLineState::Chosen)) byStore[row->provider].push_back(row);
  vector<BomCartFile> files;
  int leftOut = 0;
  for (const auto& [provider, rows] : byStore) {
    // TME reads one "symbol;quantity" per line. DigiKey's upload asks which column is which, so it gets
    // named columns.
    string text = provider == kVendorProviderDigiKey ? "Quantity,Part Number,Customer Reference\n"
                  : provider == kVendorProviderMouser ? "Mouser Part Number,Quantity\n"
                                                      : string();
    int written = 0;
    for (const auto* row : rows) {
      if (!row->buyable()) {
        ++leftOut;
        continue;
      }
      const auto number = trim(row->offer->sku).empty() ? row->part : trim(row->offer->sku);
      const auto quantity = to_string(row->cost->orderQuantity);
      if (provider == kVendorProviderTme) {
        // TME expects the plain symbol. Only one that would change the line or run as a formula gets quotes.
        const auto cell = csvTextCell(number);
        const bool plain = cell.size() == number.size() + 2U && number.find_first_of(";\r\n") == string::npos;
        text += (plain ? number : cell) + ";" + quantity + "\n";
      } else if (provider == kVendorProviderDigiKey) {
        const auto& line = projects_.analysis.lines[projects_.analysis.matches[row->matchIndex].lineIndex];
        text += quantity + "," + csvTextCell(number) + "," + csvTextCell(joinedDesignators(line)) + "\n";
      } else {
        text += csvTextCell(number) + "," + quantity + "\n";
      }
      ++written;
    }
    if (written == 0) continue;
    files.push_back({dataPath_ / (sanitizeIdPart(project->name) + "-" + provider + "-cart.csv"),
                     vendorDisplayName(provider), move(text)});
  }
  if (files.empty()) {
    setMessage("No chosen part can be bought now. Choose them again.", 4, UiMessageSeverity::Warning);
    return;
  }
  saveBomCartFile(move(files), 0, leftOut);
}

void App::saveBomCartFile(vector<BomCartFile> files, size_t next, int leftOut) {
  if (next < files.size()) {
    const string filter = string("CSV files (*.csv)") + '\0' + "*.csv" + '\0' + "All files (*.*)" + '\0' + "*.*" + '\0';
    auto target = files[next].target;
    const auto store = files[next].store;
    const auto result = saveFileDialog(target, "Save the " + store + " cart file", filter, "csv");
    choosePath(result, target,
               {PathKind::SaveFile, "Save the " + store + " cart file as", "Cart file not saved",
                [this, files = move(files), next, leftOut](const filesystem::path& path) mutable {
                  string error;
                  if (!writeFileAtomically(path, files[next].text, &error)) {
                    setMessage("Unable to write " + path.filename().u8string() + (error.empty() ? string() : ": " + error),
                               5, UiMessageSeverity::Error);
                    return;
                  }
                  files[next].target = path;
                  saveBomCartFile(move(files), next + 1, leftOut);
                },
                "csv"});
    return;
  }
  string message = "Saved ";
  for (size_t index = 0; index < files.size(); ++index) {
    message += (index == 0 ? "" : ", ") + files[index].target.filename().u8string();
  }
  message += ". Upload it on the store's cart page.";
  if (leftOut > 0) message += " " + voiceCount(leftOut, "part", "parts") + " cannot be bought now and were left out.";
  setMessage(message, 6, leftOut > 0 ? UiMessageSeverity::Warning : UiMessageSeverity::Success);
}

void App::openBomOrderPage(bool next) {
  const auto rows = bomPurchasesIn(BomLineState::Chosen);
  if (rows.empty()) return;
  size_t index = min(projects_.orderSelection, rows.size() - 1);
  if (next) {
    const auto found = find_if(rows.begin(), rows.end(), [&](const BomPurchase* row) { return projects_.orderOpened.count(row->lineKey) == 0; });
    if (found == rows.end()) {
      setMessage("Every page is open. Press m once the order is placed.", 3);
      return;
    }
    index = static_cast<size_t>(distance(rows.begin(), found));
    projects_.orderSelection = index;
  }
  const auto& row = *rows[index];
  const auto url = row.offer.has_value() ? vendorPurchaseUrl(*row.offer) : string();
  if (!openableUrl(url)) {
    setMessage("No " + vendorDisplayName(row.provider) + " page is saved for " + row.part, 3);
    return;
  }
  openCurrentUrl(url, vendorDisplayName(row.provider) + " " + row.part);
  projects_.orderOpened.insert(row.lineKey);
  dirty_ = true;
}

void App::markBomOrdered(bool confirmed) {
  auto* project = activeBomProject();
  const auto rows = bomPurchasesIn(BomLineState::Chosen);
  if (project == nullptr || rows.empty()) return;
  // The cart file leaves out what the store cannot sell now, so that was not ordered either.
  const auto count = static_cast<int>(count_if(rows.begin(), rows.end(), [](const BomPurchase* row) { return row->buyable(); }));
  if (count == 0) {
    projects_.orderConfirm = false;
    setMessage("No chosen part can be bought now. Choose them again.", 4, UiMessageSeverity::Warning);
    return;
  }
  if (!confirmed) {
    projects_.orderConfirm = true;
    dirty_ = true;
    return;
  }
  const auto now = time(nullptr);
  for (const auto* row : rows) {
    if (!row->buyable()) continue;
    project->enrichment[bomOrderKey(row->lineKey)] =
        encodeBomOrder({row->provider, row->part, row->cost->orderQuantity, now});
  }
  const auto leftOut = static_cast<int>(rows.size()) - count;
  projects_.orderConfirm = false;
  saveBomProject(project->id);
  openBomOverview();
  projects_.overviewSelection = kLastStep;
  string message = voiceCount(count, "part is", "parts are") + " marked as ordered. Receive " + string(count == 1 ? "it" : "them") + " when " + string(count == 1 ? "it arrives." : "they arrive.");
  if (leftOut > 0) message += " " + voiceCount(leftOut, "part", "parts") + " cannot be bought now and were left out.";
  setMessage(message, leftOut > 0 ? 6 : 4, leftOut > 0 ? UiMessageSeverity::Warning : UiMessageSeverity::Success);
}

string App::applyBomReceipt(InventoryStore& store, map<string, string>& overrides, const BomPurchase& purchase,
                            int quantity, string* itemId) const {
  const auto& match = projects_.analysis.matches[purchase.matchIndex];
  const auto& line = projects_.analysis.lines[match.lineIndex];
  const auto sku = purchase.offer.has_value() ? trim(purchase.offer->sku) : string();
  const auto same = [](const string& lhs, const string& rhs) { return !rhs.empty() && toLower(trim(lhs)) == toLower(rhs); };
  // The stock part the line already uses, else one with the same part number, else a new one.
  InventoryItem* item = match.confirmed ? store.findById(match.chosenItemId()) : nullptr;
  if (item == nullptr) {
    for (auto& candidate : store.items()) {
      if (same(candidate.vendorMetadata.manufacturerPartNumber, purchase.part) ||
          same(candidate.vendorMetadata.providerProductNumber, sku) || same(candidate.sku, sku)) {
        item = &candidate;
        break;
      }
    }
  }
  if (item == nullptr) {
    InventoryItem created;
    const auto* project = activeBomProject();
    created.id = sanitizeIdPart(purchase.part.empty() ? line.designation : purchase.part) + "-" + makeId().substr(0, 8);
    created.partName = trim(line.designation + " " + packageFromFootprint(line.footprint));
    created.manufacturer = purchase.offer.has_value() && !trim(purchase.offer->manufacturer).empty()
                               ? trim(purchase.offer->manufacturer)
                               : string("Unknown");
    created.category = bomComparisonCategory(line, match, store.items());
    if (const auto package = packageFromFootprint(line.footprint); !package.empty()) created.parameters = {{"Package", package}};
    created.sku = sku;
    created.productUrl = purchase.offer.has_value() ? purchase.offer->productUrl : string();
    if (purchase.provider == kVendorProviderDigiKey) created.digikeyPartNumber = sku;
    created.vendorMetadata.provider = purchase.provider;
    created.vendorMetadata.providerProductNumber = sku;
    created.vendorMetadata.manufacturerPartNumber = purchase.part;
    created.vendorMetadata.productUrl = created.productUrl;
    created.notes = "Received for the project " + (project == nullptr ? string() : project->name) + ".";
    created.lastUpdated = time(nullptr);
    created.createdAt = created.lastUpdated;
    store.items().push_back(move(created));
    item = &store.items().back();
  }
  item->quantity = item->quantity > numeric_limits<int>::max() - quantity ? numeric_limits<int>::max() : item->quantity + quantity;
  item->lastUpdated = time(nullptr);
  reconcileRackAssignment(store, *item);
  overrides[purchase.lineKey] = encodeBomConfirmation({item->id, bomItemFingerprint(*item)});
  if (itemId != nullptr) *itemId = item->id;
  return bomItemPlace(*item, store.racks());
}

void App::beginBomReceive() {
  const auto rows = bomPurchasesIn(BomLineState::Ordered);
  if (rows.empty()) return;
  const auto& row = *rows[min(projects_.receiveSelection, rows.size() - 1)];
  projects_.receiveLineKey = row.lineKey;
  inputBuffer_ = to_string(row.order.has_value() ? row.order->quantity : row.toBuy);
  inputReplaceOnType_ = true;
  inputMode_ = InputMode::BomReceive;
  dirty_ = true;
}

void App::handleBomReceiveKey(const KeyEvent& key) {
  if (key.type == KeyType::Character) {
    if (numeric_prompt::applyDigit(inputBuffer_, key.ch, inputReplaceOnType_, 9U)) dirty_ = true;
    return;
  }
  if (key.type == KeyType::Backspace) {
    numeric_prompt::applyBackspace(inputBuffer_, inputReplaceOnType_);
    dirty_ = true;
    return;
  }
  if (key.type == KeyType::Escape) {
    inputBuffer_.clear();
    projects_.receiveLineKey.clear();
    inputMode_ = InputMode::None;
    dirty_ = true;
    return;
  }
  if (key.type != KeyType::Enter) return;
  const auto text = inputBuffer_;
  inputBuffer_.clear();
  inputMode_ = InputMode::None;
  int received = 0;
  try {
    size_t parsed = 0;
    received = stoi(text, &parsed);
    if (parsed != text.size() || received <= 0) throw invalid_argument("quantity");
  } catch (...) {
    setMessage("Enter how many pieces arrived", 3);
    return;
  }
  auto* project = activeBomProject();
  const auto found = find_if(projects_.purchases.begin(), projects_.purchases.end(), [&](const BomPurchase& purchase) {
    return purchase.lineKey == projects_.receiveLineKey && purchase.state == BomLineState::Ordered;
  });
  projects_.receiveLineKey.clear();
  if (project == nullptr || found == projects_.purchases.end()) {
    setMessage("That order is no longer waiting", 3);
    return;
  }
  const auto purchase = *found;
  string itemId;
  auto confirmations = project->overrides;
  const auto place = applyBomReceipt(store_, confirmations, purchase, received, &itemId);
  closeBomOrder(*project, purchase.lineKey, confirmations[purchase.lineKey], store_.revision.id);
  const auto* item = store_.findById(itemId);
  const auto name = item == nullptr ? purchase.part : item->partName;
  logActivity("receipt", name + " received " + to_string(received) + " for " + project->name);
  unsavedBomProjects_.insert(project->id);  // saveState() writes it together with the stock
  const bool saved = saveState("stock_receipt", projects_.activeProjectId,
                               "Received " + to_string(received) + " of " + name + " for " + project->name);
  refreshBomAnalysis();
  if (saved) {
    setMessage("Received " + to_string(received) + " of " + name + (place.empty() ? "." : ". Put them in " + place + "."),
               6, UiMessageSeverity::Success);
  } else if (inventorySaver_.waiting()) {
    setMessage("The receipt is in memory; press R to retry saving", 7, UiMessageSeverity::Error);
  }
  if (bomPurchasesIn(BomLineState::Ordered).empty()) openBomOverview();
}

void App::receiveAllBomOrders() {
  auto* project = activeBomProject();
  vector<BomPurchase> rows;
  for (const auto* row : bomPurchasesIn(BomLineState::Ordered)) rows.push_back(*row);
  if (project == nullptr || rows.empty()) return;
  // One undo step for the whole delivery.
  string places;
  for (const auto& row : rows) {
    const auto quantity = static_cast<int>(min<uint64_t>(row.order->quantity, numeric_limits<int>::max()));
    string itemId;
    auto confirmations = project->overrides;
    const auto place = applyBomReceipt(store_, confirmations, row, quantity, &itemId);
    closeBomOrder(*project, row.lineKey, confirmations[row.lineKey], store_.revision.id);
    const auto* item = store_.findById(itemId);
    const auto name = item == nullptr ? row.part : item->partName;
    logActivity("receipt", name + " received " + to_string(quantity) + " for " + project->name);
    if (!place.empty()) places += (places.empty() ? "" : ", ") + name + " in " + place;
  }
  unsavedBomProjects_.insert(project->id);  // saveState() writes it together with the stock
  const bool saved = saveState("stock_receipt", projects_.activeProjectId,
                               "Received " + voiceCount(static_cast<int>(rows.size()), "part", "parts") + " for " + project->name);
  openBomOverview();
  if (saved) {
    setMessage("Received " + voiceCount(static_cast<int>(rows.size()), "part", "parts") + "." +
                   (places.empty() ? string() : " Put " + places + "."),
               8, UiMessageSeverity::Success);
  } else if (inventorySaver_.waiting()) {
    setMessage("The receipt is in memory; press R to retry saving", 7, UiMessageSeverity::Error);
  }
}

}  // namespace inventatory
