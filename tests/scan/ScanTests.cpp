// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// What a scanned code means and what it changes.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include "app/common/AppActionSupport.h"
#include "core/inventory/Inventory.h"
#include "core/inventory/VendorBagCode.h"
#include "core/parts/PartDescriptor.h"
#include "core/scanner/InventatoryScanProtocol.h"
#include "platform/tme/TmeApi.h"
#include "platform/tme/TmeVocabulary.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

void testTmeDescriptionBecomesAReadableName() {
  assert(tmeListName("Connector: pin strips; socket; female; data; PIN: 40; THT; straight") ==
         "CONNECTOR PIN STRIPS SOCKET FEMALE DATA PIN 40 THT STRAIGHT");
  assert(tmeListName("Capacitor: ceramic; MLCC; 100nF; 16V; X7R; \xC2\xB1"
                     "10%; SMD; 0603") ==
         "CAPACITOR CERAMIC MLCC 100NF 16V X7R \xC2\xB1"
         "10% SMD 0603");
  // A ratio keeps its colon, and an empty description stays empty.
  assert(tmeListName("  Ratio 1:1;; ;Pitch: 2.54mm ") == "RATIO 1:1 PITCH 2.54MM");
  assert(tmeListName(" ; : ").empty());

  // A connector with a pin count reads as a phrase; without one, or for other parts, the list form stays.
  const vector<Parameter> pitch = {{"Pins", "40"}, {"Pitch", "2.54 mm"}};
  assert(tmeReadableName("Connector: pin strips; socket; female; data; PIN: 40; THT; straight", pitch) ==
         "Female 40 Pin Connector 2.54mm");
  assert(tmeReadableName("Connector: pin header; male; PIN: 6; THT", {}) == "Male 6 Pin Connector");
  assert(tmeReadableName("Connector: wire-board; PIN: 2x20", pitch) == "CONNECTOR WIRE-BOARD PIN 2X20");
  assert(tmeReadableName("Diode: switching; SMD", pitch) == "DIODE SWITCHING SMD");

  TmeProductDetails details;
  details.vendorMetadata.provider = "tme";
  details.vendorMetadata.providerProductNumber = "ZL262-40SG";
  details.productDescription = "Connector: pin strips; socket; female; data; PIN: 40; THT; straight";
  details.vendorMetadata.title = details.productDescription;
  details.parameters = pitch;

  // A new part from a TME record is named in list form.
  InventoryItem fresh;
  fresh.partName = "Scanned TME Item";
  assert(app_actions::mergeTmeMetadata(fresh, details));
  assert(fresh.partName == "Female 40 Pin Connector 2.54mm");

  // A part an earlier version named with the raw description is repaired by the next merge.
  InventoryItem stored;
  stored.partName = details.productDescription;
  stored.vendorMetadata = details.vendorMetadata;
  assert(app_actions::mergeTmeMetadata(stored, details));
  assert(stored.partName == "Female 40 Pin Connector 2.54mm");
  assert(!app_actions::mergeTmeMetadata(stored, details) || stored.partName == fresh.partName);

  // Loading repairs a stored raw name from the parameters it already has, with no TME request. The
  // parameters are in DigiKey's form there, so the pitch is "Pitch - Mating".
  InventoryItem loaded;
  loaded.partName = details.productDescription;
  loaded.vendorMetadata = details.vendorMetadata;
  loaded.parameters = {{"Number of Positions", "40"}, {"Pitch - Mating", "2.54mm"}};
  assert(app_actions::repairTmeName(loaded));
  assert(loaded.partName == "Female 40 Pin Connector 2.54mm");
  assert(!app_actions::repairTmeName(loaded));
  InventoryItem typed = loaded;
  typed.partName = "40 pin female header";
  assert(!app_actions::repairTmeName(typed));

  // A name the user chose is left alone, and so is a part bound to another supplier.
  InventoryItem named;
  named.partName = "40 pin female header";
  named.vendorMetadata = details.vendorMetadata;
  app_actions::mergeTmeMetadata(named, details);
  assert(named.partName == "40 pin female header");
  InventoryItem digikey;
  digikey.partName = details.productDescription;
  digikey.vendorMetadata.provider = "digikey";
  digikey.vendorMetadata.providerProductNumber = "X";
  app_actions::mergeTmeMetadata(digikey, details);
  assert(digikey.partName == details.productDescription);
}

void testDeviceItemNameFitsTheScanR1Screen() {
  // A TME title is too long for the Scan R1 screen, so the device gets the short label.
  InventoryItem tme;
  tme.id = "device-name-tme";
  tme.partName = "Connector: pin strips; socket; female; data; PIN: 40; THT; straight";
  tme.category = "Connectors, Interconnects";
  tme.manufacturer = "CONNFLY";
  tme.sku = "ZL262-40SG";
  tme.machineCode = "0095";
  tme.vendorMetadata.provider = "tme";
  tme.vendorMetadata.providerProductNumber = "ZL262-40SG";
  tme.vendorMetadata.manufacturerPartNumber = "DS1023-1*40S21";
  tme.vendorMetadata.categoryPath = {"Connectors, Interconnects"};
  tme.vendorMetadata.title = tme.partName;
  assert(deviceItemName(tme) == partShortDescription(tme));
  assert(deviceItemName(tme) == "Connector");

  // A name that fits the screen is sent unchanged.
  InventoryItem resistor;
  resistor.partName = "10k resistor";
  assert(deviceItemName(resistor) == "10k resistor");

  // The lookup for a stored long title sends the same short label.
  const auto path = testTempRoot() / "inventatory-device-item-name-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  InventoryStore store;
  store.items().push_back(tme);
  assert(store.save(path));
  const auto found = lookupDeviceItem(path, {"device-name-lookup-1", "ZL262-40SG"});
  assert(found.status == "found");
  assert(found.itemName == "Connector");
}

void testTmeScanEventCommitsAndLooksUp() {
  // The event a TME label scan sends, built from the symbol and manufacturer part number.
  const string code = "PN:ZL262-40SG MPN:DS1023-1*40S21";
  const auto path = testTempRoot() / "inventatory-tme-scan-event-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  InventoryStore persisted;
  ensureInventoryIdentifiers(persisted.items());
  assert(persisted.save(path));
  assert(ensureInventoryCommitHistory(path, persisted));

  DeviceSyncRequest request;
  request.protocolVersion = 1;
  request.requestId = "tme-scan-sync";
  request.deviceId = "device-a";
  request.events = {{"tme-scan-event-1", "inventory.receive", code, 5, ""}};
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(path, request, response, error));

  const auto pending = loadPendingDeviceSyncEvents(path, 1);
  assert(pending.size() == 1);
  auto candidate = persisted;
  const auto resolution = resolveScanCode(candidate, pending.front().code);
  assert(resolution.matched);
  assert(resolution.created);
  auto* item = candidate.findById(resolution.itemId);
  assert(item != nullptr);
  item->quantity += pending.front().value;
  DeviceSyncResult result;
  result.resultId = pending.front().eventId + "-result";
  result.eventId = pending.front().eventId;
  result.deviceId = pending.front().deviceId;
  result.status = "completed";
  result.itemName = item->partName;
  result.requestedDelta = pending.front().value;
  result.appliedDelta = pending.front().value;
  result.quantity = item->quantity;
  assert(completeDeviceSyncEvent(candidate, path, result, &persisted));

  InventoryStore reloaded;
  assert(reloaded.load(path));
  assert(reloaded.items().size() == 1);
  assert(reloaded.items()[0].sku == "ZL262-40SG");
  assert(reloaded.items()[0].quantity == 5);

  // The TME symbol finds the part once it exists; the manufacturer part number never did.
  const auto found = lookupDeviceItem(path, {"tme-lookup-1", "ZL262-40SG"});
  assert(found.status == "found");
  assert(!found.itemName.empty());

  // The lookup after the scan must save, because the device waits on it.
  TmeProductDetails details;
  details.vendorMetadata.provider = "tme";
  details.vendorMetadata.providerProductNumber = "ZL262-40SG";
  details.vendorMetadata.manufacturerPartNumber = "DS1023-1*40S21";
  details.manufacturerPartNumbers = {"DS1023-1*40S21"};
  details.manufacturerName = "CONNFLY";
  details.productDescription = "Connector: wire-board; pin header; 2.54mm";
  details.categoryName = "Connectors";
  details.productUrl = "https://www.tme.eu/details/ZL262-40SG";
  InventoryStore refreshed = reloaded;
  auto* placeholder = refreshed.findById(resolution.itemId);
  assert(placeholder != nullptr);
  assert(app_actions::mergeTmeMetadata(*placeholder, details));
  InventoryCommitDraft refreshDraft;
  refreshDraft.source = "tme";
  refreshDraft.reference = "TME refresh batch";
  refreshDraft.message = "TME refresh batch";
  assert(refreshed.saveWithCommit(path, reloaded, refreshDraft));
  InventoryStore afterRefresh;
  assert(afterRefresh.load(path));
  assert(afterRefresh.findById(resolution.itemId)->vendorMetadata.manufacturerPartNumber == "DS1023-1*40S21");
}

// The main code of the DigiKey bag in the photo, with its 20Z padding, as the scanner forwards it.
void testVendorBagCodeRecognition() {
  const string gs(1, '\x1d');
  const string rs(1, '\x1e');
  const string eot(1, '\x04');
  const string photoBag = "[)>" + rs + "06" + gs + "P445-15749-1-ND" + gs + "1PMLZ2012M3R3HT000" + gs +
                          "30P445-15749-1-ND" + gs + "K" + gs + "1K92776734" + gs + "10K112974125" + gs + "9D2515" +
                          gs + "1TU025C70321" + gs + "11K1" + gs + "4LJP" + gs + "Q3" + gs + "11ZPICK" + gs +
                          "12Z4328045" + gs + "13Z999999" + gs + "20Z" + string(80, '0') + rs + eot;
  const auto digiKey = recognizeVendorBagCode(photoBag);
  assert(digiKey.has_value());
  assert(digiKey->provider == "digikey");
  assert(digiKey->providerProductNumber == "445-15749-1-ND");
  assert(digiKey->manufacturerPartNumber == "MLZ2012M3R3HT000");
  assert(digiKey->productUrl.empty());

  // The TME bag's large QR text.
  const auto tme = recognizeVendorBagCode(
      "QTY:5 PN:0ZCM0010FF2G PO:34115735/9 MFR:BELFUSE MPN:0ZCM0010FF2G CoO:TW RoHS https://www.tme.eu/details/0ZCM0010FF2G");
  assert(tme.has_value());
  assert(tme->provider == "tme");
  assert(tme->providerProductNumber == "0ZCM0010FF2G");
  // The firmware's event code for a TME label whose manufacturer part number carries a '*'.
  const auto tmeStar = recognizeVendorBagCode("PN:ZL262-40SG MPN:DS1023-1*40S21");
  assert(tmeStar.has_value());
  assert(tmeStar->provider == "tme");
  assert(tmeStar->providerProductNumber == "ZL262-40SG");
  assert(tmeStar->manufacturerPartNumber == "DS1023-1*40S21");
  assert(tme->manufacturerPartNumber == "0ZCM0010FF2G");
  assert(tme->productUrl == "https://www.tme.eu/details/0ZCM0010FF2G");

  // The Mouser bag in the photo: no -ND part number, a customer part number and the manufacturer.
  const string mouserPhoto = "[)>" + rs + "06" + gs + "K35194" + gs + "14K003" + gs + "P74279226101" + gs + "Q3" + gs +
                             "11K088863023" + gs + "4LTW" + gs + "1VWurth" + rs + eot;
  const auto mouser = recognizeVendorBagCode(mouserPhoto);
  assert(mouser.has_value());
  assert(mouser->provider == "mouser");
  assert(mouser->providerProductNumber.empty());
  assert(mouser->manufacturerPartNumber == "74279226101");
  assert(mouser->manufacturer == "Wurth");
  // Without the line and invoice fields it is not a Mouser bag; without a part number there is nothing to look up.
  assert(!recognizeVendorBagCode("[)>" + rs + "06" + gs + "P74279226101" + gs + "Q3" + gs + "1VWurth" + rs + eot)
              .has_value());
  assert(!recognizeVendorBagCode("[)>" + rs + "06" + gs + "K35194" + gs + "14K003" + gs + "P74279226101" + gs + "Q3" +
                                 rs + eot)
              .has_value());
  assert(!recognizeVendorBagCode("[)>" + rs + "06" + gs + "K35194" + gs + "14K003" + gs + "P" + gs + "11K088863023" +
                                 gs + "1VWurth" + rs + eot)
              .has_value());
  assert(!recognizeVendorBagCode("[)>" + rs + "06" + gs + "K35194" + gs + "14K003" + gs + "P<b>" + gs + "11K088863023" +
                                 gs + "1VWurth" + rs + eot)
              .has_value());
  // A DigiKey bag keeps its vendor even when it also carries an 11K field.
  assert(recognizeVendorBagCode(photoBag)->provider == "digikey");

  // Not a main code: no envelope on the TME bottom matrix, machine codes, part numbers or URLs.
  for (const char* other :
       {"P0ZCM0010FF2G1P0ZCM0010FF2GQ54LTWK34115735/9", "0002", "Inventatory:R-0002", "311-10.0KHRCT-ND",
        "MLZ2012M3R3HT000", "https://www.digikey.com/en/products/detail/yageo/RC0603FR-0710KL/729604", ""}) {
    assert(!recognizeVendorBagCode(other).has_value());
  }
  // The P field must be a DigiKey number ending in -ND, read as a whole field: "30P" is not "P".
  assert(!recognizeVendorBagCode(digiKeyBagCode("445-15749-1", "MLZ2012M3R3HT000")).has_value());
  assert(!recognizeVendorBagCode(digiKeyBagCode("", "MLZ2012M3R3HT000")).has_value());
  assert(!recognizeVendorBagCode("[)>" + rs + "06" + gs + "30P445-15749-1-ND" + gs + "1PMLZ2012M3R3HT000" + rs + eot)
              .has_value());
  // A manufacturer part number with characters a bag does not print is refused.
  assert(!recognizeVendorBagCode(digiKeyBagCode("445-15749-1-ND", "ML<script>")).has_value());
  // The envelope keeps its separators: a scanner profile that drops them is not recognised.
  assert(!recognizeVendorBagCode("[)>06P445-15749-1-ND1PMLZ2012M3R3HT000").has_value());
  // A code past the device limit is refused.
  assert(!recognizeVendorBagCode(string(kMaximumVendorBagCodeBytes + 1, 'A')).has_value());

  // An item's origin is its recorded vendor; older items fall back to their DigiKey number.
  InventoryItem tmeItem;
  tmeItem.vendorMetadata.provider = "TME";
  assert(originProvider(tmeItem) == "tme");
  InventoryItem legacy;
  legacy.digikeyPartNumber = "445-15749-1-ND";
  assert(originProvider(legacy) == "digikey");
  InventoryItem unbound;
  unbound.sku = "MLZ2012M3R3HT000";
  assert(originProvider(unbound).empty());
}

// A scanned bag creates a part whose origin is the bag's vendor; refresh uses that vendor only.
void testBagScanRecordsOrigin() {
  InventoryStore store;
  const auto code = digiKeyBagCode("445-15749-1-ND", "MLZ2012M3R3HT000");
  const auto created = resolveScanCode(store, code);
  assert(created.matched);
  assert(created.created);
  const auto* item = store.findById(created.itemId);
  assert(item != nullptr);
  assert(originProvider(*item) == "digikey");
  assert(item->vendorMetadata.provider == "digikey");
  assert(item->vendorMetadata.providerProductNumber == "445-15749-1-ND");
  assert(item->vendorMetadata.manufacturerPartNumber == "MLZ2012M3R3HT000");
  assert(item->digikeyPartNumber == "445-15749-1-ND");
  assert(item->partName == "Scanned DigiKey Item");
  assert(app_actions::digiKeyRefreshLookup(*item) == "445-15749-1-ND");
  assert(app_actions::tmeRefreshIdentifier(*item).value.empty());

  // The same bag again matches the part it created.
  const auto again = resolveScanCode(store, code);
  assert(again.matched);
  assert(!again.created);
  assert(again.itemId == created.itemId);
  assert(store.items().size() == 1);

  // A TME bag of another part creates a TME part, which refresh looks up at TME and not at DigiKey.
  const auto tme = resolveScanCode(store,
                                   "QTY:5 PN:0ZCM0010FF2G MPN:0ZCM0010FF2G https://www.tme.eu/details/0ZCM0010FF2G");
  assert(tme.matched && tme.created);
  const auto* tmePart = store.findById(tme.itemId);
  assert(tmePart != nullptr);
  assert(originProvider(*tmePart) == "tme");
  assert(app_actions::digiKeyRefreshLookup(*tmePart).empty());
  assert(app_actions::tmeRefreshIdentifier(*tmePart).value == "0ZCM0010FF2G");

  // A TME label of a DigiKey part already holding that symbol matches the part, not a duplicate.
  InventoryStore withSymbol;
  const auto digiKeyPart = resolveScanCode(withSymbol, code);
  auto* holder = withSymbol.findById(digiKeyPart.itemId);
  assert(holder != nullptr);
  assert(app_actions::setTmeSymbol(*holder, "0ZCM0010FF2G"));
  const auto matched =
      resolveScanCode(withSymbol, "QTY:5 PN:0ZCM0010FF2G MPN:0ZCM0010FF2G https://www.tme.eu/details/0ZCM0010FF2G");
  assert(matched.matched && !matched.created && matched.itemId == digiKeyPart.itemId);
  assert(withSymbol.items().size() == 1);
  assert(originProvider(*holder) == "digikey");
}

// The device sends a bag's full main code; control characters travel as JSON escapes.
void testDeviceEventIdConflictIsRefused() {
  // An event id reused for a different scan must not be acknowledged; a retransmission is fine.
  const auto path = testTempRoot() / "inventatory-device-event-conflict-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  InventoryStore store;
  ensureInventoryIdentifiers(store.items());
  assert(store.save(path));
  assert(ensureInventoryCommitHistory(path, store));

  const string tmeCode = "PN:ZL262-40SG MPN:DS1023-1*40S21";
  DeviceSyncRequest first;
  first.protocolVersion = 1;
  first.requestId = "conflict-1";
  first.deviceId = "device-a";
  first.events = {{"conflict-event-1", "inventory.receive", tmeCode, 5, ""}};
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(path, first, response, error));
  assert(response.acceptedEventIds.size() == 1);

  response = {};
  assert(acceptDeviceSyncEvents(path, first, response, error));
  assert(response.acceptedEventIds.size() == 1);
  assert(loadPendingDeviceSyncEvents(path, 8).size() == 1);

  // The same id with another scan is refused, and the stored scan is left as it was.
  DeviceSyncRequest clash = first;
  clash.requestId = "conflict-2";
  clash.events = {{"conflict-event-1", "inventory.receive", "PN:ZL262-40SG MPN:OTHER", 5, ""}};
  response = {};
  assert(!acceptDeviceSyncEvents(path, clash, response, error));
  assert(error == "Device event id is already used by a different scan");
  assert(response.acceptedEventIds.empty());
  const auto pending = loadPendingDeviceSyncEvents(path, 8);
  assert(pending.size() == 1);
  assert(pending.front().code == tmeCode);
  assert(pending.front().value == 5);

  // A clash behind a new scan in one request: the new scan is accepted, the clash left out.
  DeviceSyncRequest mixed = first;
  mixed.requestId = "conflict-3";
  mixed.events = {{"conflict-event-2", "inventory.receive", "0002", 1, ""},
                  {"conflict-event-1", "inventory.receive", "PN:ZL262-40SG MPN:OTHER", 5, ""}};
  response = {};
  assert(acceptDeviceSyncEvents(path, mixed, response, error));
  assert(response.acceptedEventIds.size() == 1);
  assert(response.acceptedEventIds.front() == "conflict-event-2");
  assert(loadPendingDeviceSyncEvents(path, 8).size() == 2);

  // The same id from another device is a different scan too.
  DeviceSyncRequest otherDevice = first;
  otherDevice.requestId = "conflict-4";
  otherDevice.deviceId = "device-b";
  response = {};
  assert(!acceptDeviceSyncEvents(path, otherDevice, response, error));
  assert(loadPendingDeviceSyncEvents(path, 8).size() == 2);
  filesystem::remove(path, cleanupError);
}

void testDeviceSyncEventCarriesBagCode() {
  const auto escapeControls = [](const string& code) {
    string escaped;
    for (const char character : code) {
      if (static_cast<unsigned char>(character) < 0x20) {
        char buffer[8];
        snprintf(buffer, sizeof buffer, "\\u%04x", static_cast<unsigned int>(static_cast<unsigned char>(character)));
        escaped += buffer;
      } else {
        escaped += character;
      }
    }
    return escaped;
  };
  const auto bagBody = [&](const string& code) {
    return R"({"protocolVersion":1,"requestId":"sync-2","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":1,"capabilities":["lcd.128x64"],"events":[{"eventId":"r1-a-90","type":"inventory.receive","code":")" +
           escapeControls(code) + R"(","value":1}],"resultAcks":["r1-a-89-result"]})";
  };

  DeviceSyncRequest request;
  string error;
  const auto bag = digiKeyBagCode("445-15749-1-ND", "MLZ2012M3R3HT000");
  assert(parseDeviceSyncRequestJson(bagBody(bag), request, error));
  assert(request.events.size() == 1);
  assert(request.events.front().code == bag);
  assert(recognizeVendorBagCode(request.events.front().code).has_value());

  // A code past the limit is still refused.
  DeviceSyncRequest oversized;
  assert(!parseDeviceSyncRequestJson(bagBody(string(kMaximumVendorBagCodeBytes + 1, 'A')), oversized, error));
}

}  // namespace

void inventatory_test::registerScanTests(TestList& tests) {
  tests.add("scan", "VendorBagCodeRecognition", testVendorBagCodeRecognition);
  tests.add("scan", "BagScanRecordsOrigin", testBagScanRecordsOrigin);
  tests.add("scan", "DeviceSyncEventCarriesBagCode", testDeviceSyncEventCarriesBagCode);
  tests.add("scan", "DeviceEventIdConflictIsRefused", testDeviceEventIdConflictIsRefused);
  tests.add("scan", "TmeDescriptionBecomesAReadableName", testTmeDescriptionBecomesAReadableName);
  tests.add("scan", "DeviceItemNameFitsTheScanR1Screen", testDeviceItemNameFitsTheScanR1Screen);
  tests.add("scan", "TmeScanEventCommitsAndLooksUp", testTmeScanEventCommitsAndLooksUp);
}
