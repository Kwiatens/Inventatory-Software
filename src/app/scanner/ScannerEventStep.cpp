// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - one step of the Scan R1 event inbox, without the App.

#include "app/scanner/ScannerEventStep.h"

#include "app/common/AppActionSupport.h"
#include "core/inventory/VendorBagCode.h"

#include <algorithm>
#include <ctime>
#include <limits>
#include <utility>

namespace inventatory {

using namespace std;

bool scannerRetryWaiting(const ScannerRetryState& retry, chrono::steady_clock::time_point now) {
  return now < retry.retryAfter;
}

bool scannerStepDue(const ScannerRetryState& retry, bool retryInCurrentWorkspace, atomic<bool>& hint,
                    chrono::steady_clock::time_point& lastPoll, chrono::steady_clock::time_point now) {
  if (retryInCurrentWorkspace && scannerRetryWaiting(retry, now)) return false;
  if (!hint.exchange(false) && now - lastPoll < chrono::seconds(5)) return false;
  lastPoll = now;
  return true;
}

void scannerStepFinished(ScannerEventOutcome outcome, atomic<bool>& hint) {
  if (outcome == ScannerEventOutcome::Committed || outcome == ScannerEventOutcome::CommitFailed) hint.store(true);
}

ScannerEventStep runScannerEventStep(const filesystem::path& inventoryPath, const InventoryStore& live,
                                     const InventoryStore* saved, ScannerRetryState& retry,
                                     chrono::steady_clock::time_point now, uint64_t workspaceGeneration) {
  ScannerEventStep step;
  const auto pending = loadPendingDeviceSyncEvents(inventoryPath, 1);
  if (pending.empty()) return step;
  // Do not apply events over unsaved edits: they would commit under a baseline lacking them and
  // lose the pending draft. They stay queued until the save succeeds or the change is discarded.
  if (saved == nullptr || inventoryHasChanges(*saved, live)) {
    step.outcome = ScannerEventOutcome::WaitingForSave;
    return step;
  }

  const auto& event = pending.front();
  if (event.deviceId.empty()) {
    step.outcome = ScannerEventOutcome::MissingDevice;
    return step;
  }
  auto candidate = live;
  DeviceSyncResult& result = step.result;
  result.resultId = event.eventId + "-result";
  result.eventId = event.eventId;
  result.deviceId = event.deviceId;
  result.status = "failed";
  result.code = "invalid_event";
  result.message = "Invalid inventory event";

  ScannerEventFollowUp followUp;
  if (event.type == "inventory.adjust") {
    DeviceQuantityRequest request{{}, event.eventId, event.code, event.value};
    const auto quantityResult = applyDeviceQuantity(candidate, request);
    result.requestedDelta = event.value;
    result.appliedDelta = quantityResult.appliedDelta;
    result.quantity = quantityResult.quantity;
    result.itemName = quantityResult.item;
    if (quantityResult.ok) {
      result.status = "completed";
      result.code.clear();
      result.message = "Quantity updated";
      if (const auto* item = candidate.findByMachineCode(event.code)) {
        followUp.itemId = item->id;
        result.existing = true;
        result.location = rackLocation(*item, candidate.racks());
        if (result.location.empty()) result.location = item->location;
      }
    } else {
      result.code = quantityResult.httpStatus == 404 ? "unknown_item" : "invalid_quantity";
      result.message = quantityResult.error;
    }
  } else if (event.type == "inventory.receive" && event.value > 0) {
    const auto resolution = resolveScanCode(candidate, event.code);
    if (!resolution.matched) {
      result.code = "scan_unresolved";
      result.message = resolution.message;
    } else if (auto* item = candidate.findById(resolution.itemId)) {
      followUp.itemId = item->id;
      followUp.created = resolution.created;
      result.existing = !resolution.created;
      const int oldQuantity = item->quantity;
      const long long requested = static_cast<long long>(oldQuantity) + event.value;
      item->quantity = static_cast<int>(min<long long>(requested, numeric_limits<int>::max()));
      item->lastUpdated = time(nullptr);
      result.requestedDelta = event.value;
      result.appliedDelta = item->quantity - oldQuantity;
      result.quantity = item->quantity;

      const bool shouldEnrich = resolution.created || trim(item->syncStatus) != "synced" ||
                                app_actions::isScanPlaceholderName(item->partName);
      // Look up only at the vendor the part came from, by the part number the bag code names.
      if (const auto identity = recognizeVendorBagCode(event.code);
          identity.has_value() && shouldEnrich && originProvider(*item) == identity->provider) {
        if (identity->provider == "tme") {
          followUp.tmeSymbol = identity->providerProductNumber;
        } else if (identity->provider == "mouser") {
          followUp.mouserPartNumber = identity->manufacturerPartNumber;
          followUp.mouserManufacturer = identity->manufacturer;
        } else {
          followUp.digiKeyProductNumber = identity->providerProductNumber;
        }
      }
      reconcileRackAssignment(candidate, *item);
      result.itemName = deviceItemName(*item);
      result.location = rackLocation(*item, candidate.racks());
      if (result.location.empty()) result.location = item->location.empty() ? "UNASSIGNED" : item->location;
      // Supplier lookups run after the commit, so a receive is complete here. A later lookup
      // failure is reported by its own handler, not in this result.
      result.status = "completed";
      result.code.clear();
      result.message = resolution.created ? "New item received" : "Existing item updated";
    }
  } else if (event.type == "inventory.receive") {
    result.code = "invalid_quantity";
    result.message = "Received quantity must be positive";
  } else {
    result.code = "unsupported_event";
    result.message = "Unsupported inventory event type";
  }

  // One transaction: the inventory rows, stock movement, history commit and the event result.
  // If it fails nothing is written and the event is still pending for the next try.
  if (!completeDeviceSyncEvent(candidate, inventoryPath, result, saved)) {
    // A failure in another workspace says nothing about this one: start from the first delay.
    if (retry.workspaceGeneration != workspaceGeneration) retry.consecutiveFailures = 0;
    ++retry.consecutiveFailures;
    retry.retryAfter = now + app_actions::deviceSyncRetryDelay(retry.consecutiveFailures);
    retry.workspaceGeneration = workspaceGeneration;
    step.outcome = ScannerEventOutcome::CommitFailed;
    return step;
  }
  retry.consecutiveFailures = 0;
  retry.retryAfter = {};
  step.outcome = ScannerEventOutcome::Committed;
  step.committed = move(candidate);
  step.followUp = move(followUp);
  return step;
}

}  // namespace inventatory
