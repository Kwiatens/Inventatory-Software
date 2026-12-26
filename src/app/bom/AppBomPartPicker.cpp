// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"

#include "core/inventory/VendorProvider.h"
#include "core/vendor/VendorOfferStore.h"
#include "core/vendor/VendorPurchase.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/mouser/MouserApi.h"
#include "platform/system/Console.h"
#include "platform/tme/TmeApi.h"

#include <algorithm>
#include <chrono>
#include <future>
#include <memory>
#include <string>

namespace inventatory {

using namespace std;

namespace {

// The most TME products one search reads in full. Each read is three requests.
constexpr size_t kTmePartsRead = 5;

// A product is listed once: the same maker's part number from two wordings is one part.
void addCandidate(vector<VendorCandidate>& candidates, VendorCandidate candidate) {
  const bool known = any_of(candidates.begin(), candidates.end(), [&](const VendorCandidate& seen) {
    return seen.manufacturer == candidate.manufacturer && seen.manufacturerPartNumber == candidate.manufacturerPartNumber;
  });
  if (!known) candidates.push_back(move(candidate));
}

// A part that fits is enough; another wording would only add more of the same kind of answer.
bool anyFits(const BomLine& line, const vector<VendorCandidate>& candidates) {
  return any_of(candidates.begin(), candidates.end(),
                [&](const VendorCandidate& candidate) { return bomPickerFits(line, candidate); });
}

bool limitReached(const string& error) { return error.find("request limit reached") != string::npos; }

// "DigiKey search failed: DigiKey did not answer in time. ..." A reached limit is said as it is.
string pickerSearchError(const string& store, const string& error) {
  if (limitReached(error)) return error + ".";
  return store + " search failed" + (error.empty() ? string() : ": " + error) + ". Press / and Enter to try again.";
}

// Runs on the worker thread. The error names the request, never a credential.
BomPartPickerSearch searchDigiKeyForPicker(const BomLine& line, const vector<string>& queries, BomPickerProgress& progress) {
  BomPartPickerSearch result;
  const auto config = loadDigiKeyConfig();
  if (!config.valid()) {
    result.error = "DigiKey is not set up. Add its keys in Settings, Vendors.";
    return result;
  }
  DigiKeyApiClient client(config);
  for (const auto& query : queries) {
    DigiKeyLookupOutcome outcome = DigiKeyLookupOutcome::Failed;
    string error;
    auto products = client.searchProducts(query, outcome, &error);
    // A search only reads, so one that times out or meets a passing server error is sent once more.
    if (outcome == DigiKeyLookupOutcome::Failed && !limitReached(error)) {
      error.clear();
      products = client.searchProducts(query, outcome, &error);
    }
    progress.done.fetch_add(1);
    if (outcome == DigiKeyLookupOutcome::Failed) {
      // A later search that fails keeps the answers before it.
      if (result.candidates.empty()) {
        result.error = pickerSearchError("DigiKey", error);
        return result;
      }
      break;
    }
    for (const auto& product : products) addCandidate(result.candidates, digiKeyCandidate(product));
    if (anyFits(line, result.candidates)) break;
  }
  result.ok = true;
  return result;
}

// Runs on the worker thread. TME's search lists products without price or stock, so the first few are read
// in full. A product that cannot be read is skipped unless nothing else was found.
BomPartPickerSearch searchTmeForPicker(const BomLine& line, const vector<string>& queries, BomPickerProgress& progress) {
  BomPartPickerSearch result;
  const auto config = loadTmeConfig();
  if (!config.valid()) {
    result.error = "TME is not set up. Add its keys in Settings, Vendors.";
    return result;
  }
  TmeApiClient client(config);
  for (const auto& query : queries) {
    TmeLookupOutcome outcome = TmeLookupOutcome::Failed;
    string error;
    auto products = client.searchProducts(query, outcome, &error);
    if (outcome == TmeLookupOutcome::Failed) {
      if (result.candidates.empty()) {
        result.error = pickerSearchError("TME", error);
        return result;
      }
      break;
    }
    progress.done.fetch_add(1);
    const auto reads = min(products.size(), kTmePartsRead);
    progress.total.store(progress.done.load() + reads);
    for (size_t index = 0; index < reads; ++index) {
      auto& product = products[index];
      if (product.orderable && client.fetchProductDetails(product, &error)) {
        addCandidate(result.candidates, tmeCandidate(product));
      } else if (product.orderable && result.candidates.empty()) {
        result.error = pickerSearchError("TME", error);
        return result;
      }
      progress.done.fetch_add(1);
    }
    if (anyFits(line, result.candidates)) break;
  }
  result.ok = true;
  return result;
}

// Runs on the worker thread. One request answers each search with up to 50 products, prices and stock included.
// Mouser allows 30 requests a minute, so a search that fails on the limit is not sent again.
BomPartPickerSearch searchMouserForPicker(const BomLine& line, const vector<string>& queries, BomPickerProgress& progress) {
  BomPartPickerSearch result;
  const auto config = loadMouserConfig();
  if (!config.valid()) {
    result.error = "Mouser is not set up. Add its key in Settings, Vendors.";
    return result;
  }
  MouserApiClient client(config);
  for (const auto& query : queries) {
    MouserLookupOutcome outcome = MouserLookupOutcome::Failed;
    string error;
    auto products = client.searchProducts(query, outcome, &error);
    if (outcome == MouserLookupOutcome::Failed && !limitReached(error) && !mouserKeyRejected(error)) {
      error.clear();
      products = client.searchProducts(query, outcome, &error);
    }
    progress.done.fetch_add(1);
    if (outcome == MouserLookupOutcome::Failed) {
      if (result.candidates.empty()) {
        result.error = pickerSearchError("Mouser", error);
        return result;
      }
      break;
    }
    for (const auto& product : products) {
      // A record with no Mouser number cannot be ordered, so it is not offered.
      if (!product.vendorMetadata.providerProductNumber.empty()) addCandidate(result.candidates, mouserCandidate(product));
    }
    if (anyFits(line, result.candidates)) break;
  }
  result.ok = true;
  return result;
}

}  // namespace

void App::startBomPartPickerSearch(const BomLine& line, const string& typed) {
  const auto queries = bomPickerQueries(line, typed);
  if (queries.empty()) return;
  if (!providerEnabled(settings_, projects_.picker.store)) {
    projects_.picker.status = vendorDisplayName(projects_.picker.store) + " is off; turn it on in Settings > Vendors";
    projects_.picker.statusWarns = true;
    dirty_ = true;
    return;
  }
  // One search runs at a time. A search asked for meanwhile starts once the running one ends.
  if (bomPickerFuture_.valid()) {
    projects_.picker.pendingSearch = typed;
    projects_.picker.entries.clear();
    projects_.picker.status = "Waiting for the last search to finish.";
    dirty_ = true;
    return;
  }
  projects_.picker.pendingSearch.reset();
  // The query shown is the one sent, so a typed "0,33uF" shows as "0.33 uF 0603 (1608 Metric)".
  projects_.picker.query = queries.front();
  projects_.picker.reading = bomPickerReading(line, typed);
  projects_.picker.entries.clear();
  projects_.picker.selection = 0;
  projects_.picker.status.clear();
  projects_.picker.statusWarns = false;
  projects_.picker.progress = make_shared<BomPickerProgress>();
  // DigiKey has one step per search. TME has one step for its search, then one per product it reads.
  projects_.picker.progress->total.store(projects_.picker.store == kVendorProviderTme ? size_t{1} : queries.size());
  projects_.picker.searchStarted = chrono::steady_clock::now();
  dirty_ = true;
  // The keyring can block, so credentials are read on the worker. The worker shares only the counters.
  const auto store = projects_.picker.store;
  bomPickerFuture_ = async(launch::async, [line, queries, store, key = projects_.picker.lineKey, progress = projects_.picker.progress] {
    auto result = store == kVendorProviderTme      ? searchTmeForPicker(line, queries, *progress)
                  : store == kVendorProviderMouser ? searchMouserForPicker(line, queries, *progress)
                                                   : searchDigiKeyForPicker(line, queries, *progress);
    result.lineKey = key;
    return result;
  });
}

void App::searchBomPartPicker(const string& words) {
  const auto query = trim(words);
  if (!projects_.picker.open || query.empty() || !bomPickerSearchable(projects_.picker.store)) return;
  const auto line = find_if(
      projects_.analysis.lines.begin(), projects_.analysis.lines.end(),
      [&](const BomLine& candidate) { return bomLineKey(candidate) == projects_.picker.lineKey; });
  if (line == projects_.analysis.lines.end()) return;
  startBomPartPickerSearch(*line, query);
}

void App::openBomPartPage() {
  if (!projects_.picker.open) return;
  if (projects_.picker.selection >= projects_.picker.entries.size()) {
    setMessage("No part to open yet", 2);
    return;
  }
  const auto store = vendorDisplayName(projects_.picker.store);
  const auto& candidate = projects_.picker.entries[projects_.picker.selection].candidate;
  const auto part = trim(candidate.manufacturerPartNumber);
  auto url = trim(candidate.productUrl);
  if (url.empty() && !candidate.offers.empty()) url = vendorPurchaseUrl(candidate.offers.front());
  // DigiKey sometimes stores no product page for a part. Its search for the part number still finds it.
  const bool searching = url.empty() && projects_.picker.store == kVendorProviderDigiKey && !part.empty();
  if (searching) url = digiKeySearchUrl(part);
  if (url.empty()) {
    setMessage("No " + store + " page is stored for " + part, 3);
    return;
  }
  if (openUrl(url)) {
    setMessage(searching ? "No DigiKey page for " + part + ". Opened its search for the part."
                         : "Opened the " + store + " page for " + part,
               2);
  } else {
    setMessage("Unable to open the " + store + " page for " + part, 3);
  }
}

void App::processBomPartPicker() {
  if (!bomPickerFuture_.valid() || bomPickerFuture_.wait_for(chrono::seconds(0)) != future_status::ready) return;
  const auto result = bomPickerFuture_.get();
  dirty_ = true;
  if (!projects_.picker.open) return;
  // The user moved to another line or store while this ran: its answer is dropped, and the search
  // asked for meanwhile starts.
  if (projects_.picker.pendingSearch.has_value()) {
    const auto typed = *projects_.picker.pendingSearch;
    const auto index = bomMatchIndex(projects_.picker.lineKey);
    if (index != string::npos) startBomPartPickerSearch(projects_.analysis.lines[projects_.analysis.matches[index].lineIndex], typed);
    return;
  }
  if (result.lineKey != projects_.picker.lineKey) return;
  if (!providerEnabled(settings_, projects_.picker.store)) {
    projects_.picker.status = vendorDisplayName(projects_.picker.store) + " is turned off";
    projects_.picker.statusWarns = true;
    return;
  }
  if (!result.ok) {
    projects_.picker.status = result.error;
    projects_.picker.statusWarns = true;
    return;
  }
  const auto line = find_if(
      projects_.analysis.lines.begin(), projects_.analysis.lines.end(),
      [&](const BomLine& candidate) { return bomLineKey(candidate) == projects_.picker.lineKey; });
  if (line == projects_.analysis.lines.end()) {
    closeBomPartPicker();
    return;
  }
  auto ranking = rankBomPickerCandidates(*line, projects_.picker.quantity, result.candidates);
  projects_.picker.entries = move(ranking.entries);
  projects_.picker.selection = 0;
  // A part chosen before starts selected, so Enter keeps it.
  if (const auto* project = activeBomProject()) {
    const auto found = project->enrichment.find(projects_.picker.lineKey);
    const auto chosen = found == project->enrichment.end() ? string() : bomEnrichmentPart(found->second);
    for (size_t index = 0; index < projects_.picker.entries.size(); ++index) {
      if (!chosen.empty() && trim(projects_.picker.entries[index].candidate.manufacturerPartNumber) == chosen) projects_.picker.selection = index;
    }
  }
  projects_.picker.status = bomPickerSummary(vendorDisplayName(projects_.picker.store),
                                             projects_.picker.entries.size(), ranking.leftOut, ranking.otherValue);
  projects_.picker.statusWarns = projects_.picker.entries.empty();
}

void App::moveBomPickerSelection(int delta) {
  if (projects_.picker.entries.empty()) return;
  const auto last = static_cast<int>(projects_.picker.entries.size()) - 1;
  projects_.picker.selection =
      static_cast<size_t>(clamp(static_cast<int>(projects_.picker.selection) + delta, 0, last));
  dirty_ = true;
}

void App::useBomPickerSelection() {
  if (!projects_.picker.open || projects_.picker.selection >= projects_.picker.entries.size()) return;
  const auto project = find_if(bomProjects_.begin(), bomProjects_.end(),
                               [&](const BomProject& candidate) { return candidate.id == projects_.picker.projectId; });
  if (project == bomProjects_.end()) {
    closeBomPartPicker();
    return;
  }
  const auto& entry = projects_.picker.entries[projects_.picker.selection];
  const auto part = trim(entry.candidate.manufacturerPartNumber);
  if (part.empty() || part == "-") return;  // nothing to order it by
  if (!providerEnabled(settings_, projects_.picker.store)) {
    setMessage(vendorDisplayName(projects_.picker.store) + " is turned off", 4, UiMessageSeverity::Warning);
    return;
  }
  project->enrichment[projects_.picker.lineKey] = encodeBomChoice(part, entry.fits, projects_.picker.store);
  // The search already carried the part's prices, so they are saved without another request.
  keepOffers(projects_.picker.store, part, entry.candidate.offers);
  saveBomProject(project->id);
  refreshBomProgress();
  setMessage("Chose " + part + " for " + projects_.picker.designation, 3, UiMessageSeverity::Success);
  advanceBomStep(true);
}

void App::closeBomPartPicker() {
  projects_.picker = {};
  if (inputMode_ == InputMode::BomPartSearch) {
    inputMode_ = InputMode::None;
    inputBuffer_.clear();
  }
  dirty_ = true;
}

void App::beginBomPartSearchEdit() {
  if (!projects_.picker.open) return;
  if (!bomPickerSearchable(projects_.picker.store)) {
    setMessage("Search is not available for " + vendorDisplayName(projects_.picker.store) + " yet. Press v to change the store.", 4);
    return;
  }
  inputBuffer_ = projects_.picker.query;
  inputReplaceOnType_ = true;
  inputMode_ = InputMode::BomPartSearch;
  dirty_ = true;
}

void App::handleBomPartSearchKey(const KeyEvent& key) {
  constexpr size_t kMaximumQueryBytes = 200;
  // The first key replaces the words the prompt starts with, so a new search does not add to the last one.
  if (inputReplaceOnType_ && (key.type == KeyType::Character || key.type == KeyType::Backspace)) {
    inputBuffer_.clear();
    inputReplaceOnType_ = false;
    dirty_ = true;
  }
  if (key.type == KeyType::Character) {
    if (key.ch >= 32 && key.ch < 127 && inputBuffer_.size() < kMaximumQueryBytes) {
      inputBuffer_.push_back(key.ch);
      dirty_ = true;
    }
    return;
  }
  if (key.type == KeyType::Backspace) {
    if (!inputBuffer_.empty()) inputBuffer_.pop_back();
    dirty_ = true;
    return;
  }
  if (key.type == KeyType::Escape) {
    inputBuffer_.clear();
    inputMode_ = InputMode::None;
    dirty_ = true;
    return;
  }
  if (key.type != KeyType::Enter) return;
  const auto words = inputBuffer_;
  inputBuffer_.clear();
  inputMode_ = InputMode::None;
  searchBomPartPicker(words);
}

}  // namespace inventatory
