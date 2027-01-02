// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "app/common/AppActionSupport.h"

#include "import/csv/CsvFormat.h"
#include "core/storage/InventorySqlite.h"
#include "core/text/Voice.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/security/CredentialStore.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

namespace inventatory {

using namespace std;
using namespace app_actions;

void App::refreshDeviceEventRecords() {
  deviceEventRecords_ = loadDeviceSyncEventRecords(inventoryPath_, 512);
  dirty_ = true;
}

string App::outstandingScansText() const {
  const auto waiting = static_cast<int>(
                           loadPendingDeviceSyncEvents(inventoryPath_, 2 * kInventatoryScanQueueLimit).size()) +
                       deviceQueueDepth_;
  if (waiting == 0) return {};
  return voiceCount(waiting, "scan is", "scans are") + " not in your stock yet. Let the scanner finish sending first";
}

void App::retryFailedDeviceEvents() {
  size_t retried = 0;
  if (!retryFailedDeviceSyncEvents(inventoryPath_, retried)) {
    setMessage("Couldn't try the scans again", 5);
    return;
  }
  scannerLink_.inboxHint().store(true);
  refreshDeviceEventRecords();
  setMessage(retried == 0 ? "There are no scans to try again"
                          : "Trying " + voiceCount(static_cast<int>(retried), "scan", "scans") + " again",
             5);
}

void App::discardFailedDeviceEvents() {
  // The yes counts for the scans the user saw, like in dropHeldScans().
  string question = "discard-device-events:";
  refreshDeviceEventRecords();
  for (const auto& record : deviceEventRecords_) {
    if (deviceSyncEventFailed(record) && !deviceSyncEventHeld(record)) question += record.event.eventId + ",";
  }
  if (!saidYes(question)) return;
  size_t discarded = 0;
  if (!discardFailedDeviceSyncEvents(inventoryPath_, discarded)) {
    setMessage("Couldn't drop the scans", 5);
    return;
  }
  refreshDeviceEventRecords();
  setMessage(discarded == 0 ? "There are no scans to drop"
                            : "Dropped " + voiceCount(static_cast<int>(discarded), "scan", "scans"),
             5);
}

void App::applyHeldScans(const string& eventId) {
  size_t changed = 0;
  if (!decideHeldDeviceScans(inventoryPath_, HeldScanDecision::Apply, eventId, changed)) {
    setMessage("Couldn't count the older scans", 5);
    return;
  }
  scannerLink_.inboxHint().store(true);
  refreshDeviceEventRecords();
  setMessage("Counted " + voiceCount(static_cast<int>(changed), "older scan", "older scans"), 5);
}

void App::dropHeldScans(const string& eventId) {
  auto question = "drop-held-scans:" + eventId;
  if (eventId.empty()) {
    // The yes counts for the scans the user saw. If another one arrives before it, the question is a new one.
    refreshDeviceEventRecords();
    for (const auto& record : deviceEventRecords_) {
      if (deviceSyncEventHeld(record)) question += record.event.eventId + ",";
    }
  }
  if (!saidYes(question)) return;
  size_t changed = 0;
  if (!decideHeldDeviceScans(inventoryPath_, HeldScanDecision::Drop, eventId, changed)) {
    setMessage("Couldn't drop the older scans", 5);
    return;
  }
  refreshDeviceEventRecords();
  setMessage("Dropped " + voiceCount(static_cast<int>(changed), "older scan", "older scans"), 5);
}

void App::processDeviceSyncEvents() {
  // Held scans never reach the step below, so the list is refreshed when they arrive.
  if (scannerLink_.takeScansArrived()) refreshDeviceEventRecords();
  // New events set the hint; the 5 s poll is only a safety net.
  const auto now = chrono::steady_clock::now();
  // The workspace only changes on this thread, so it is still current for the whole step.
  const auto context = currentWorkspaceContext();
  // After a failed commit, wait out the back-off; the hint stays set so the retry runs then.
  auto& hint = scannerLink_.inboxHint();
  if (!scannerStepDue(deviceSyncRetry_, context == nullptr ? 0 : context->generation, hint, lastDeviceSyncEventPoll_,
                      now)) {
    return;
  }
  if (context == nullptr) return;
  auto step = runScannerEventStep(context->paths.inventory, store_, inventorySaver_.saved(), deviceSyncRetry_, now,
                                  context->generation);
  scannerStepFinished(step.outcome, hint);
  switch (step.outcome) {
    case ScannerEventOutcome::NothingPending: return;
    case ScannerEventOutcome::WaitingForSave:
      inventorySaver_.holdScans();
      setMessage("Scans are waiting until your last change is saved. Press R to try again", 4,
                 UiMessageSeverity::Warning);
      return;
    case ScannerEventOutcome::MissingDevice:
      setMessage("A scan doesn't say which scanner it came from, so it isn't counted yet", 5);
      return;
    case ScannerEventOutcome::CommitFailed:
      setMessage("A scan couldn't be saved yet. Inventatory tries again by itself", 5, UiMessageSeverity::Warning);
      dirty_ = true;
      return;
    case ScannerEventOutcome::Committed: break;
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
  const bool tmeLookupQueued = !followUp.tmeSymbol.empty() && enqueueTmeScanLookup(affectedItemId, followUp.tmeSymbol);
  // A created part prints after its lookup settles, so the label has the merged details.
  const bool mouserLookupQueued = !followUp.mouserPartNumber.empty() &&
                                  enqueueMouserScanLookup(affectedItemId, followUp.mouserPartNumber,
                                                          followUp.mouserManufacturer);
  if (created && (!followUp.digiKeyProductNumber.empty() || tmeLookupQueued || mouserLookupQueued)) {
    queueScanAutoPrint(affectedItemId);
  }
  const auto slotsBefore = slotStates();
  store_ = move(step.committed);
  noteSlotChanges(slotsBefore);
  inventorySaver_.markSaved(store_);
  refreshInventoryMovements();
  // Skip the full history check: validating it per scanned event would grow with each scan.
  refreshInventoryCommits(true);
  stockHasChanged();
  if (result.status == "failed") {
    logActivity("device error", result.message);
  } else {
    logActivity(created ? "scan receive" : "stock receive", result.itemName + " changed by " +
                                                                to_string(result.appliedDelta) + " to " +
                                                                to_string(result.quantity));
  }
  saveActivitiesChecked();
  refreshDeviceEventRecords();
  dirty_ = true;
}

void App::processDeviceRequests() {
  for (const auto& contact : scannerLink_.takeContacts()) {
    if (!workspaceIsCurrent(contact.workspaceGeneration)) continue;
    const auto& status = contact.report;
    deviceLastSeen_ = time(nullptr);
    deviceFirmwareVersion_ = status.firmwareVersion;
    deviceRssi_ = status.rssi;
    deviceQueueDepth_ = status.pendingEventCount;
    if (trim(inventatoryScanConfig_.deviceId).empty() && !trim(status.deviceId).empty()) {
      inventatoryScanConfig_.deviceId = trim(status.deviceId);
      inventatoryScanConfig_.setupComplete = true;
      saveScannerConfigChecked(true);
      server_.setDeviceCredentials(inventatoryScanConfig_.deviceId, inventatoryScanConfig_.token,
                                   inventatoryScanReplayStatePath(dataPath_));
    }
    dirty_ = true;
  }
}

}  // namespace inventatory
