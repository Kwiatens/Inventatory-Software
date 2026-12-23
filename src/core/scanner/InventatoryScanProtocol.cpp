// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory Scanner R1 protocol types, validation, persistence, and stock mutation rules.

#include "core/scanner/InventatoryScanProtocol.h"
#include "core/scanner/InventatoryScanProtocolPrivate.h"
#include "core/inventory/InventoryInternals.h"
#include "core/inventory/SameNameParts.h"
#include "core/inventory/VendorBagCode.h"
#include "core/parts/PartDescriptor.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <limits>
#include <sstream>

namespace inventatory {

using namespace std;
using namespace scan_protocol_detail;

namespace {

string boundedResponseText(const string& value, size_t limit) {
  size_t end = min(value.size(), limit);
  while (end > 0 && end < value.size() &&
         (static_cast<unsigned char>(value[end]) & 0xC0U) == 0x80U) {
    --end;
  }
  // The budget applies after JSON escaping, where a control character takes six bytes.
  // Keep the longest valid UTF-8 prefix whose escaped form fits.
  while (end > 0 && jsonEscape(value.substr(0, end)).size() > limit) {
    --end;
    while (end > 0 && end < value.size() &&
           (static_cast<unsigned char>(value[end]) & 0xC0U) == 0x80U) {
      --end;
    }
  }
  return value.substr(0, end);
}

bool looksLikeSupportedInventatoryScanCode(const string& code) {
  const auto trimmed = trim(code);
  return !trimmed.empty() &&
         all_of(trimmed.begin(), trimmed.end(), [](unsigned char ch) { return isdigit(ch) != 0; });
}

// Mirrors the R1 firmware's isStandardManufacturerPartNumber(), plus the '*' seen in TME part
// numbers (DS1023-1*40S21). The desktop must accept every shape the device sends.
bool looksLikeManufacturerPartNumber(const string& code) {
  const auto trimmed = trim(code);
  if (trimmed.size() < 2 || trimmed.size() > 64) return false;
  bool hasAlphanumeric = false;
  for (const unsigned char ch : trimmed) {
    if (isalnum(ch) != 0) {
      hasAlphanumeric = true;
      continue;
    }
    if (strchr("-._/+#&,()* ", ch) == nullptr) return false;
  }
  return hasAlphanumeric;
}

bool looksLikeSupportedLookupCode(const string& code) {
  const auto trimmed = trim(code);
  if (looksLikeSupportedInventatoryScanCode(trimmed)) return true;
  return looksLikeManufacturerPartNumber(trimmed);
}

}  // namespace

bool parseDeviceSyncRequestJson(const string& body, DeviceSyncRequest& request, string& error) {
  if (!jsonObjectIsComplete(body)) {
    error = "Invalid JSON request";
    return false;
  }
  const auto protocolVersion = jsonInt(body, "protocolVersion");
  const auto requestId = jsonString(body, "requestId");
  const auto deviceId = jsonString(body, "deviceId");
  const auto firmwareVersion = jsonString(body, "firmwareVersion");
  const auto mode = jsonString(body, "mode");
  const auto rssi = jsonInt(body, "rssi");
  const auto queueDepth = jsonInt(body, "queueDepth");
  if (!protocolVersion || !requestId || trim(*requestId).empty() || !deviceId || trim(*deviceId).empty() ||
      !firmwareVersion || !mode || !rssi || !queueDepth) {
    error = "Missing or invalid sync envelope field";
    return false;
  }
  if (*protocolVersion != kInventatoryScanTransportProtocolVersion) {
    error = "Unsupported protocol version";
    return false;
  }
  if (requestId->size() > 96 || deviceId->size() > 96 || firmwareVersion->size() > 32 || mode->size() > 32 ||
      *queueDepth < 0 || *queueDepth > kInventatoryScanQueueLimit) {
    error = "Sync envelope field is out of range";
    return false;
  }

  DeviceSyncRequest parsed;
  parsed.protocolVersion = *protocolVersion;
  parsed.requestId = *requestId;
  parsed.deviceId = *deviceId;
  parsed.firmwareVersion = *firmwareVersion;
  parsed.mode = *mode;
  parsed.rssi = *rssi;
  parsed.queueDepth = *queueDepth;
  const auto resultAcks = jsonStringArray(body, "resultAcks");
  if (!resultAcks) {
    error = "Invalid result acknowledgements";
    return false;
  }
  parsed.resultAcks = *resultAcks;
  if (parsed.resultAcks.size() > 4 ||
      any_of(parsed.resultAcks.begin(), parsed.resultAcks.end(), [](const string& value) {
        return value.empty() || value.size() > 96;
      })) {
    error = parsed.resultAcks.size() > 4 ? "Too many result acknowledgements"
                                        : "Invalid result acknowledgement";
    return false;
  }

  const auto eventObjects = jsonObjectArray(body, "events");
  if (!eventObjects) {
    error = "Invalid sync events";
    return false;
  }
  for (const auto& object : *eventObjects) {
    const auto eventId = jsonString(object, "eventId");
    const auto type = jsonString(object, "type");
    const auto code = jsonString(object, "code");
    const auto value = jsonInt(object, "value");
    if (!eventId || trim(*eventId).empty() || !type || trim(*type).empty() || !code || trim(*code).empty() ||
        !value || eventId->size() > 96 || type->size() > 48 || code->size() > kMaximumVendorBagCodeBytes) {
      error = "Invalid sync event";
      return false;
    }
    if (any_of(parsed.events.begin(), parsed.events.end(), [&](const DeviceSyncEvent& event) {
          return event.eventId == *eventId;
        })) {
      error = "Duplicate sync event id";
      return false;
    }
    parsed.events.push_back({*eventId, *type, *code, *value, {}});
  }
  if (parsed.events.size() > 4) {
    error = "Too many sync events";
    return false;
  }
  if (const auto lookup = jsonObjectBody(body, "lookup")) {
    const auto lookupId = jsonString(*lookup, "lookupId");
    const auto code = jsonString(*lookup, "code");
    if (!lookupId || trim(*lookupId).empty() || !code || lookupId->size() > 96 || code->size() > 128) {
      error = "Invalid sync lookup";
      return false;
    }
    // A lookup never changes inventory, so a code of unsupported shape is dropped
    // rather than failing the envelope, which carries inventory events.
    if (looksLikeSupportedLookupCode(*code)) {
      parsed.hasLookup = true;
      parsed.lookup = {*lookupId, *code};
    }
  }
  if (const auto print = jsonObjectBody(body, "quickLabelPrint")) {
    const auto printId = jsonString(*print, "requestId");
    const auto presetIndex = jsonInt(*print, "presetIndex");
    const auto revision = jsonInt(*print, "revision");
    if (!printId || trim(*printId).empty() || !presetIndex || !revision || printId->size() > 96 ||
        *presetIndex < 1 || *presetIndex > static_cast<int>(kQuickLabelPresetLimit) || *revision < 1) {
      error = "Invalid quick-label print request";
      return false;
    }
    parsed.hasQuickLabelPrint = true;
    parsed.quickLabelPrint = {*printId, *presetIndex, static_cast<uint32_t>(*revision)};
  }
  request = move(parsed);
  return true;
}

string deviceSyncResponseJson(const DeviceSyncResponse& response) {
  ostringstream out;
  out << "{\"protocolVersion\":" << kInventatoryScanTransportProtocolVersion << ",\"requestId\":\""
      << jsonEscape(response.requestId)
      << "\",\"acceptedEventIds\":[";
  for (size_t index = 0; index < response.acceptedEventIds.size(); ++index) {
    if (index != 0) out << ',';
    out << '"' << jsonEscape(response.acceptedEventIds[index]) << '"';
  }
  out << "],\"pendingCount\":" << response.pendingCount
      << ",\"pendingSeconds\":" << response.pendingSeconds << ",\"results\":[";
  for (size_t index = 0; index < response.results.size(); ++index) {
    if (index != 0) out << ',';
    const auto& result = response.results[index];
    out << "{\"resultId\":\"" << jsonEscape(result.resultId)
        << "\",\"eventId\":\"" << jsonEscape(result.eventId)
        << "\",\"status\":\"" << jsonEscape(result.status)
        << "\",\"existing\":" << (result.existing ? "true" : "false")
        << ",\"itemName\":\""
        << jsonEscape(boundedResponseText(result.itemName, kInventatoryScanResponseTextLimit))
        << "\",\"requestedDelta\":" << result.requestedDelta
        << ",\"appliedDelta\":" << result.appliedDelta
        << ",\"quantity\":" << result.quantity
        << ",\"location\":\""
        << jsonEscape(boundedResponseText(result.location, kInventatoryScanResponseLocationLimit))
        << "\",\"code\":\"" << jsonEscape(result.code)
        << "\",\"message\":\""
        << jsonEscape(boundedResponseText(result.message, kInventatoryScanResponseTextLimit)) << "\"}";
  }
  out << ']';
  if (response.hasLookupResult) {
    out << ",\"lookupResult\":{\"lookupId\":\"" << jsonEscape(response.lookupResult.lookupId)
        << "\",\"status\":\"" << jsonEscape(response.lookupResult.status)
        << "\",\"itemName\":\""
        << jsonEscape(boundedResponseText(response.lookupResult.itemName, kInventatoryScanResponseTextLimit))
        << "\"}";
  }
  if (response.hasQuickLabels) {
    out << ",\"quickLabels\":{\"revision\":" << response.quickLabelRevision << ",\"presets\":[";
    for (size_t index = 0; index < response.quickLabelPresets.size(); ++index) {
      if (index != 0) out << ',';
      out << '"' << jsonEscape(boundedResponseText(response.quickLabelPresets[index], kQuickLabelPresetTextLimit))
          << '"';
    }
    out << "]}";
  }
  if (response.hasQuickLabelPrintResult) {
    const auto& result = response.quickLabelPrintResult;
    out << ",\"quickLabelPrintResult\":{\"requestId\":\"" << jsonEscape(result.requestId)
        << "\",\"status\":\"" << jsonEscape(result.status) << "\",\"code\":\""
        << jsonEscape(result.code) << "\",\"message\":\""
        << jsonEscape(boundedResponseText(result.message, kInventatoryScanResponseTextLimit)) << "\"}";
  }
  // A hint only: the scanner asks the firmware offer route before it shows anything to the user.
  if (response.firmwareOffer) out << ",\"firmwareOffer\":true";
  out << '}';
  return out.str();
}

string deviceItemName(const InventoryItem& item, const string& detail) {
  if (detail.empty()) return item.partName.size() <= kDeviceItemNameLimit ? item.partName : partShortDescription(item);
  if (item.partName.size() + 1 + detail.size() <= kDeviceDetailedNameLimit) return item.partName + " " + detail;
  // Whole words of the short name, as many as fit before the detail.
  auto name = partShortDescription(item);
  while (!name.empty() && name.size() + 1 + detail.size() > kDeviceDetailedNameLimit) {
    const auto space = name.find_last_of(' ');
    name = space == string::npos ? string() : trim(name.substr(0, space));
  }
  return name.empty() ? detail : name + " " + detail;
}

DeviceQuantityResult applyDeviceQuantity(InventoryStore& store, const DeviceQuantityRequest& request) {
  DeviceQuantityResult result;
  result.requestedDelta = request.delta;
  const auto code = trim(request.code);
  if (!looksLikeSupportedInventatoryScanCode(code)) {
    result.httpStatus = 400;
    result.error = "Only numeric machine codes can change stock";
    return result;
  }

  auto& items = store.items();
  const auto itemIt = find_if(items.begin(), items.end(), [&](const InventoryItem& item) {
    return matchesMachineCode(item.machineCode, code);
  });

  if (itemIt == items.end()) {
    result.httpStatus = 404;
    result.error = "Unknown machine code";
    return result;
  }

  auto* item = &*itemIt;
  const auto oldQuantity = item->quantity;
  const long long candidate = static_cast<long long>(oldQuantity) + request.delta;
  const auto newQuantity = static_cast<int>(clamp<long long>(candidate, 0, numeric_limits<int>::max()));
  item->quantity = newQuantity;
  item->lastUpdated = time(nullptr);
  result.httpStatus = 200;
  result.ok = true;
  result.item = deviceItemName(*item, sameNameDetail(*item, items, store.racks()));
  result.appliedDelta = newQuantity - oldQuantity;
  result.quantity = newQuantity;
  return result;
}

DeviceQuantityResult applyDeviceQuantityCached(InventoryStore& store, const DeviceQuantityRequest& request,
                                               uint64_t workspaceGeneration,
                                               unordered_map<string, DeviceQuantityCacheEntry>& cache,
                                               deque<string>& order, size_t maxEntries) {
  const auto cached = cache.find(request.requestId);
  if (cached != cache.end() && cached->second.workspaceGeneration == workspaceGeneration &&
      cached->second.request.deviceId == request.deviceId &&
      cached->second.request.requestId == request.requestId &&
      cached->second.request.code == request.code &&
      cached->second.request.delta == request.delta) {
    return cached->second.result;
  }

  const auto result = applyDeviceQuantity(store, request);
  if (find(order.begin(), order.end(), request.requestId) == order.end()) {
    order.push_back(request.requestId);
  }
  cache[request.requestId] = {request, workspaceGeneration, result};
  while (order.size() > maxEntries) {
    cache.erase(order.front());
    order.pop_front();
  }
  return result;
}

string statusResultJson(bool ok, const string& error) {
  return ok ? string("{\"ok\":true}")
            : string("{\"ok\":false,\"error\":\"") + jsonEscape(error) + "\"}";
}

}  // namespace inventatory
