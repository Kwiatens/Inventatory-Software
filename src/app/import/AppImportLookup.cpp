// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Asking the stores about the parts of an order while it is looked through, so the specs are there to check before
// anything is added. One worker thread asks about one part after the other. The answers go into the rows of the
// review on the main loop, never into the inventory.

#include "App.h"
#include "app/common/AppActionSupport.h"
#include "core/bom/BomRatings.h"
#include "core/inventory/VendorBagCode.h"
#include "core/inventory/VendorProvider.h"
#include "core/vendor/VendorRateLimits.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/mouser/MouserApi.h"
#include "platform/tme/TmeApi.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <utility>

namespace inventatory {

using namespace std;
using namespace app_actions;

namespace {

// Asks one store. After it says its limit is reached, the rest would fail the same way, so it isn't asked again.
template <typename Client, typename Ask>
void askStore(unique_ptr<Client>& client, bool& limitReached, Ask ask) {
  if (client == nullptr || limitReached) return;
  string error;
  try {
    ask(*client, error);
  } catch (...) {
    return;  // The exception can name the request, which carries the key.
  }
  limitReached = isVendorLimitMessage(error);
}

template <typename Client, typename Config>
unique_ptr<Client> clientFor(bool wanted, Config (*load)()) {
  if (!wanted) return nullptr;
  const auto config = load();
  return config.valid() ? make_unique<Client>(config) : nullptr;
}

// What DigiKey is asked about a part. The maker's number goes before the SKU, which can be the user's own code.
string digiKeyQuestion(const InventoryItem& item) {
  for (const auto& number : {item.digikeyPartNumber, item.vendorMetadata.manufacturerPartNumber, item.sku}) {
    if (!trim(number).empty()) return trim(number);
  }
  return {};
}

bool isDigiKeyNumber(const string& asked) {
  return asked.size() > 3 && toLower(asked.substr(asked.size() - 3)) == "-nd";
}

// A DigiKey number ends in "-ND" and means one product. Asked with anything else, only a record with that maker's
// number is this part.
bool answersFor(const InventoryItem& item, const DigiKeyProductDetails& details) {
  const auto asked = digiKeyQuestion(item);
  return !trim(item.digikeyPartNumber).empty() || isDigiKeyNumber(asked) ||
         normalizeKey(details.manufacturerPartNumber) == normalizeKey(asked);
}

// Puts the record a store sent into a part. A record with another value is another part that happens to share the
// number, so it says false and leaves the part alone.
template <typename Answer>
function<bool(InventoryItem&)> storeRecord(const Answer& answer) {
  if (answer.digiKey) {
    return [details = *answer.digiKey](InventoryItem& item) {
      if (!answersFor(item, details)) return false;
      const auto number = item.digikeyPartNumber;
      const bool askedByNumber = isDigiKeyNumber(digiKeyQuestion(item));
      mergeDigiKeyMetadata(item, details);
      // The merge files whatever was asked as the DigiKey number, which a maker's number isn't.
      if (!askedByNumber) item.digikeyPartNumber = number;
      return true;
    };
  }
  if (answer.tme) {
    return [details = *answer.tme](InventoryItem& item) {
      if (!tmeRecordConflict(item, details).empty()) return false;
      mergeTmeMetadata(item, details);
      return true;
    };
  }
  if (answer.mouser) {
    return [details = *answer.mouser](InventoryItem& item) {
      if (!mouserRecordConflict(item, details).empty()) return false;
      mergeMouserMetadata(item, details);
      return true;
    };
  }
  return {};
}

}  // namespace

// A row is asked at the store it came from. One without a store is looked up at DigiKey by its part number.
optional<App::ImportLookupRequest> App::lookupFor(const CsvImportCandidate& row) const {
  const auto& item = row.item;
  const auto origin = originProvider(item);
  ImportLookupRequest request;
  request.sourceRow = row.sourceRow;
  if (origin == kVendorProviderTme && storeConnected(origin)) {
    request.tme = tmeRefreshIdentifier(item);
    if (!request.tme.value.empty()) return request;
  } else if (origin == kVendorProviderMouser && storeConnected(origin)) {
    request.mouser = {mouserRefreshLookup(item),
                      trim(item.manufacturer) == "Unknown" ? string() : trim(item.manufacturer)};
    if (!request.mouser.partNumber.empty()) return request;
  } else if ((origin.empty() || origin == kVendorProviderDigiKey) && storeConnected(kVendorProviderDigiKey)) {
    request.digiKeyNumber = digiKeyQuestion(item);
    if (!request.digiKeyNumber.empty()) return request;
  }
  return nullopt;
}

void App::beginImportLookup() {
  // The request before is still out. processImportLookup() comes back when it has ended.
  if (importLookupFuture_.valid()) {
    import_.lookup = ImportReview::Lookup::Waiting;
    return;
  }
  // Only the rows that were left without details are asked again.
  const auto again = move(import_.notFound);
  import_.notFound.clear();
  import_.unanswered = false;
  import_.waitingFor.clear();
  vector<ImportLookupRequest> requests;
  for (const auto& row : import_.candidates) {
    if (!again.empty() && find(again.begin(), again.end(), row.sourceRow) == again.end()) continue;
    auto request = lookupFor(row);
    if (!request) continue;
    requests.push_back(move(*request));
    import_.waitingFor.push_back(row.sourceRow);
  }
  import_.asked = requests.size();
  dirty_ = true;
  const auto context = currentWorkspaceContext();
  if (requests.empty() || context == nullptr) {
    import_.lookup = ImportReview::Lookup::Done;
    return;
  }
  import_.lookup = ImportReview::Lookup::Asking;
  importLookupFeed_ = make_shared<ImportLookupFeed>();
  importLookupFeed_->review = import_.number;
  importLookupFeed_->workspaceGeneration = context->generation;
  importLookupFuture_ = async(launch::async,
                              [requests = move(requests), feed = importLookupFeed_] { askStores(requests, *feed); });
}

// Runs on the worker thread. Credential reads can block on a locked keyring, so they are made here.
void App::askStores(const vector<ImportLookupRequest>& requests, ImportLookupFeed& feed) {
  const auto any = [&](auto wants) { return any_of(requests.begin(), requests.end(), wants); };
  auto digiKey = clientFor<DigiKeyApiClient>(any([](const ImportLookupRequest& each) {
                                               return !each.digiKeyNumber.empty();
                                             }),
                                             &loadDigiKeyConfig);
  auto tme = clientFor<TmeApiClient>(any([](const ImportLookupRequest& each) { return !each.tme.value.empty(); }),
                                     &loadTmeConfig);
  auto mouser = clientFor<MouserApiClient>(any([](const ImportLookupRequest& each) {
                                             return !each.mouser.partNumber.empty();
                                           }),
                                           &loadMouserConfig);
  bool digiKeyFull = false;
  bool tmeFull = false;
  bool mouserFull = false;
  for (const auto& request : requests) {
    if (feed.cancel.load()) break;
    ImportLookupAnswer answer;
    answer.sourceRow = request.sourceRow;
    if (!request.digiKeyNumber.empty()) {
      askStore(digiKey, digiKeyFull, [&](DigiKeyApiClient& client, string& error) {
        DigiKeyLookupOutcome outcome = DigiKeyLookupOutcome::Failed;
        answer.digiKey = client.lookupProductDetails(request.digiKeyNumber, outcome, &error);
        answer.failed = outcome == DigiKeyLookupOutcome::Failed;
      });
    } else if (!request.tme.value.empty()) {
      askStore(tme, tmeFull, [&](TmeApiClient& client, string& error) {
        TmeLookupOutcome outcome = TmeLookupOutcome::Failed;
        answer.tme = request.tme.isSymbol
                         ? client.lookupBySymbol(request.tme.value, outcome, &error)
                         : client.lookupByPartNumber(request.tme.value, outcome, &error, request.tme.manufacturer);
        answer.failed = outcome == TmeLookupOutcome::Failed;
      });
    } else {
      askStore(mouser, mouserFull, [&](MouserApiClient& client, string& error) {
        MouserLookupOutcome outcome = MouserLookupOutcome::Failed;
        answer.mouser = client.lookupByPartNumber(request.mouser.partNumber, outcome, &error,
                                                  request.mouser.manufacturer);
        answer.failed = outcome == MouserLookupOutcome::Failed;
      });
    }
    const lock_guard<mutex> guard(feed.lock);
    feed.answers.push_back(move(answer));
  }
}

void App::processImportLookup() {
  if (importLookupFuture_.valid()) {
    // Looked at first, so that no answer is added between taking them and the end.
    const bool ended = importLookupFuture_.wait_for(chrono::seconds(0)) == future_status::ready;
    takeImportLookup();
    if (!ended) return;
    importLookupFuture_.get();
    if (import_.lookup == ImportReview::Lookup::Asking) finishImportLookup();
  }
  // The stores were still busy with the order before when this one was opened.
  if (import_.stageActive && !import_.repeatPrompt && import_.lookup == ImportReview::Lookup::Waiting)
    beginImportLookup();
}

// Puts the answers that have come in so far into their rows.
void App::takeImportLookup() {
  if (importLookupFeed_ == nullptr) return;
  vector<ImportLookupAnswer> answers;
  {
    const lock_guard<mutex> guard(importLookupFeed_->lock);
    answers.swap(importLookupFeed_->answers);
  }
  // The order those answers were for can be gone by now, or the user went on without them.
  if (importLookupFeed_->review != import_.number || !import_.stageActive ||
      import_.lookup != ImportReview::Lookup::Asking || !workspaceIsCurrent(importLookupFeed_->workspaceGeneration))
    return;
  for (const auto& answer : answers) {
    auto& waiting = import_.waitingFor;
    waiting.erase(remove(waiting.begin(), waiting.end(), answer.sourceRow), waiting.end());
    const auto row = find_if(import_.candidates.begin(), import_.candidates.end(),
                             [&](const CsvImportCandidate& each) { return each.sourceRow == answer.sourceRow; });
    if (row == import_.candidates.end()) continue;
    auto record = storeRecord(answer);
    const auto unanswered = row->item;
    if (record && record(row->item)) {
      row->unanswered = unanswered;
      for (const auto& value : row->typed) upsertParameter(row->item.parameters, value.name, value.value);
      keepRatingNames(row->typed, row->item.parameters);
      import_.found[answer.sourceRow] = move(record);
    } else {
      import_.notFound.push_back(answer.sourceRow);
      import_.unanswered = import_.unanswered || answer.failed;
    }
    dirty_ = true;
  }
}

// The row's number changed, so what a store said was about another one. A row can't be edited while they are asked.
void App::askAboutRowAgain(CsvImportCandidate& row) {
  row.unanswered.reset();
  import_.found.erase(row.sourceRow);
  if (!lookupFor(row)) return;
  auto& missed = import_.notFound;
  if (find(missed.begin(), missed.end(), row.sourceRow) == missed.end()) missed.push_back(row.sourceRow);
  beginImportLookup();
}

// Goes on without the answers that are still out.
void App::finishImportLookup() {
  if (import_.lookup == ImportReview::Lookup::Done) return;
  if (import_.lookup == ImportReview::Lookup::Waiting && import_.notFound.empty()) {
    for (const auto& row : import_.candidates)
      if (lookupFor(row)) import_.waitingFor.push_back(row.sourceRow);
  }
  import_.unanswered = import_.unanswered || !import_.waitingFor.empty();
  import_.notFound.insert(import_.notFound.end(), import_.waitingFor.begin(), import_.waitingFor.end());
  import_.waitingFor.clear();
  import_.lookup = ImportReview::Lookup::Done;
  dirty_ = true;
}

void App::stopImportLookup() {
  if (importLookupFeed_ != nullptr) importLookupFeed_->cancel.store(true);
}

}  // namespace inventatory
