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
#include "core/storage/InventorySqlite.h"

#include <algorithm>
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
  assert(app.shows("Imported 2 parts, 1 of them new"));
  for (int tick = 0; tick < 50; ++tick) app.tick();
  assert(webRequests() == 0);
}

// Without the keys of DigiKey its question could only fail.
void testAnImportWithoutKeysIsJustDone() {
  AppFolder folder("import-no-keys");
  folder.save(stockWithCapacitor());
  AppDriver app(folder);
  openOrderFile(app, folder);
  app.press(KeyType::Enter, 2);
  assert(app.shows("Imported 2 parts, 1 of them new"));
  assert(!app.shows("failed"));
  app.press("+");  // Back on Stock.
  assert(stockOnDisk(folder).first + stockOnDisk(folder).second == 78);
}

void testAnImportWithKeysOffersDigiKey() {
  AppFolder folder("import-keys");
  folder.save(stockWithCapacitor());
  folder.setUpStores(true);
  AppDriver app(folder);
  openOrderFile(app, folder);
  app.press(KeyType::Enter, 2);
  app.press("y");
  assert(app.waitUntil([] { return webRequests() > 0; }));
}

// The page only had a button for the mouse, and Enter told that the import is complete.
void testTheImportPageOpensAFileWithTheKeyboard() {
  AppFolder folder("import-keyboard");
  folder.save(stockWithCapacitor());
  for (const auto& key : {KeyEvent{KeyType::Enter, '\0', {}}, KeyEvent{KeyType::Character, 'i', "i"}}) {
    AppDriver app(folder);
    app.press("3");
    desktop().pick = writeOrderFile(folder);
    if (key.type == KeyType::Enter) app.press(KeyType::Enter);
    else app.press("i");
    setTestNote(app.screen());
    assert(app.shows("CAP CER 1UF"));
    assert(!app.shows("omplete"));
  }
  setTestNote("");
}

// The browser names the second download "order (1).csv".
void testTheSameOrderTwiceAsksFirst() {
  AppFolder folder("import-twice");
  folder.save(stockWithCapacitor());
  AppDriver app(folder);
  openOrderFile(app, folder);
  app.press(KeyType::Enter, 2);
  assert(stockOnDisk(folder) == make_pair(57, 20));

  const auto again = folder.root() / "order (1).csv";
  filesystem::copy_file(folder.root() / "order.csv", again);
  desktop().pick = again;
  app.press("4i");
  assert(app.shows("that you have imported already"));
  assert(app.shows("order.csv, "));
  app.press(KeyType::Enter, 3);  // Not a yes.
  assert(stockOnDisk(folder) == make_pair(57, 20));
  app.press(KeyType::Escape);
  assert(stockOnDisk(folder) == make_pair(57, 20));

  desktop().pick = again;
  app.press("4i");
  app.press("y");
  app.press(KeyType::Enter, 2);
  assert(stockOnDisk(folder) == make_pair(107, 40));

  // Both are taken back, so the third time is the first one again.
  app.press(KeyType::CtrlZ, 2);
  assert(stockOnDisk(folder) == make_pair(7, 0));
  desktop().pick = again;
  app.press("4i");
  assert(!app.shows("that you have imported already"));
}

void testBackorderedPiecesStayOut() {
  AppFolder folder("import-backorder");
  folder.save(stockWithCapacitor());
  const auto path = folder.root() / "order.csv";
  const auto write = [&](const string& capacitors, const string& leds) {
    ofstream(path, ios::binary) << "Index,DigiKey Part #,Manufacturer Part Number,Description,Customer Reference,"
                                   "Quantity,Backorder,Unit Price,Extended Price\n"
                                   "1,399-CAP-ND,C0603C105K4RACTU,CAP CER 1UF 16V X7R 0603,,50," << capacitors << ",0.10,5.00\n"
                                   "2,160-LED-ND,LTST-C190GKT,LED GREEN CLEAR 0603,,20," << leds << ",0.20,4.00\n";
  };
  write("10", "20");
  AppDriver app(folder);
  desktop().pick = path;
  app.press("4i");
  assert(app.shows("left out: LED GREEN CLEAR 0603"));
  assert(app.shows("10 more on backorder"));
  app.press(KeyType::Enter);
  assert(stockOnDisk(folder) == make_pair(47, 0));
  assert(app.shows("of them new. On backorder, left out: LED GREEN CLEAR 0603"));

  // The rest arrives, and the order is downloaded again. It is still the same order.
  write("0", "0");
  desktop().pick = path;
  app.press("4i");
  assert(app.shows("that you have imported already"));
  assert(app.shows("30 pieces were not imported then"));
  app.press("a");
  app.press(KeyType::Enter, 2);
  assert(stockOnDisk(folder) == make_pair(57, 20));

  // Now all of it is there, from two imports together.
  desktop().pick = path;
  app.press("4i");
  assert(app.shows("that you have imported already"));
  assert(!app.shows("not imported then"));
  app.press("a");  // Not an answer now.
  assert(app.shows("that you have imported already"));
}

// Something was corrected during the review: the bag had 28 LEDs in it and not 20, or the part got another number.
void testARowCorrectedInTheReviewIsNotCountedTwice() {
  for (const bool number : {false, true}) {
    AppFolder folder(string("import-corrected-") + (number ? "number" : "amount"));
    folder.save({mergeTestItem("led", "Red LED", 5)});
    const auto path = folder.root() / "order.csv";
    const auto write = [&](const string& capacitors) {
      ofstream(path, ios::binary) << "Index,DigiKey Part #,Manufacturer Part Number,Description,Customer Reference,"
                                     "Quantity,Backorder,Unit Price,Extended Price\n"
                                     "1,160-LED-ND,LTST-C190GKT,LED GREEN CLEAR 0603,,20,0,0.20,4.00\n"
                                     "2,399-CAP-ND,C0603C105K4RACTU,CAP CER 1UF 16V X7R 0603,,50," << capacitors << ",0.10,5.00\n";
    };
    const auto type = [](AppDriver& app, const string& text) {
      app.press(KeyType::Enter);
      app.press(KeyType::Backspace, 20);
      app.press(text);
      app.press(KeyType::Enter);
    };
    write("40");
    AppDriver app(folder);
    desktop().pick = path;
    app.press("4ie");
    if (number) {
      app.press(KeyType::Down, 40);  // More details
      app.press(KeyType::Enter);
      app.press(KeyType::Down, 40);  // SKU, and the DigiKey part above it
      type(app, "MY-LED");
      app.press(KeyType::Up, 4);
      type(app, "MY-LED");
    } else {
      app.press(KeyType::Down);
      type(app, "28");
    }
    app.press("s");
    app.press(KeyType::Enter, 2);
    const int leds = number ? 20 : 28;
    assert(stockOnDisk(folder) == make_pair(0, 5 + leds + 10));
    write("0");
    desktop().pick = path;
    app.press("4i");
    setTestNote(app.screen());
    assert(app.shows("that you have imported already"));
    if (number) {
      assert(!app.shows("not imported then"));
    } else {
      assert(app.shows("40 pieces were not imported then"));
      app.press("a");
      app.press(KeyType::Enter);
      assert(stockOnDisk(folder) == make_pair(0, 5 + leds + 50));
    }
    setTestNote("");
  }
}

// Between the two imports the capacitors were deleted and the LEDs got another number. Their pieces have arrived all the
// same, and "only the rest" must not bring them a second time.
void testTheRestOfAnOrderKnowsWhatHasArrived() {
  for (const bool fromOlderVersion : {false, true}) {
    AppFolder folder(string("import-rest-") + (fromOlderVersion ? "old" : "new"));
    folder.save({mergeTestItem("led", "Red LED", 5)});
    const auto path = folder.root() / "order.csv";
    const auto write = [&](const string& leds) {
      ofstream(path, ios::binary) << "Index,DigiKey Part #,Manufacturer Part Number,Description,Customer Reference,"
                                     "Quantity,Backorder,Unit Price,Extended Price\n"
                                     "1,399-CAP-ND,C0603C105K4RACTU,CAP CER 1UF 16V X7R 0603,,50,0,0.10,5.00\n"
                                     "2,160-LED-ND,LTST-C190GKT,LED GREEN CLEAR 0603,,20," << leds << ",0.20,4.00\n";
    };
    write("15");
    {
      AppDriver app(folder);
      desktop().pick = path;
      app.press("4i");
      app.press(KeyType::Enter, 2);
      assert(folder.load().items().size() == 3);
      assert(app.quit());
    }
    {
      SqliteConnection connection;
      assert(openDatabase(folder.database(), connection));
      if (fromOlderVersion) {
        assert(execSql(connection, "UPDATE inventatory_inventory_commits SET reference = 'order.csv' WHERE source = 'import'"));
      }
    }
    auto items = folder.load().items();
    items.erase(remove_if(items.begin(), items.end(), [](const InventoryItem& item) { return item.quantity == 50; }), items.end());
    for (auto& item : items) {
      if (item.quantity == 5 && item.id != "led") item.digikeyPartNumber = item.sku = "MY-LED";
    }
    folder.save(items);
    write("0");
    AppDriver app(folder);
    desktop().pick = path;
    app.press("4i");
    setTestNote(app.screen());
    assert(app.shows("that you have imported already"));
    // Only the file name says that it is the same order, and that is not enough to leave something out.
    assert(app.shows("15 pieces were not imported then") == !fromOlderVersion);
    setTestNote("");
  }
}

void testAnOwnSpreadsheetSaysWhatWorks() {
  AppFolder folder("import-own-list");
  folder.save(stockWithCapacitor());
  const auto path = folder.root() / "parts.csv";
  ofstream(path, ios::binary) << "Part;Count;Drawer\nResistor 10k;40;3\n";
  AppDriver app(folder);
  desktop().pick = path;
  app.press("4i");
  assert(app.shows("not a DigiKey order or a BOM"));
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
  tests.add("app", "AnImportWithoutKeysIsJustDone", testAnImportWithoutKeysIsJustDone);
  tests.add("app", "AnImportWithKeysOffersDigiKey", testAnImportWithKeysOffersDigiKey);
  tests.add("app", "TheImportPageOpensAFileWithTheKeyboard", testTheImportPageOpensAFileWithTheKeyboard);
  tests.add("app", "TheSameOrderTwiceAsksFirst", testTheSameOrderTwiceAsksFirst);
  tests.add("app", "BackorderedPiecesStayOut", testBackorderedPiecesStayOut);
  tests.add("app", "AnOwnSpreadsheetSaysWhatWorks", testAnOwnSpreadsheetSaysWhatWorks);
  tests.add("app", "AScanDuringAnImportStays", testAScanDuringAnImportStays);
  tests.add("app", "AnImportLeavesThePartInItsPlace", testAnImportLeavesThePartInItsPlace);
  tests.add("app", "ARowCorrectedInTheReviewIsNotCountedTwice", testARowCorrectedInTheReviewIsNotCountedTwice);
  tests.add("app", "TheRestOfAnOrderKnowsWhatHasArrived", testTheRestOfAnOrderKnowsWhatHasArrived);
#ifndef _WIN32
  tests.add("app", "ADroppedFileDoesNotReplaceTheReview", testADroppedFileDoesNotReplaceTheReview);
#endif
}
