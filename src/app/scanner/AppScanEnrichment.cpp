// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "core/inventory/VendorProvider.h"
#include "app/common/AppActionSupport.h"

#include "import/csv/CsvFormat.h"
#include "core/storage/InventorySqlite.h"
#include "core/vendor/VendorRateLimits.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/security/CredentialStore.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <future>
#include <memory>
#include <string>
#include <vector>

namespace inventatory {

using namespace std;
using namespace app_actions;

void App::queueScanAutoPrint(const string& itemId) {
  if (!settings_.autoPrintScannedLabels) return;
  scanAutoPrintPending_.push_back(itemId);
}

bool App::keyringAnswers(const char* credential) {
  if (!keyringRefused_)
    keyringRefused_ = CredentialStore::lookup(credential).status == CredentialReadStatus::Unavailable;
  return !keyringRefused_;
}

void App::lookAtKeyringAgain(const string& key, const char* credential) {
  if (keyringRefused_ && !key.empty())
    keyringRefused_ = CredentialStore::lookup(credential).status != CredentialReadStatus::Found;
}

void App::reportScanWithoutDetails() {
  setMessage("Scanned without details, the keyring is locked. Unlock it and start Inventatory again", 7,
             UiMessageSeverity::Warning);
}

// Runs when a created part's lookup ends. A part still holding placeholder names is not printed.
void App::finishScanAutoPrint(const string& itemId, bool detailsFound) {
  const auto pending = find(scanAutoPrintPending_.begin(), scanAutoPrintPending_.end(), itemId);
  if (pending == scanAutoPrintPending_.end()) return;
  scanAutoPrintPending_.erase(pending);
  if (!settings_.autoPrintScannedLabels) return;

  const auto* item = store_.findById(itemId);
  if (item == nullptr) return;

  if (!detailsFound || app_actions::isScanPlaceholderName(item->partName)) {
    const string message = "No label printed, because your stores didn't find the scanned part";
    setMessage(message, 6, UiMessageSeverity::Warning);
    logActivity("scan", message);
    dirty_ = true;
    return;
  }
  if (!printerService_.hasConfiguredPrinter()) {
    setMessage("No label printed. Choose your label printer in the settings first", 4);
    dirty_ = true;
    return;
  }
  waitingLabels_.push_back({itemId});
}

void App::processScanDigiKeyEnrichment() {
  if (scanDigiKeyEnrichmentFuture_.valid()) {
    if (scanDigiKeyEnrichmentFuture_.wait_for(chrono::seconds(0)) != future_status::ready) return;
    auto result = scanDigiKeyEnrichmentFuture_.get();
    if (result.keyringRefused) keyringRefused_ = true;
    if (!workspaceIsCurrent(result.workspaceGeneration)) {
      return;
    }
    if (!settings_.digiKeyEnabled) {
      result.details.reset();
      result.error.clear();
    }
    if (result.details) {
      if (auto* item = store_.findById(result.itemId); item != nullptr) {
        // Reconcile now, so a label printed next shows the merged part's slot.
        const bool merged = mergeDigiKeyMetadata(*item, *result.details);
        const bool placed = reconcileRackAssignment(store_, *item);
        saveItemOffers(*item, kVendorProviderDigiKey, result.details->offers);
        if (merged) logActivity("scan", "Synced DigiKey metadata for " + item->partName);
        if (merged || placed) saveState("digikey", result.itemId, "DigiKey enrichment");
        if (merged || placed) stockHasChanged();
      }
    } else if (!result.error.empty()) {
      // Silent without DigiKey credentials; only an attempted, failed lookup is shown.
      const auto shortError = result.error.size() > 80 ? result.error.substr(0, 77) + "..." : result.error;
      const auto message = "DigiKey couldn't find the scanned part: " + shortError;
      setMessage(message, 5, UiMessageSeverity::Warning);
      logActivity("scan", message);
      dirty_ = true;
    }
    finishScanAutoPrint(result.itemId, result.details.has_value());
    if (result.keyringRefused && hasStoredDigiKeySecret_) reportScanWithoutDetails();
  }
  if (scanDigiKeyEnrichmentQueue_.empty()) return;
  const auto [itemId, lookup] = scanDigiKeyEnrichmentQueue_.front();
  scanDigiKeyEnrichmentQueue_.pop_front();
  // Without the secret there is nothing to ask DigiKey with, and the next bag would ask for the password again.
  if (keyringRefused_) {
    finishScanAutoPrint(itemId, false);
    if (hasStoredDigiKeySecret_) reportScanWithoutDetails();
    return;
  }
  const auto context = currentWorkspaceContext();
  if (context == nullptr) return;
  const auto generation = context->generation;
  scanDigiKeyEnrichmentFuture_ = async(launch::async, [itemId, lookup, generation] {
    ScanDigiKeyEnrichmentResult result;
    result.itemId = itemId;
    result.workspaceGeneration = generation;
    // Credential reads can block on a locked keyring, so they run off the UI thread.
    result.keyringRefused = CredentialStore::lookup(kDigiKeySecretCredentialName).status ==
                            CredentialReadStatus::Unavailable;
    if (result.keyringRefused) return result;
    const auto config = loadDigiKeyConfig();
    if (!config.valid()) return result;
    DigiKeyApiClient client(config);
    result.details = client.fetchProductDetails(lookup, &result.error);
    if (!result.details && result.error.empty()) {
      result.error = "DigiKey didn't answer";
    }
    return result;
  });
}

void App::beginDigiKeyRefresh() {
  if (!settings_.digiKeyEnabled) {
    setMessage("DigiKey is off. You can turn it on in the settings", 4);
    return;
  }
  beginSupplierRefresh(
      digiKeyRefresh_, "DigiKey",
      [this]() -> unique_ptr<DigiKeyApiClient> {
        auto api = createDigiKeyApi();
        if (api.client == nullptr) setMessage("Couldn't ask DigiKey: " + api.error, 5);
        return move(api.client);
      },
      [](const InventoryItem& item) -> optional<string> {
        auto lookup = digiKeyRefreshLookup(item);
        if (lookup.empty()) return nullopt;
        return lookup;
      },
      "No inventory items with a DigiKey identifier were found");
}

void App::writeDigiKeyAnswers() {
  auto& run = digiKeyRefresh_;
  for (const auto& answer : run.found) {
    auto* item = store_.findById(answer.itemId);
    if (!answer.details) {
      ++run.errors;
      run.lastError = answer.error.empty() ? "DigiKey has no details for this part" : answer.error;
    } else if (item == nullptr) {
      run.lastError = "A part was deleted in the meantime";
    } else if (run.numberHasChanged(item->id, digiKeyRefreshLookup(*item))) {
      ++run.leftAlone;
    } else {
      if (mergeDigiKeyMetadata(*item, *answer.details)) run.changed = true;
      // The lookup already carried the prices, so they are saved without another request.
      saveItemOffers(*item, kVendorProviderDigiKey, answer.details->offers);
      ++run.succeeded;
    }
  }
  saveStoreAnswers(run, "digikey", "DigiKey");
}

void App::writeStoreAnswers() {
  writeDigiKeyAnswers();
  writeTmeAnswers();
  writeMouserAnswers();
}

void App::processDigiKeyRefresh() {
  auto& run = digiKeyRefresh_;
  if (run.future.valid()) {
    auto result = run.takeResult();
    if (!result) return;
    if (!workspaceIsCurrent(result->workspaceGeneration)) {
      run.queue.clear();
      run.client.reset();
      return;
    }
    if (!settings_.digiKeyEnabled) dropDetails(*result, "DigiKey");
    ++run.completed;
    // A reached limit would fail the rest the same way; drop the run.
    if (!result->details && isVendorLimitMessage(result->error)) run.queue.clear();
    run.found.push_back(move(*result));
    if (run.timeToWrite()) writeDigiKeyAnswers();
    if (run.queue.empty()) {
      run.client.reset();
      finishSupplierRefresh(refreshWords("DigiKey", run.succeeded, 0, run.errors, run.leftAlone));
      return;
    }
  }
  const bool started = run.startNext([](DigiKeyApiClient& client, const string& lookup, DigiKeyRefreshResult& result) {
    if (const auto details = client.fetchProductDetails(lookup, &result.error); details) {
      result.details = *details;
    }
  });
  if (started) dirty_ = true;
}

void App::finishSupplierRefresh(const string& summary) {
  logActivity("sync", summary);
  setMessage(summary, 8);
  dirty_ = true;
}

}  // namespace inventatory
