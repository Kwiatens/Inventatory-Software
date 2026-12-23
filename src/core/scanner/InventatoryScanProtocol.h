// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory Scanner R1 protocol types, validation, persistence, and stock mutation rules.

#pragma once

#include "core/inventory/Inventory.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace inventatory {

constexpr int kInventatoryScanTransportProtocolVersion = 1;
// Scans one R1 can hold while the PC is away (OutboxStore::kCapacity in the firmware).
constexpr int kInventatoryScanQueueLimit = 128;

// Matches the Scan R1 firmware's kMaxHttpBodyBytes. The firmware holds a second copy
// while checking the MAC, so every valid response must fit.
constexpr std::size_t kInventatoryScanResponseBodyLimit = 8192U;
constexpr std::size_t kInventatoryScanResponseTextLimit = 256U;
constexpr std::size_t kInventatoryScanResponseLocationLimit = 128U;

struct InventatoryScanConfig {
  std::string deviceId;
  std::string token;
  std::string fallbackHost;
  std::uint16_t fallbackPort = 0;
  bool setupComplete = false;

  bool paired() const;
};

struct DeviceQuantityRequest {
  std::string deviceId;
  std::string requestId;
  std::string code;
  int delta = 0;
};

struct DeviceScanRequest {
  std::string deviceId;
  std::string requestId;
  std::string code;
  int quantity = 1;
};

struct DeviceDebugReport {
  std::string deviceId;
  std::string requestId;
  std::string level;
  std::string message;
};

struct DeviceQuantityResult {
  int httpStatus = 400;
  bool ok = false;
  std::string error;
  std::string item;
  int requestedDelta = 0;
  int appliedDelta = 0;
  int quantity = 0;
};

// A request id replays only for the same request in the same workspace generation.
struct DeviceQuantityCacheEntry {
  DeviceQuantityRequest request;
  std::uint64_t workspaceGeneration = 0;
  DeviceQuantityResult result;
};

struct DeviceStatusReport {
  std::string deviceId;
  std::string firmwareVersion;
  int rssi = 0;
  std::string debug;
  int protocolVersion = 0;
  std::string mode;
  int pendingEventCount = 0;  // still queued on the scanner, without the ones this request delivered
};

struct DeviceSyncEvent {
  std::string eventId;
  std::string type;
  std::string code;
  int value = 0;
  // Set from the inbox. Not on the wire: the authenticated envelope already names the sender.
  std::string deviceId;
};

struct DeviceSyncEventRecord {
  DeviceSyncEvent event;
  std::string deviceId;
  std::string state;
  std::string resultStatus;
  std::string resultCode;
  std::string resultMessage;
  time_t receivedAt = 0;
  time_t completedAt = 0;
  bool acknowledged = false;
};

struct DeviceLookupRequest {
  std::string lookupId;
  std::string code;
};

struct DeviceLookupResult {
  std::string lookupId;
  std::string status;
  std::string itemName;
};

constexpr std::size_t kQuickLabelPresetLimit = 12;
constexpr std::size_t kQuickLabelPresetTextLimit = 24;

struct DeviceQuickLabelPrintRequest {
  std::string requestId;
  int presetIndex = 0;  // One-based index in the published ordered list.
  std::uint32_t revision = 0;
};

struct DeviceQuickLabelPrintResult {
  std::string requestId;
  std::string status;
  std::string code;
  std::string message;
};

struct DeviceSyncRequest {
  int protocolVersion = 0;
  std::string requestId;
  std::string deviceId;
  std::string firmwareVersion;
  std::string mode;
  int rssi = 0;
  int queueDepth = 0;
  std::vector<DeviceSyncEvent> events;
  std::vector<std::string> resultAcks;
  bool hasLookup = false;
  DeviceLookupRequest lookup;
  bool hasQuickLabelPrint = false;
  DeviceQuickLabelPrintRequest quickLabelPrint;
};

struct DeviceSyncResult {
  std::string resultId;
  std::string eventId;
  std::string deviceId;
  std::string status;
  bool existing = false;
  std::string itemName;
  int requestedDelta = 0;
  int appliedDelta = 0;
  int quantity = 0;
  std::string location;
  std::string code;
  std::string message;
};

struct DeviceSyncResponse {
  int protocolVersion = kInventatoryScanTransportProtocolVersion;
  std::string requestId;
  std::vector<std::string> acceptedEventIds;
  std::vector<DeviceSyncResult> results;
  bool hasLookupResult = false;
  DeviceLookupResult lookupResult;
  bool hasQuickLabels = false;
  std::uint32_t quickLabelRevision = 0;
  std::vector<std::string> quickLabelPresets;
  bool hasQuickLabelPrintResult = false;
  DeviceQuickLabelPrintResult quickLabelPrintResult;
  // A hint that a firmware update is waiting. The scanner still asks the firmware offer route first.
  bool firmwareOffer = false;
  // Per-device inbox plus outcomes still waiting to be shown on the R1.
  int pendingCount = 0;
  int pendingSeconds = 0;
};

bool loadInventatoryScanConfig(const std::filesystem::path& path, InventatoryScanConfig& config);
bool saveInventatoryScanConfig(const std::filesystem::path& path, const InventatoryScanConfig& config);
std::string generateInventatoryScanToken();
std::filesystem::path inventatoryScanReplayStatePath(const std::filesystem::path& workspaceDirectory);

std::string deviceRequestMac(const std::string& token, const std::string& method, const std::string& path,
                             const std::string& deviceId, std::uint64_t counter, const std::string& body);
std::string deviceResponseMac(const std::string& token, std::uint64_t counter, int status,
                              const std::string& body);
std::string deviceTransportStateFingerprint(const std::string& token);

bool parseDeviceSyncRequestJson(const std::string& body, DeviceSyncRequest& request, std::string& error);
std::string deviceSyncResponseJson(const DeviceSyncResponse& response);
// Call when a scanner is given a new token for this workspace, and after a restore. The scanner may still
// hold scans made for another workspace, or ones this older copy no longer knows it applied. Until it
// reports an empty queue, its new scans are recorded as failed with kDeviceScanNeedsReview and wait for
// decideHeldDeviceScans(), and none changes stock by itself. After a restore the scans already waiting in
// the restored copy are held too: they may have been applied after the backup was made.
enum class DeviceScanHold { NewScans, NewAndWaitingScans };
bool holdDeviceScansForReview(const std::filesystem::path& databasePath, DeviceScanHold hold = DeviceScanHold::NewScans);
inline constexpr const char* kDeviceScanNeedsReview = "needs_review";
bool acceptDeviceSyncEvents(const std::filesystem::path& databasePath, const DeviceSyncRequest& request,
                            DeviceSyncResponse& response, std::string& error);
std::vector<DeviceSyncEvent> loadPendingDeviceSyncEvents(const std::filesystem::path& databasePath,
                                                         std::size_t limit = 4);
std::vector<DeviceSyncEventRecord> loadDeviceSyncEventRecords(const std::filesystem::path& databasePath,
                                                              std::size_t limit = 64);
// The scan was refused and waits for the user to retry or discard it.
bool deviceSyncEventFailed(const DeviceSyncEventRecord& record);
// The failed scan is one the hold kept back, not one that went wrong.
bool deviceSyncEventHeld(const DeviceSyncEventRecord& record);
// Both leave held scans alone.
bool retryFailedDeviceSyncEvents(const std::filesystem::path& databasePath, std::size_t& retriedCount);
bool discardFailedDeviceSyncEvents(const std::filesystem::path& databasePath, std::size_t& discardedCount);
// Applies or drops the held scan with `eventId`, or every held scan when it is empty.
enum class HeldScanDecision { Apply, Drop };
bool decideHeldDeviceScans(const std::filesystem::path& databasePath, HeldScanDecision decision,
                           const std::string& eventId, std::size_t& changedCount);
bool completeDeviceSyncEvent(InventoryStore& store, const std::filesystem::path& databasePath,
                              const DeviceSyncResult& result, const InventoryStore* previousStore = nullptr);
// The Scan R1 shows two lines of about 22 characters, so longer names are cut off on the device.
constexpr std::size_t kDeviceItemNameLimit = 40U;
// With a detail at its end the name must fit whole, also after the amount ("+100"), as measured on the screen.
constexpr std::size_t kDeviceDetailedNameLimit = 31U;
// `detail` tells the part from others of the same name (sameNameDetail). It is kept whole and the name gives way.
std::string deviceItemName(const InventoryItem& item, const std::string& detail = {});
DeviceLookupResult lookupDeviceItem(const std::filesystem::path& databasePath,
                                    const DeviceLookupRequest& request);
DeviceQuantityResult applyDeviceQuantity(InventoryStore& store, const DeviceQuantityRequest& request);
DeviceQuantityResult applyDeviceQuantityCached(
    InventoryStore& store, const DeviceQuantityRequest& request,
    std::uint64_t workspaceGeneration,
    std::unordered_map<std::string, DeviceQuantityCacheEntry>& cache, std::deque<std::string>& order,
    std::size_t maxEntries = 64);
std::string statusResultJson(bool ok, const std::string& error = {});

}  // namespace inventatory
