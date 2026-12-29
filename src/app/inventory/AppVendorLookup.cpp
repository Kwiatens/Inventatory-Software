// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Vendor lookup for a hand-added part. The chosen vendor is its refresh origin.

#include "App.h"
#include "app/common/AppActionSupport.h"
#include "core/inventory/VendorBagCode.h"
#include "core/inventory/VendorProvider.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/mouser/MouserApi.h"
#include "platform/tme/TmeApi.h"

#include <future>

namespace inventatory {

using namespace std;

string App::storeQuery() const {
  // The manufacturer part number is what a hand-added part usually has; a vendor SKU also works.
  const auto number = trim(workingCopy_.item.vendorMetadata.manufacturerPartNumber);
  return number.empty() ? trim(workingCopy_.item.sku) : number;
}

void App::openStoreAnswers() {
  if (vendorCandidates_.empty() || vendorLookupQuery_ != storeQuery()) {
    beginVendorLookup();
    return;
  }
  ui_.form.answers = true;
  message_.clear();
  dirty_ = true;
}

// Asks each configured vendor in the background. Answers arrive via processVendorLookup.
void App::beginVendorLookup() {
  if (!originProvider(workingCopy_.item).empty()) {
    setMessage("This part already has a store and keeps it", 4, UiMessageSeverity::Warning);
    return;
  }
  if (vendorLookupFuture_.valid()) {
    setMessage("Already looking in your stores", 3);
    return;
  }
  const auto query = storeQuery();
  if (query.empty()) {
    setMessage("Enter the part number first", 4, UiMessageSeverity::Warning);
    return;
  }
  // A store that is off is not asked: an empty configuration is not valid.
  const auto digiKeyConfig = settings_.digiKeyEnabled ? loadDigiKeyConfig() : DigiKeyConfig{};
  const auto tmeConfig = settings_.tmeEnabled ? loadTmeConfig() : TmeConfig{};
  const auto mouserConfig = settings_.mouserEnabled ? loadMouserConfig() : MouserConfig{};
  if (!digiKeyConfig.valid() && !tmeConfig.valid() && !mouserConfig.valid()) {
    setMessage("No store is connected yet. Add DigiKey, TME or Mouser in the settings", 5, UiMessageSeverity::Warning);
    return;
  }
  const auto context = currentWorkspaceContext();
  if (context == nullptr) {
    setMessage("Your inventory is just being opened. Try again in a moment", 5);
    return;
  }
  const auto manufacturer = trim(workingCopy_.item.manufacturer) == "Unknown" ? string()
                                                                              : trim(workingCopy_.item.manufacturer);

  vendorLookupFuture_ = async(launch::async, [query, manufacturer, digiKeyConfig, tmeConfig, mouserConfig,
                                              generation = context->generation, itemId = workingCopy_.item.id] {
    App::VendorLookupBatch batch;
    batch.itemId = itemId;
    batch.query = query;
    batch.workspaceGeneration = generation;

    if (digiKeyConfig.valid()) {
      DigiKeyApiClient client(digiKeyConfig);
      DigiKeyLookupOutcome outcome = DigiKeyLookupOutcome::Failed;
      string error;
      if (auto details = client.lookupProductDetails(query, outcome, &error)) {
        App::VendorLookupCandidate candidate;
        candidate.provider = "digikey";
        candidate.partNumber = trim(details->vendorMetadata.providerProductNumber.empty()
                                        ? details->lookupKey
                                        : details->vendorMetadata.providerProductNumber);
        candidate.manufacturer = trim(details->manufacturerName);
        candidate.packageName = trim(details->packageName);
        candidate.description = trim(details->productDescription);
        candidate.stock = trim(details->quantityAvailable);
        candidate.price = trim(details->unitPrice);
        candidate.parameterCount = details->parameters.size();
        candidate.hasDatasheet = !trim(details->datasheetUrl).empty();
        candidate.digiKey = *details;
        batch.candidates.push_back(move(candidate));
      } else if (outcome != DigiKeyLookupOutcome::NoMatch) {
        batch.notes.push_back(error.empty() ? string("DigiKey didn't answer") : error);
      }
    }

    if (tmeConfig.valid()) {
      TmeApiClient client(tmeConfig);
      TmeLookupOutcome outcome = TmeLookupOutcome::Failed;
      string error;
      if (auto details = client.lookupByPartNumber(query, outcome, &error, manufacturer)) {
        App::VendorLookupCandidate candidate;
        candidate.provider = "tme";
        candidate.partNumber = trim(details->vendorMetadata.providerProductNumber);
        candidate.manufacturer = trim(details->manufacturerName);
        candidate.packageName = trim(details->packageName);
        candidate.description = trim(details->productDescription);
        candidate.stock = trim(details->quantityAvailable);
        candidate.price = trim(details->unitPrice);
        candidate.parameterCount = details->parameters.size();
        candidate.hasDatasheet = !trim(details->datasheetUrl).empty();
        candidate.tme = *details;
        batch.candidates.push_back(move(candidate));
      } else if (outcome == TmeLookupOutcome::Ambiguous) {
        batch.notes.push_back("TME has more than one product with this number");
      } else if (outcome != TmeLookupOutcome::NoMatch) {
        batch.notes.push_back(error.empty() ? string("TME didn't answer") : error);
      }
    }

    if (mouserConfig.valid()) {
      MouserLookupOutcome outcome = MouserLookupOutcome::Failed;
      string error;
      optional<MouserProductDetails> details;
      try {
        MouserApiClient client(mouserConfig);
        details = client.lookupByPartNumber(query, outcome, &error, manufacturer);
      } catch (...) {
        // Exception text could include the key from the request URL, so it is not shown.
        outcome = MouserLookupOutcome::Failed;
        error.clear();
      }
      if (details) {
        App::VendorLookupCandidate candidate;
        candidate.provider = kVendorProviderMouser;
        candidate.partNumber = trim(details->vendorMetadata.providerProductNumber);
        candidate.manufacturer = trim(details->manufacturerName);
        candidate.packageName = trim(details->packageName);
        candidate.description = trim(details->productDescription);
        candidate.stock = trim(details->quantityAvailable);
        candidate.price = trim(details->unitPrice);
        candidate.parameterCount = details->parameters.size();
        candidate.hasDatasheet = !trim(details->datasheetUrl).empty();
        candidate.mouser = *details;
        batch.candidates.push_back(move(candidate));
      } else if (outcome == MouserLookupOutcome::Ambiguous) {
        batch.notes.push_back("Mouser has more than one product with this number");
      } else if (outcome != MouserLookupOutcome::NoMatch) {
        batch.notes.push_back(error.empty() ? string("Mouser didn't answer") : error);
      }
    }
    return batch;
  });

  setMessage("Looking up " + query + " in your stores", 6);
  dirty_ = true;
}

// Ignores results for a closed form or another workspace.
void App::processVendorLookup() {
  if (!vendorLookupFuture_.valid()) return;
  if (vendorLookupFuture_.wait_for(chrono::seconds(0)) != future_status::ready) return;
  auto batch = vendorLookupFuture_.get();
  vendorLookupFuture_ = {};
  if (!workspaceIsCurrent(batch.workspaceGeneration)) {
    setMessage("You opened another inventory, so the answer was dropped", 5, UiMessageSeverity::Warning);
    dirty_ = true;
    return;
  }
  if (!formOpen() || workingCopy_.item.id != batch.itemId) {
    setMessage("The stores answered after you closed the part, so nothing was changed", 4, UiMessageSeverity::Warning);
    dirty_ = true;
    return;
  }

  if (batch.query != storeQuery()) {
    setMessage("The stores answered about " + batch.query + ", but you have changed the number since then", 8,
               UiMessageSeverity::Warning);
    dirty_ = true;
    return;
  }

  vendorLookupQuery_ = batch.query;
  vendorLookupNotes_ = batch.notes;
  vendorCandidates_ = move(batch.candidates);
  vendorCandidateIndex_ = 0;
  if (vendorCandidates_.empty()) {
    vendorLookupNotes_.clear();
    string message = batch.notes.empty() ? "No store has " + batch.query + ". Type in the details yourself"
                                         : "Nothing found for " + batch.query;
    for (const auto& note : batch.notes) message += ". " + note;
    setMessage(message, 6, UiMessageSeverity::Warning);
    dirty_ = true;
    return;
  }
  const auto& form = ui_.form;
  const bool waiting = form.active < form.fields.size() && form.fields[form.active].button && !form.asking;
  const auto found = to_string(vendorCandidates_.size()) +
                     (vendorCandidates_.size() == 1 ? " store has " : " stores have ") + batch.query;
  if (waiting) {
    ui_.form.answers = true;
    setMessage(found + ". Choose the one you bought it from", 6);
  } else {
    // The user is typing somewhere else by now, and the next Enter is meant for that.
    setMessage(found + ". Go to \"Fill in the rest\" and press Enter to choose", 8);
  }
  dirty_ = true;
}

// Fixes the part's vendor, which refreshes use as its origin. A part can be chosen only once.
void App::chooseVendorCandidate(size_t index) {
  if (index >= vendorCandidates_.size()) return;
  if (!originProvider(workingCopy_.item).empty()) {
    setMessage("This part already has a store and keeps it", 4, UiMessageSeverity::Warning);
    return;
  }
  const auto candidate = vendorCandidates_[index];
  auto& item = workingCopy_.item;
  // Older hand-added parts were named "New Part" until a vendor supplied a name.
  if (trim(item.partName) == "New Part") item.partName.clear();
  if (candidate.provider == "digikey" && candidate.digiKey) {
    app_actions::mergeDigiKeyMetadata(item, *candidate.digiKey);
  } else if (candidate.provider == "tme" && candidate.tme) {
    app_actions::mergeTmeMetadata(item, *candidate.tme);
  } else if (candidate.provider == kVendorProviderMouser && candidate.mouser) {
    app_actions::mergeMouserMetadata(item, *candidate.mouser);
  }
  item.vendorMetadata.provider = candidate.provider;
  if (trim(item.vendorMetadata.providerProductNumber).empty()) {
    item.vendorMetadata.providerProductNumber = candidate.partNumber;
  }

  vendorCandidates_.clear();
  vendorLookupNotes_.clear();
  vendorCandidateIndex_ = 0;
  dirty_ = true;
}

}  // namespace inventatory
