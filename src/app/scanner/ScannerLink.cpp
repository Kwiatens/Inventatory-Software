// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - the one place where the Scan R1 server's threads and the main loop meet.

#include "app/scanner/ScannerLink.h"

#include "core/inventory/Inventory.h"

#include <algorithm>
#include <utility>

namespace inventatory {

using namespace std;

namespace {
constexpr size_t kContactLimit = 256;
constexpr size_t kQuickLabelResultLimit = 64;
}  // namespace

bool ScannerLink::handleSync(const DeviceSyncRequest& request, DeviceSyncResponse& response, string& error) {
  shared_ptr<const WorkspaceContext> workspace;
  {
    lock_guard<mutex> lock(mutex_);
    workspace = workspace_;
  }
  if (workspace == nullptr) {
    error = "Inventatory workspace is unavailable";
    return false;
  }
  DeviceStatusReport status;
  status.deviceId = request.deviceId;
  status.firmwareVersion = request.firmwareVersion;
  status.rssi = request.rssi;
  const bool accepted = acceptDeviceSyncEvents(workspace->paths.inventory, request, response, error);
  // Accepted scans are in the inbox now and are counted there.
  const auto delivered = accepted ? static_cast<int>(response.acceptedEventIds.size()) : 0;
  status.pendingEventCount = max(0, request.queueDepth - delivered);
  {
    lock_guard<mutex> lock(mutex_);
    if (contacts_.size() >= kContactLimit) contacts_.erase(contacts_.begin());
    contacts_.push_back({status, workspace->generation});
  }
  if (delivered > 0) scansArrived_.store(true);
  inboxHint_.store(true);
  if (!accepted) return false;
  if (request.hasLookup) {
    response.lookupResult = lookupDeviceItem(workspace->paths.inventory, request.lookup);
    response.hasLookupResult = true;
  }
  {
    lock_guard<mutex> lock(mutex_);
    response.hasQuickLabels = true;
    response.quickLabelRevision = quickLabelRevision_;
    response.quickLabelPresets = quickLabels_;
  }
  if (request.hasQuickLabelPrint) {
    response.hasQuickLabelPrintResult = true;
    response.quickLabelPrintResult = printQuickLabel(request.quickLabelPrint, request.deviceId, *workspace);
  }
  response.firmwareOffer = firmware_.offersTo(request.firmwareVersion);
  return true;
}

DeviceQuickLabelPrintResult ScannerLink::printQuickLabel(const DeviceQuickLabelPrintRequest& request,
                                                         const string& deviceId, const WorkspaceContext& workspace) {
  DeviceQuickLabelPrintResult result;
  PrinterJob job;
  job.kind = PrinterJobKind::PrintWire;
  job.workspaceGeneration = workspace.generation;
  QuickLabelPrintCacheIdentity identity;
  identity.request = request;
  identity.deviceId = deviceId;
  identity.workspaceGeneration = workspace.generation;
  {
    lock_guard<mutex> lock(mutex_);
    const bool known = request.presetIndex >= 1 && request.presetIndex <= static_cast<int>(quickLabels_.size());
    if (known) identity.labelText = quickLabels_[static_cast<size_t>(request.presetIndex - 1)];
    const auto previous = quickLabelResults_.find(request.requestId);
    if (previous != quickLabelResults_.end()) {
      // The scanner polls, or repeats a request whose reply was lost.
      if (quickLabelPrintCacheIdentityMatches(previous->second.identity, identity)) return previous->second.result;
      // Request id reused for another operation: drop the old entry but keep its order slot.
      quickLabelResults_.erase(previous);
    }
    if (request.revision != quickLabelRevision_) {
      result = {request.requestId, "failed", "stale_presets", "Refresh quick labels"};
    } else if (!known) {
      result = {request.requestId, "failed", "missing_preset", "Quick label not found"};
    } else if (trim(printerName_).empty()) {
      result = {request.requestId, "failed", "printer_unconfigured", "No printer configured"};
    } else {
      result = {request.requestId, "pending", "queued", "Label queued; poll with the same requestId"};
    }
    job.printerName = printerName_;
  }
  // Stored before the job is queued: the main loop may finish it at any moment after that.
  storeQuickLabelResult(result, identity);
  if (result.status != "pending") return result;

  job.text = identity.labelText;
  job.quickLabel = identity;
  if (!printer_.add(move(job))) {
    result = {request.requestId, "failed", "printer_queue_full", "Printer queue is full"};
    storeQuickLabelResult(result, identity);
  }
  return result;
}

void ScannerLink::storeQuickLabelResult(const DeviceQuickLabelPrintResult& result,
                                        const QuickLabelPrintCacheIdentity& identity) {
  if (result.requestId.empty() || identity.workspaceGeneration == 0 ||
      identity.request.requestId != result.requestId) {
    return;
  }
  lock_guard<mutex> lock(mutex_);
  const auto known = quickLabelResults_.find(result.requestId);
  // A late result from an older operation must not overwrite a newer one with the same id.
  if (known != quickLabelResults_.end() && !quickLabelPrintCacheIdentityMatches(known->second.identity, identity)) {
    return;
  }
  quickLabelResults_[result.requestId] = {identity, result};
  if (find(quickLabelOrder_.begin(), quickLabelOrder_.end(), result.requestId) == quickLabelOrder_.end()) {
    quickLabelOrder_.push_back(result.requestId);
  }
  while (quickLabelOrder_.size() > kQuickLabelResultLimit) {
    const auto evict = find_if(quickLabelOrder_.begin(), quickLabelOrder_.end(), [&](const string& id) {
      const auto entry = quickLabelResults_.find(id);
      return entry == quickLabelResults_.end() || entry->second.result.status != "pending";
    });
    if (evict == quickLabelOrder_.end()) break;
    quickLabelResults_.erase(*evict);
    quickLabelOrder_.erase(evict);
  }
}

void ScannerLink::openWorkspace(shared_ptr<const WorkspaceContext> workspace) {
  {
    lock_guard<mutex> lock(mutex_);
    workspace_ = move(workspace);
  }
  forgetQuickLabels();
}

void ScannerLink::setQuickLabels(vector<string> presets, uint32_t revision) {
  lock_guard<mutex> lock(mutex_);
  quickLabels_ = move(presets);
  quickLabelRevision_ = revision;
}

void ScannerLink::setPrinter(string name) {
  lock_guard<mutex> lock(mutex_);
  printerName_ = move(name);
}

vector<ScannerContact> ScannerLink::takeContacts() {
  lock_guard<mutex> lock(mutex_);
  return exchange(contacts_, {});
}

void ScannerLink::dropContacts() {
  lock_guard<mutex> lock(mutex_);
  contacts_.clear();
}

void ScannerLink::quickLabelEnded(const QuickLabelPrintCacheIdentity& label, bool printed, const string& error) {
  const auto& requestId = label.request.requestId;
  storeQuickLabelResult(printed ? DeviceQuickLabelPrintResult{requestId, "completed", "", "Label sent"}
                                : DeviceQuickLabelPrintResult{requestId, "failed", "printer_failed", error},
                        label);
}

void ScannerLink::printingStopped(const string& interruptedRequestId) {
  lock_guard<mutex> lock(mutex_);
  for (auto& [requestId, entry] : quickLabelResults_) {
    if (entry.result.status != "pending") continue;
    entry.result.status = "failed";
    if (!interruptedRequestId.empty() && requestId == interruptedRequestId) {
      // The print may have reached the printer. "failed" is terminal: no re-send.
      entry.result.code = "cancelled";
      entry.result.message = "Printing was cancelled before the label was confirmed";
    } else {
      entry.result.code = "workspace_changed";
      entry.result.message = "Printing was cancelled while the workspace changed";
    }
  }
}

void ScannerLink::forgetQuickLabels() {
  lock_guard<mutex> lock(mutex_);
  quickLabelResults_.clear();
  quickLabelOrder_.clear();
}

}  // namespace inventatory
