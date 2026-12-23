// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - scanner device event, status, and request actions.

#include "App.h"
#include "app/common/AppActionSupport.h"

#include "import/csv/CsvFormat.h"
#include "core/storage/InventorySqlite.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/security/CredentialStore.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace inventatory {

using namespace std;
using namespace app_actions;

void App::enqueueDeviceStatus(const DeviceStatusReport& report, WorkspaceGeneration workspaceGeneration) {
  lock_guard<mutex> lock(deviceQueueMutex_);
  if (deviceStatusQueue_.size() >= kDeviceStatusQueueLimit) {
    deviceStatusQueue_.erase(deviceStatusQueue_.begin());
  }
  deviceStatusQueue_.push_back({report, workspaceGeneration});
}

bool App::handleDeviceSync(const DeviceSyncRequest& request, DeviceSyncResponse& response, string& error) {
  const auto context = currentWorkspaceContext();
  if (context == nullptr) {
    error = "Inventatory workspace is unavailable";
    return false;
  }
  DeviceStatusReport status;
  status.deviceId = request.deviceId;
  status.firmwareVersion = request.firmwareVersion;
  status.rssi = request.rssi;
  const bool accepted = acceptDeviceSyncEvents(context->paths.inventory, request, response, error);
  // Accepted scans are in the inbox now and are counted there.
  const auto delivered = accepted ? static_cast<int>(response.acceptedEventIds.size()) : 0;
  status.pendingEventCount = max(0, request.queueDepth - delivered);
  enqueueDeviceStatus(status, context->generation);
  if (delivered > 0) deviceEventsArrived_.store(true);
  deviceSyncEventsHint_.store(true);
  if (!accepted) return false;
  if (request.hasLookup) {
    response.lookupResult = lookupDeviceItem(context->paths.inventory, request.lookup);
    response.hasLookupResult = true;
  }
  {
    lock_guard<mutex> lock(quickLabelMutex_);
    response.hasQuickLabels = true;
    response.quickLabelRevision = settings_.quickLabelRevision;
    response.quickLabelPresets = settings_.quickLabelPresets;
  }
  if (request.hasQuickLabelPrint) {
    response.hasQuickLabelPrintResult = true;
    printDeviceQuickLabel(request.quickLabelPrint, request.deviceId, context->generation,
                          response.quickLabelPrintResult);
  }
  response.firmwareOffer = scanFirmware_.offersTo(request.firmwareVersion);
  return true;
}

void App::refreshDeviceEventRecords() {
  auto records = loadDeviceSyncEventRecords(inventoryPath_, 512);
  keepSettingsRow([&] { deviceEventRecords_ = move(records); });
  dirty_ = true;
}

string App::outstandingScansText() const {
  const auto waiting = static_cast<int>(loadPendingDeviceSyncEvents(inventoryPath_, 2 * kInventatoryScanQueueLimit).size()) + deviceQueueDepth_;
  if (waiting == 0) return {};
  return voiceCount(waiting, "scan is", "scans are") + " not in stock yet. Let the R1 finish sending first";
}

void App::retryFailedDeviceEvents() {
  size_t retried = 0;
  if (!retryFailedDeviceSyncEvents(inventoryPath_, retried)) {
    setMessage("Unable to reopen failed scanner events", 5);
    return;
  }
  deviceSyncEventsHint_.store(true);
  refreshDeviceEventRecords();
  setMessage(retried == 0 ? "No failed scanner events to retry"
                          : "Reopened " + to_string(retried) + " failed scanner event" +
                                (retried == 1 ? string() : string("s")),
             5);
}

void App::discardFailedDeviceEvents() {
  const auto now = time(nullptr);
  if (settingsConfirmAction_ != "discard-device-events" || now > settingsConfirmUntil_) {
    settingsConfirmAction_ = "discard-device-events";
    settingsConfirmUntil_ = now + 5;
    setMessage("Discarding failed scanner events cannot be undone; activate again within 5 seconds to confirm", 5);
    return;
  }
  settingsConfirmAction_.clear();
  settingsConfirmUntil_ = 0;
  size_t discarded = 0;
  if (!discardFailedDeviceSyncEvents(inventoryPath_, discarded)) {
    setMessage("Unable to discard failed scanner events", 5);
    return;
  }
  refreshDeviceEventRecords();
  setMessage(discarded == 0 ? "No failed scanner events to discard"
                            : "Discarded " + to_string(discarded) + " failed scanner event" +
                                  (discarded == 1 ? string() : string("s")),
             5);
}

void App::applyHeldScans(const string& eventId) {
  size_t changed = 0;
  if (!decideHeldDeviceScans(inventoryPath_, HeldScanDecision::Apply, eventId, changed)) {
    setMessage("Unable to apply the older scans", 5);
    return;
  }
  deviceSyncEventsHint_.store(true);
  refreshDeviceEventRecords();
  setMessage(voiceCount(static_cast<int>(changed), "older scan", "older scans") + " sent to stock", 5);
}

void App::dropHeldScans(const string& eventId) {
  const auto now = time(nullptr);
  auto action = "drop-held-scans:" + eventId;
  if (eventId.empty()) {
    // The second press must cover the same scans as the first, so a scan that arrives in between asks again.
    refreshDeviceEventRecords();
    for (const auto& record : deviceEventRecords_) {
      if (deviceSyncEventHeld(record)) action += record.event.eventId + ",";
    }
  }
  if (settingsConfirmAction_ != action || now > settingsConfirmUntil_) {
    settingsConfirmAction_ = action;
    settingsConfirmUntil_ = now + 5;
    setMessage(string(eventId.empty() ? "Dropping all older scans" : "Dropping this scan") +
                   " cannot be undone. Press again to drop",
               5, UiMessageSeverity::Warning);
    return;
  }
  settingsConfirmAction_.clear();
  settingsConfirmUntil_ = 0;
  size_t changed = 0;
  if (!decideHeldDeviceScans(inventoryPath_, HeldScanDecision::Drop, eventId, changed)) {
    setMessage("Unable to drop the older scans", 5);
    return;
  }
  refreshDeviceEventRecords();
  setMessage(voiceCount(static_cast<int>(changed), "older scan", "older scans") + " dropped", 5);
}

void App::processDeviceSyncEvents() {
  // Held scans never reach the step below, so the list is refreshed when they arrive.
  if (deviceEventsArrived_.exchange(false)) refreshDeviceEventRecords();
  // New events set deviceSyncEventsHint_; the 5 s poll is only a safety net.
  const auto now = chrono::steady_clock::now();
  // The workspace only changes on this thread, so it is still current for the whole step.
  const auto context = currentWorkspaceContext();
  // After a failed commit, wait out the back-off; the hint stays set so the retry runs then.
  if (!scannerStepDue(deviceSyncRetry_, context == nullptr ? 0 : context->generation, deviceSyncEventsHint_,
                      lastDeviceSyncEventPoll_, now)) {
    return;
  }
  if (context == nullptr) return;
  const InventoryStore* saved = persistedStoreValid_ ? &persistedStore_ : nullptr;
  auto step = runScannerEventStep(context->paths.inventory, store_, saved, deviceSyncRetry_, now, context->generation);
  scannerStepFinished(step.outcome, deviceSyncEventsHint_);
  switch (step.outcome) {
    case ScannerEventOutcome::NothingPending:
      return;
    case ScannerEventOutcome::WaitingForSave:
      scannerWaitingForSave_ = true;
      setMessage("Scanner events are waiting for unsaved inventory changes; press R to retry saving", 4,
                 UiMessageSeverity::Warning);
      return;
    case ScannerEventOutcome::MissingDevice:
      setMessage("Inventatory Scan event has no durable device identity; it was left pending", 5);
      return;
    case ScannerEventOutcome::CommitFailed:
      // The event stays in the inbox and is retried with a growing delay.
      setMessage("Inventatory Scan event could not be committed; it stays queued and will be retried", 5,
                 UiMessageSeverity::Warning);
      dirty_ = true;
      return;
    case ScannerEventOutcome::Committed:
      break;
  }
  const auto& result = step.result;
  auto& followUp = step.followUp;
  const auto& affectedItemId = followUp.itemId;
  const bool created = followUp.created;
  // A vendor that is off is not asked, and a new part's label must not wait for it.
  if (!settings_.digiKeyEnabled) followUp.digiKeyProductNumber.clear();
  if (!followUp.digiKeyProductNumber.empty()) {
    scanDigiKeyEnrichmentQueue_.emplace_back(affectedItemId, followUp.digiKeyProductNumber);
  }
  const bool tmeLookupQueued =
      !followUp.tmeSymbol.empty() && enqueueTmeScanLookup(affectedItemId, followUp.tmeSymbol);
  // A created part prints after its lookup settles, so the label has the merged details.
  const bool mouserLookupQueued = !followUp.mouserPartNumber.empty() &&
                                  enqueueMouserScanLookup(affectedItemId, followUp.mouserPartNumber,
                                                          followUp.mouserManufacturer);
  if (created && (!followUp.digiKeyProductNumber.empty() || tmeLookupQueued || mouserLookupQueued)) {
    queueScanAutoPrint(affectedItemId);
  }
  store_ = move(step.committed);
  persistedStore_ = store_;
  persistedStoreValid_ = true;
  refreshInventoryMovements();
  // Skip the full history check: validating it per scanned event would grow with each scan.
  refreshInventoryCommits(true);
  if (result.status == "failed") {
    logActivity("device error", result.message);
  } else {
    logActivity(created ? "scan receive" : "stock receive",
                result.itemName + " changed by " + to_string(result.appliedDelta) + " to " +
                    to_string(result.quantity));
  }
  saveActivitiesChecked();
  refreshDeviceEventRecords();
  dirty_ = true;
}

void App::processDeviceRequests() {
  vector<QueuedDeviceStatus> statuses;
  {
    lock_guard<mutex> lock(deviceQueueMutex_);
    statuses.swap(deviceStatusQueue_);
  }

  for (const auto& queuedStatus : statuses) {
    if (!workspaceIsCurrent(queuedStatus.workspaceGeneration)) continue;
    const auto& status = queuedStatus.report;
    deviceLastSeen_ = time(nullptr);
    deviceFirmwareVersion_ = status.firmwareVersion;
    deviceRssi_ = status.rssi;
    deviceQueueDepth_ = status.pendingEventCount;
    if (trim(inventatoryScanConfig_.deviceId).empty() && !trim(status.deviceId).empty()) {
      keepSettingsRow([&] {
        inventatoryScanConfig_.deviceId = trim(status.deviceId);
        inventatoryScanConfig_.setupComplete = true;
      });
      clearQuickLabelPrintCache();
      saveScannerConfigChecked(true);
      server_.setDeviceCredentials(inventatoryScanConfig_.deviceId, inventatoryScanConfig_.token,
                                   inventatoryScanReplayStatePath(dataPath_));
    }
    dirty_ = true;
  }
}

}  // namespace inventatory
