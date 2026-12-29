// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "support/TestSupport.h"
#include "fuzz/FuzzTargets.h"
#include "support/InventoryFixtures.h"

#include "core/bom/BomMatch.h"
#include "core/bom/BomPickPlan.h"
#include "core/inventory/Inventory.h"
#include "core/scanner/InventatoryScanFirmware.h"
#include "core/scanner/InventatoryScanProtocol.h"
#include "import/bom/BomImport.h"
#include "import/csv/CsvFormat.h"
#include "import/csv/CsvReader.h"
#include "import/digikey/DigiKeyCsvImport.h"
#include "platform/scanner/HttpServerProtocolInternal.h"
#include "platform/system/UpdateService.h"

using namespace inventatory;
using namespace std;

namespace inventatory_test {

namespace {

const vector<InventoryItem>& stock() {
  static const auto items = makeSampleInventory();
  return items;
}

// An order file: whatever is offered for import can be saved and read back.
void fuzzCsv(const string& input) {
  string text;
  string error;
  if (!decodeCsvBytes(input, text, error)) return;
  assert(isValidUtf8(text));
  detectCsvFormat(text);
  const auto result = parseDigiKeyCsvText(text, stock());
  if (!result.ok) return;
  for (const auto& candidate : result.candidates) {
    assert(candidate.item.quantity >= 0);
    InventoryItem reopened;
    assert(deserializeItemStrict(serializeItem(candidate.item), reopened));
    assert(sameItemRecord(candidate.item, reopened));
  }
}

// A parts list: it can be compared with the stock, and never takes more than there is or a negative number.
void fuzzBom(const string& input) {
  string text;
  string error;
  if (!decodeCsvBytes(input, text, error)) return;
  const auto bom = parseBomText(text, "fuzz");
  if (!bom.ok) return;
  for (const auto& line : bom.lines) {
    assert(line.quantityPerBoard >= 0);
    assert(!bomLineKey(line).empty());
  }
  // Comparing takes time for each line, and no real board has this many different parts.
  if (bom.lines.size() > 200) return;
  InventoryStore store;
  store.items() = stock();
  // Every line uses the same part, so they have to share it.
  const auto& part = store.items().front();
  map<string, string> confirmed;
  for (const auto& line : bom.lines) {
    confirmed[bomLineKey(line)] = encodeBomConfirmation({part.id, bomItemFingerprint(part)});
  }
  const auto analysis = analyzeBom(bom, store.items(), 999, confirmed);
  assert(analysis.matches.size() == analysis.lines.size());
  assert(analysis.totalPieces >= 0);
  int taken = 0;
  for (const auto& stop : planBomPicks(analysis, store).stops) {
    for (const auto& pick : stop.picks) taken += pick.quantity;
  }
  assert(taken <= part.quantity);
}

// What a scanner, or anything else in the network, sends to the app.
void fuzzScanner(const string& input) {
  string error;
  DeviceSyncRequest request;
  if (parseDeviceSyncRequestJson(input, request, error)) {
    assert(!request.deviceId.empty());
    assert(request.events.size() <= static_cast<size_t>(kInventatoryScanQueueLimit));
    for (const auto& event : request.events) assert(!event.eventId.empty());
    // The app answers with the ids that it was given.
    DeviceSyncResponse response;
    response.requestId = request.requestId;
    for (const auto& event : request.events) response.acceptedEventIds.push_back(event.eventId);
    deviceSyncResponseJson(response);
  }
  ScanFirmwareOfferRequest offer;
  parseScanFirmwareOfferJson(input, offer, error);
  ScanFirmwareChunkRequest chunk;
  parseScanFirmwareChunkJson(input, chunk, error);
  ScanFirmwareStatusReport status;
  parseScanFirmwareStatusJson(input, status, error);

  using namespace http_server_detail;
  string method, target, version;
  HttpHeaderMap headers;
  if (!parseHttpHeaders(input, method, target, version, headers)) return;
  size_t length = 0;
  parseContentLength(headers, length);
  headerCounter(headers);
}

// The list of releases, the checksums and the scanner's update package.
void fuzzUpdate(const string& input) {
  const auto release = parseReleaseMetadata(input, "0.1.0", "Kwiatens/Inventatory-Software");
  if (release.updateAvailable) assert(isVersionNewer(release.latestVersion, "0.1.0"));
  string hash;
  if (parseSha256Checksum(input, kUpdateArchiveAsset, hash)) assert(hash.size() == 64);
  isVersionNewer(input, "0.1.0");

  // The private half of this key is gone, so the only package that passes is update/signed-package.ota.
  ScanFirmwareKey key;
  assert(
      scanFirmwareKeyFromHex("045c889fa6801904a1d87aa95ccd35c62e476054f348fe36a577122b1635a8e72c"
                             "bd8852087d31b7174163d456b98b5c09ee769429cbb8d86576b2dba7c2a780c1",
                             key));
  ScanFirmwarePackage package;
  string error;
  if (parseScanFirmwarePackage(input, {key}, package, error)) {
    assert(package.version == "0.2.0");
    assert(package.image.size() == 120);
  }
}

}  // namespace

const vector<FuzzTarget>& fuzzTargets() {
  static const vector<FuzzTarget> targets = {
      {"csv", fuzzCsv},
      {"bom", fuzzBom},
      {"scanner", fuzzScanner},
      {"update", fuzzUpdate},
  };
  return targets;
}

}  // namespace inventatory_test
