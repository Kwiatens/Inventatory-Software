// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Reviewing and accepting an import.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "app/AppDriver.h"
#include "app/StandIns.h"
#include "support/DatabaseCheck.h"
#include "support/DiskFaults.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include <fstream>

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// A DigiKey order with 50 capacitors that are in stock already and 20 new LEDs.
filesystem::path writeOrderFile(const AppFolder& folder) {
  const auto path = folder.root() / "order.csv";
  ofstream file(path, ios::binary);
  file << "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity,Unit Price,"
          "Extended Price\n"
          "1,399-CAP-ND,C0603C105K4RACTU,KEMET,CAP CER 1UF 16V X7R 0603,50,0.10,5.00\n"
          "2,160-LED-ND,LTST-C190GKT,Lite-On,LED GREEN CLEAR 0603,20,0.20,4.00\n";
  return path;
}

vector<InventoryItem> stockWithCapacitor() {
  auto capacitor = mergeTestItem("cap", "Capacitor 1uF", 7);
  capacitor.category = "Capacitors";
  capacitor.manufacturer = "KEMET";
  capacitor.sku = "399-CAP-ND";
  capacitor.digikeyPartNumber = "399-CAP-ND";
  return {capacitor};
}

// What is in stock on disk: the capacitors and all other parts together.
pair<int, int> stockOnDisk(const AppFolder& folder) {
  const auto store = folder.load();
  pair<int, int> counts;
  for (const auto& item : store.items()) (item.id == "cap" ? counts.first : counts.second) += item.quantity;
  return counts;
}

void openOrderFile(AppDriver& app, const AppFolder& folder) {
  desktop().pick = writeOrderFile(folder);
  app.press("4i");
}

void testImportAddsToTheStockAndMakesNewParts() {
  AppFolder folder("import");
  folder.save(stockWithCapacitor());
  AppDriver app(folder);
  openOrderFile(app, folder);
  app.press(KeyType::Enter);
  assert(stockOnDisk(folder) == make_pair(7, 0));  // Nothing is saved before the last row.
  app.press(KeyType::Enter);
  assert(stockOnDisk(folder) == make_pair(57, 20));
  databaseSummary(folder.database());
}

void testAnAcceptedImportRowIsGone() {
  AppFolder folder("import-once");
  folder.save(stockWithCapacitor());
  AppDriver app(folder);
  openOrderFile(app, folder);
  app.press(KeyType::Enter, 6);  // More often than there are rows.
  assert(stockOnDisk(folder) == make_pair(57, 20));
}

void testASkippedImportRowChangesNothing() {
  AppFolder folder("import-skip");
  folder.save(stockWithCapacitor());
  AppDriver app(folder);
  openOrderFile(app, folder);
  app.press(KeyType::Backspace);
  app.press(KeyType::Enter);
  assert(stockOnDisk(folder) == make_pair(7, 20));
}

void testRetryingAnImportAddsItOnce() {
  AppFolder folder("import-retry");
  folder.save(stockWithCapacitor());
  AppDriver app(folder);
  openOrderFile(app, folder);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press(KeyType::Enter, 2);
    app.press("R");
  }
  assert(stockOnDisk(folder) == make_pair(7, 0));
  app.press("R");
  assert(stockOnDisk(folder) == make_pair(57, 20));
}

void testCancellingAnUnsavedImportTakesItBack() {
  AppFolder folder("import-cancel");
  folder.save(stockWithCapacitor());
  AppDriver app(folder);
  openOrderFile(app, folder);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press(KeyType::Enter, 2);
  }
  app.press("q");
  app.press("+");  // The next change must not carry the import along.
  assert(stockOnDisk(folder) == make_pair(8, 0));
}

// The import offers to read the new parts from DigiKey, but the user has turned DigiKey off.
void testAnImportDoesNotAskAStoreThatIsOff() {
  AppFolder folder("import-store-off");
  folder.save(stockWithCapacitor());
  folder.setUpStores(false);
  AppDriver app(folder);
  openOrderFile(app, folder);
  app.press(KeyType::Enter, 2);
  app.press("y");
  assert(app.shows("DigiKey is off"));
  for (int tick = 0; tick < 50; ++tick) app.tick();
  assert(webRequests() == 0);
}

void testAScanDuringAnImportStays() {
  AppFolder folder("import-scan");
  folder.save(stockWithCapacitor());
  AppDriver app(folder);
  openOrderFile(app, folder);
  app.press(KeyType::Enter);
  folder.scan("cap", 3);
  assert(app.waitUntil([&] { return folder.count("cap") == 10; }));
  app.press(KeyType::Enter);
  assert(stockOnDisk(folder) == make_pair(60, 20));
}

void testAnImportLeavesThePartInItsPlace() {
  AppFolder folder("import-slot");
  auto items = stockWithCapacitor();
  items.front().parameters = {{"Package", "0603"}};
  folder.save(items);
  auto store = folder.load();
  auto& capacitor = store.items().front();
  assert(!capacitor.rackSlot.empty());
  capacitor.rackSlot = "B2";
  capacitor.rackAssignment = RackAssignmentMode::Manual;
  assert(store.save(folder.database()));
  AppDriver app(folder);
  openOrderFile(app, folder);
  app.press(KeyType::Enter, 2);
  assert(folder.count("cap") == 57);
  const auto after = folder.load();
  assert(after.findById("cap")->rackSlot == "B2");
  assert(after.findById("cap")->rackAssignment == RackAssignmentMode::Manual);
}

#ifndef _WIN32  // A dropped file only does something where paths start with a slash.
// One row is accepted, and then a file lands on the window. The rows so far would be gone.
void testADroppedFileDoesNotReplaceTheReview() {
  AppFolder folder("import-drop");
  folder.save(stockWithCapacitor());
  AppDriver app(folder);
  openOrderFile(app, folder);
  app.press(KeyType::Enter);
  app.drop(folder.root() / "order.csv");
  assert(app.shows("Leaving discards 1 reviewed row"));
  app.press(KeyType::Enter);
  assert(stockOnDisk(folder) == make_pair(57, 20));
}
#endif

}  // namespace

void inventatory_test::registerAppImportTests(TestList& tests) {
  tests.add("app", "ImportAddsToTheStockAndMakesNewParts", testImportAddsToTheStockAndMakesNewParts);
  tests.add("app", "AnAcceptedImportRowIsGone", testAnAcceptedImportRowIsGone);
  tests.add("app", "ASkippedImportRowChangesNothing", testASkippedImportRowChangesNothing);
  tests.add("app", "RetryingAnImportAddsItOnce", testRetryingAnImportAddsItOnce);
  tests.add("app", "CancellingAnUnsavedImportTakesItBack", testCancellingAnUnsavedImportTakesItBack);
  tests.add("app", "AnImportDoesNotAskAStoreThatIsOff", testAnImportDoesNotAskAStoreThatIsOff);
  tests.add("app", "AScanDuringAnImportStays", testAScanDuringAnImportStays);
  tests.add("app", "AnImportLeavesThePartInItsPlace", testAnImportLeavesThePartInItsPlace);
#ifndef _WIN32
  tests.add("app", "ADroppedFileDoesNotReplaceTheReview", testADroppedFileDoesNotReplaceTheReview);
#endif
}
