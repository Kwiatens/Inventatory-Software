// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Reviewing and accepting an import.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "app/AppDriver.h"
#include "app/ProjectFixtures.h"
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

void openOrderFile(AppDriver& app, const AppFolder& folder) { app.openFile(writeOrderFile(folder)); }

void testCancellingAnUnsavedImportTakesItBack() {
  AppFolder folder("import-cancel");
  folder.save(stockWithCapacitor());
  AppDriver app(folder);
  openOrderFile(app, folder);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press(KeyType::Enter);
    assert(faults.happened());
  }
  app.press(KeyType::Escape);
  app.setCount(8);  // The next change must not carry the import along.
  assert(stockOnDisk(folder) == make_pair(8, 0));
}

// The import is taken back, but the project from before still isn't on the disk.
void testAProjectThatIsNotSavedStopsTheClosing() {
  AppFolder folder("import-cancel-project");
  folder.save(stockWithCapacitor());
  const auto file = folder.root() / "lamp.csv";
  ofstream(file, ios::binary) << kPartsList;
  AppDriver app(folder);
  const DiskFaults faults(DiskFaults::Kind::DiskFull);
  app.openFile(file);
  openOrderFile(app, folder);
  app.press(KeyType::Enter);
  app.press(KeyType::Escape);
  app.press("q");
  assert(app.shows("Close without it"));
}

// DigiKey can fill in the new parts, but not when the user has turned it off or never connected it.
void testAnImportOnlyOffersAStoreThatIsOn() {
  for (const bool keys : {true, false}) {
    AppFolder folder("import-store-off");
    folder.save(stockWithCapacitor());
    if (keys) folder.setUpStores(false);
    AppDriver app(folder);
    openOrderFile(app, folder);
    app.press(KeyType::Enter);
    assert(app.shows("Where they go"));
    assert(!app.shows("Fill them in"));
    app.press(KeyType::Enter);
    assert(app.shows("Added 2 parts"));
    for (int tick = 0; tick < 50; ++tick) app.tick();
    assert(webRequests() == 0);
    app.press("1");
    assert(app.shows("2 parts"));
  }
}

void testAnImportWithKeysOffersDigiKey() {
  AppFolder folder("import-keys");
  folder.save(stockWithCapacitor());
  folder.setUpStores(true);
  AppDriver app(folder);
  openOrderFile(app, folder);
  app.press(KeyType::Enter);
  assert(app.shows("Fill them in"));
  assert(webRequests() == 0);
  app.press(KeyType::Enter);
  assert(app.waitUntil([] { return webRequests() > 0; }));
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
  app.openFile(again);
  assert(app.shows("You have added this order before"));
  assert(app.shows("order.csv, "));
  app.press(KeyType::Enter, 3);  // Not a yes.
  assert(stockOnDisk(folder) == make_pair(57, 20));
  app.press(KeyType::Escape);
  assert(stockOnDisk(folder) == make_pair(57, 20));

  app.openFile(again);
  app.press("a");
  app.press(KeyType::Enter, 2);
  assert(stockOnDisk(folder) == make_pair(107, 40));

  // Both are taken back, so the third time is the first one again.
  app.press("uu");
  assert(stockOnDisk(folder) == make_pair(7, 0));
  app.openFile(again);
  assert(!app.shows("You have added this order before"));
}

void testBackorderedPiecesStayOut() {
  AppFolder folder("import-backorder");
  folder.save(stockWithCapacitor());
  const auto path = folder.root() / "order.csv";
  const auto write = [&](const string& capacitors, const string& leds) {
    ofstream(path, ios::binary) << "Index,DigiKey Part #,Manufacturer Part Number,Description,Customer Reference,"
                                   "Quantity,Backorder,Unit Price,Extended Price\n"
                                   "1,399-CAP-ND,C0603C105K4RACTU,CAP CER 1UF 16V X7R 0603,,50,"
                                << capacitors
                                << ",0.10,5.00\n"
                                   "2,160-LED-ND,LTST-C190GKT,LED GREEN CLEAR 0603,,20,"
                                << leds << ",0.20,4.00\n";
  };
  write("10", "20");
  AppDriver app(folder);
  app.openFile(path);
  assert(app.shows("left out: LED GREEN CLEAR 0603"));
  assert(app.shows("10 more are on backorder"));
  app.press(KeyType::Enter, 2);
  assert(stockOnDisk(folder) == make_pair(47, 0));
  assert(app.shows("On backorder, left out: LED GREEN CLEAR 0603"));

  // The rest arrives, and the order is downloaded again. It is still the same order.
  write("0", "0");
  app.openFile(path);
  assert(app.shows("You have added this order before"));
  assert(app.shows("30 pieces were missing then"));
  app.press(KeyType::Enter, 3);  // only the rest, add them, done
  assert(stockOnDisk(folder) == make_pair(57, 20));

  // Now all of it is there, from two imports together.
  app.openFile(path);
  assert(app.shows("You have added this order before"));
  assert(!app.shows("missing then"));
  app.press(KeyType::Enter);  // Not an answer now.
  assert(app.shows("You have added this order before"));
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
                                     "2,399-CAP-ND,C0603C105K4RACTU,CAP CER 1UF 16V X7R 0603,,50,"
                                  << capacitors << ",0.10,5.00\n";
    };
    write("40");
    AppDriver app(folder);
    app.openFile(path);
    app.press(KeyType::Down);  // the LEDs, below the capacitors that need a look
    app.press("e");
    const auto type = [&app](const string& field, const string& text) {
      for (int step = 0; step < 20 && !app.shows(field); ++step) app.press(KeyType::Tab);
      app.click(field);
      app.press(KeyType::CtrlBackspace, 12);
      app.press(text);
    };
    if (number) {
      type("DigiKey no.", "MY-LED");
      type("SKU", "MY-LED");
    } else {
      type("Count", "28");
    }
    app.press(KeyType::Enter);
    app.press(KeyType::Enter, 2);
    const int leds = number ? 20 : 28;
    assert(stockOnDisk(folder) == make_pair(0, 5 + leds + 10));
    write("0");
    app.openFile(path);
    assert(app.shows("You have added this order before"));
    if (number) {
      assert(!app.shows("missing then"));
    } else {
      assert(app.shows("40 pieces were missing then"));
      app.press(KeyType::Enter, 2);
      assert(stockOnDisk(folder) == make_pair(0, 5 + leds + 50));
    }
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
                                     "2,160-LED-ND,LTST-C190GKT,LED GREEN CLEAR 0603,,20,"
                                  << leds << ",0.20,4.00\n";
    };
    write("15");
    {
      AppDriver app(folder);
      app.openFile(path);
      app.press(KeyType::Enter, 2);
      assert(folder.load().items().size() == 3);
      assert(app.quit());
    }
    {
      SqliteConnection connection;
      assert(openDatabase(folder.database(), connection));
      if (fromOlderVersion) {
        assert(execSql(connection,
                       "UPDATE inventatory_inventory_commits SET reference = 'order.csv' WHERE source = 'import'"));
      }
    }
    auto items = folder.load().items();
    items.erase(remove_if(items.begin(), items.end(), [](const InventoryItem& item) { return item.quantity == 50; }),
                items.end());
    for (auto& item : items) {
      if (item.quantity == 5 && item.id != "led") item.digikeyPartNumber = item.sku = "MY-LED";
    }
    folder.save(items);
    write("0");
    AppDriver app(folder);
    app.openFile(path);
    assert(app.shows("You have added this order before"));
    // Only the file name says that it is the same order, and that is not enough to leave something out.
    assert(app.shows("15 pieces were missing then") == !fromOlderVersion);
  }
}

void testAScanDuringAnImportStays() {
  AppFolder folder("import-scan");
  folder.save(stockWithCapacitor());
  AppDriver app(folder);
  openOrderFile(app, folder);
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
// A row was changed, and then a file lands on the window, or a finger on Esc.
void testAChangedReviewIsNotDroppedByAccident() {
  AppFolder folder("import-drop");
  folder.save(stockWithCapacitor());
  AppDriver app(folder);
  openOrderFile(app, folder);
  app.press("g");  // the capacitors stay apart
  app.drop(folder.root() / "order.csv");
  assert(app.shows("Finish this order first"));
  app.press(KeyType::Escape);
  assert(app.shows("Press Esc again"));
  app.press(KeyType::Enter);
  assert(stockOnDisk(folder) == make_pair(7, 70));
}
#endif

}  // namespace

void inventatory_test::registerAppImportTests(TestList& tests) {
  tests.add("app", "CancellingAnUnsavedImportTakesItBack", testCancellingAnUnsavedImportTakesItBack);
  tests.add("app", "AProjectThatIsNotSavedStopsTheClosing", testAProjectThatIsNotSavedStopsTheClosing);
  tests.add("app", "AnImportOnlyOffersAStoreThatIsOn", testAnImportOnlyOffersAStoreThatIsOn);
  tests.add("app", "AnImportWithKeysOffersDigiKey", testAnImportWithKeysOffersDigiKey);
  tests.add("app", "TheSameOrderTwiceAsksFirst", testTheSameOrderTwiceAsksFirst);
  tests.add("app", "BackorderedPiecesStayOut", testBackorderedPiecesStayOut);
  tests.add("app", "AScanDuringAnImportStays", testAScanDuringAnImportStays);
  tests.add("app", "AnImportLeavesThePartInItsPlace", testAnImportLeavesThePartInItsPlace);
  tests.add("app", "ARowCorrectedInTheReviewIsNotCountedTwice", testARowCorrectedInTheReviewIsNotCountedTwice);
  tests.add("app", "TheRestOfAnOrderKnowsWhatHasArrived", testTheRestOfAnOrderKnowsWhatHasArrived);
#ifndef _WIN32
  tests.add("app", "AChangedReviewIsNotDroppedByAccident", testAChangedReviewIsNotDroppedByAccident);
#endif
}
