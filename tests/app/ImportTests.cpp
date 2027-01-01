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
#include "core/bom/BomRatings.h"
#include "core/storage/InventorySqlite.h"

#include <algorithm>
#include <thread>
#include <chrono>
#include <atomic>
#include <fstream>
#include <mutex>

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

// What DigiKey says about one part: a capacitor with its voltage.
string capacitorDetails(const string& url, const string&) {
  if (url.find("oauth2/token") != string::npos) return R"({"access_token":"token","expires_in":600})";
  if (url.find("399-CAP-ND") == string::npos) return {};
  return R"j({"Product":{"Description":{"ProductDescription":"CAP CER 1UF 16V X7R 0603"},
    "Manufacturer":{"Name":"KEMET"},"ManufacturerProductNumber":"C0603C105K4RACTU","ProductVariations":[],
    "DatasheetUrl":"https://example.com/capacitor.pdf",
    "Parameters":[{"ParameterText":"Voltage - Rated","ValueText":"16V"}]}})j";
}

const Parameter* ratedVoltage(const InventoryItem& item) {
  for (const auto& parameter : item.parameters)
    if (parameter.name == "Voltage - Rated") return &parameter;
  return nullptr;
}

// What the part already says about itself stays, and a value typed in the review beats the part and the store.
void testAnOrderKeepsWhatThePartSays() {
  enum class Typed { Nothing, Value, ValueAndCleared };
  int run = 0;
  // The part can name its voltage otherwise than the store does.
  for (const auto* name : {"Voltage - Rated", "Voltage"}) {
    for (const auto typed : {Typed::Nothing, Typed::Value, Typed::ValueAndCleared}) {
      AppFolder folder("import-own-value-" + to_string(++run));
      auto stock = stockWithCapacitor();
      stock.front().category = "Capacitors";
      stock.front().parameters = {{name, "50V"}};
      folder.save(stock);
      folder.setUpStores(true);
      web().answer = capacitorDetails;
      AppDriver app(folder);
      openOrderFile(app, folder);
      assert(app.waitUntil([&] { return app.shows("Couldn't get details for 1 part"); }));
      const auto type = [&](const string& text) {
        app.press("e");
        for (int step = 0; step < 20 && !app.shows("Voltage"); ++step) app.press(KeyType::Tab);
        app.click("Voltage");
        app.press(KeyType::CtrlBackspace, 12);
        app.press(text);
        app.press(KeyType::Enter);
      };
      if (typed != Typed::Nothing) type("25V");
      if (typed == Typed::ValueAndCleared) type("");
      app.press(KeyType::Enter, 2);
      const auto store = folder.load();
      const auto& part = *store.findById("cap");
      assert(part.quantity == 57);
      assert(itemRatings(part).volts == (typed == Typed::Value ? 25.0 : 50.0));
      assert(!part.datasheetUrl.empty());
    }
  }
}

// A list can call another product by a SKU that is taken. The part keeps what it is and only the pieces come in.
void testAnotherProductByTheSameSkuOnlyAddsPieces() {
  AppFolder folder("import-same-sku");
  auto stock = stockWithCapacitor();
  stock.front().sku = "1001";
  stock.front().digikeyPartNumber.clear();
  stock.front().vendorMetadata.manufacturerPartNumber = "GRM188R61H105KAALD";
  folder.save(stock);
  folder.setUpStores(true);
  web().answer = [](const string& url, const string& body) {
    return capacitorDetails(url.find("oauth2/token") != string::npos ? url : "399-CAP-ND", body);
  };
  const auto path = folder.root() / "own.csv";
  ofstream(path, ios::binary) << "Part name,Quantity,SKU,Manufacturer part number\n"
                                 "Own capacitor,10,1001,C0603C105K4RACTU\n";
  AppDriver app(folder);
  app.openFile(path);
  app.press(KeyType::Enter);  // past the columns of the list
  assert(app.waitUntil([&] { return app.shows("16 V"); }));
  app.press(KeyType::Enter, 2);
  const auto store = folder.load();
  const auto& part = *store.findById("cap");
  assert(part.quantity == 17);
  assert(part.vendorMetadata.manufacturerPartNumber == "GRM188R61H105KAALD");
  assert(part.datasheetUrl.empty() && part.digikeyPartNumber.empty() && !itemRatings(part).volts);
}

// What a store said is about the number that was asked. Correcting it drops the answer and asks again.
void testACorrectedNumberDropsTheAnswer() {
  AppFolder folder("import-corrected-number");
  folder.save({});
  folder.setUpStores(true);
  web().answer = [](const string& url, const string& body) {
    return capacitorDetails(url.find("oauth2/token") != string::npos ? url : "399-CAP-ND", body);
  };
  const auto path = folder.root() / "own.csv";
  ofstream(path, ios::binary) << "Part name,Quantity,Manufacturer part number\n"
                                 "Own capacitor,10,C0603C105K4RACTU\n";
  AppDriver app(folder);
  app.openFile(path);
  app.press(KeyType::Enter);  // past the columns of the list
  assert(app.waitUntil([&] { return app.shows("16 V"); }));
  app.press("e");
  app.click("Part number");
  app.press(KeyType::CtrlBackspace, 12);
  app.press("GRM188R61H105KAALD");
  app.press(KeyType::Enter);
  assert(app.waitUntil([&] { return app.shows("No store has details for 1 part"); }));
  app.press(KeyType::Enter, 2);
  const auto store = folder.load();
  assert(store.items().size() == 1);
  const auto& part = store.items().front();
  assert(part.vendorMetadata.manufacturerPartNumber == "GRM188R61H105KAALD");
  assert(part.datasheetUrl.empty() && part.digikeyPartNumber.empty() && !itemRatings(part).volts);
}

// What was typed goes along to the new number, and what was cleared again stays cleared.
void testTypedValuesFollowACorrectedNumber() {
  for (const bool cleared : {false, true}) {
    AppFolder folder(string("import-typed-then-corrected-") + (cleared ? "cleared" : "kept"));
    folder.save({});
    folder.setUpStores(true);
    // The store names the voltage "Voltage - Rated" and knows one of the two numbers: the old one when the value is
    // cleared, the new one when it is kept.
    web().answer = [cleared](const string& url, const string& body) -> string {
      if (url.find("oauth2/token") != string::npos) return capacitorDetails(url, body);
      const bool corrected = url.find("GRM188") != string::npos;
      if (corrected == cleared) return {};
      auto record = capacitorDetails("399-CAP-ND", body);
      if (corrected) {
        const string old = "C0603C105K4RACTU";
        record.replace(record.find(old), old.size(), "GRM188R61H105KAALD");
      }
      return record;
    };
    const auto path = folder.root() / "own.csv";
    ofstream(path, ios::binary) << "Part name,Quantity,Category,Manufacturer part number,Parameters\n"
                                   "Own capacitor,10,Capacitors,C0603C105K4RACTU,Voltage=50V\n";
    AppDriver app(folder);
    app.openFile(path);
    app.press(KeyType::Enter);  // past the columns of the list
    const auto answered = [&] { return !app.shows("Getting the part details"); };
    assert(app.waitUntil(answered));
    const auto type = [&](const string& field, const string& text) {
      app.press("e");
      for (int step = 0; step < 20 && !app.shows(field); ++step) app.press(KeyType::Tab);
      app.click(field);
      app.press(KeyType::CtrlBackspace, 12);
      app.press(text);
      app.press(KeyType::Enter);
    };
    type("Voltage", "25V");
    if (cleared) type("Voltage", "");
    type("Part number", "GRM188R61H105KAALD");
    assert(app.waitUntil(answered));
    app.press(KeyType::Enter, 2);
    const auto store = folder.load();
    assert(store.items().size() == 1);
    const auto volts = itemRatings(store.items().front()).volts;
    // Cleared, the list's own 50 V is what is left.
    assert(volts == (cleared ? 50.0 : 25.0));
  }
}

// The SKU of an own list can be a stock code of one's own, which some other product answers to.
void testAnOwnListAsksByTheMakersNumber() {
  AppFolder folder("import-makers-number");
  folder.save({});
  folder.setUpStores(true);
  const auto asked = make_shared<vector<string>>();
  const auto lock = make_shared<mutex>();
  web().answer = [asked, lock](const string& url, const string& body) {
    {
      const lock_guard<mutex> guard(*lock);
      asked->push_back(url);
    }
    if (url.find("oauth2/token") != string::npos) return capacitorDetails(url, body);
    // Whatever is asked, the answer is the capacitor.
    return capacitorDetails("399-CAP-ND", body);
  };
  const auto path = folder.root() / "own.csv";
  ofstream(path, ios::binary) << "Part name,Quantity,SKU,Manufacturer part number\n"
                                 "Own capacitor,10,1001,C0603C105K4RACTU\n"
                                 "Something else,5,1002,\n";
  AppDriver app(folder);
  app.openFile(path);
  app.press(KeyType::Enter);
  assert(app.waitUntil([&] { return app.shows("No store has details for 1 part"); }));
  app.press(KeyType::Enter, 2);
  const lock_guard<mutex> guard(*lock);
  const auto any = [&](const string& text) {
    return any_of(asked->begin(), asked->end(), [&](const string& url) { return url.find(text) != string::npos; });
  };
  assert(any("C0603C105K4RACTU") && !any("1001"));
  const auto store = folder.load();
  assert(store.items().size() == 2);
  for (const auto& item : store.items()) {
    assert(item.datasheetUrl.empty() == (item.partName == "Something else"));
  }
}

// A store that is off or was never connected is not asked.
void testAnImportOnlyAsksAStoreThatIsOn() {
  for (const bool keys : {true, false}) {
    AppFolder folder("import-store-off");
    folder.save(stockWithCapacitor());
    if (keys) folder.setUpStores(false);
    AppDriver app(folder);
    openOrderFile(app, folder);
    assert(!app.shows("Getting the part details"));
    app.press(KeyType::Enter);
    assert(app.shows("Where they go"));
    app.press(KeyType::Enter);
    assert(app.shows("Added 2 parts"));
    for (int tick = 0; tick < 50; ++tick) app.tick();
    assert(webRequests() == 0);
    app.press("1");
    assert(app.shows("2 parts"));
  }
}

// The stores are asked when the order is opened, so the specs can be checked before anything is added.
void testAnOpenedOrderAsksTheStore() {
  AppFolder folder("import-keys");
  folder.save({});
  folder.setUpStores(true);
  const auto released = make_shared<atomic<bool>>(false);
  web().answer = [released](const string& url, const string& body) {
    while (!released->load()) this_thread::sleep_for(chrono::milliseconds(1));
    return capacitorDetails(url, body);
  };
  AppDriver app(folder);
  openOrderFile(app, folder);
  assert(app.shows("Getting the part details, 0 of 2."));
  // Not added while the answers are still coming.
  app.press(KeyType::Enter);
  assert(app.shows("Still getting the part details"));
  assert(folder.load().items().empty());
  released->store(true);
  assert(app.waitUntil([&] { return app.shows("Couldn't get details for 1 part"); }));
  assert(app.shows("16 V"));
  app.press(KeyType::Enter);
  const auto store = folder.load();
  assert(store.items().size() == 2);
  for (const auto& item : store.items())
    if (item.digikeyPartNumber == "399-CAP-ND") assert(ratedVoltage(item) != nullptr);
}

// s adds the order without waiting for the rest, and R asks again about what is missing.
void testTheStoresCanBeAskedAgainOrNotWaitedFor() {
  AppFolder folder("import-again");
  folder.save({});
  folder.setUpStores(true);
  const auto working = make_shared<atomic<bool>>(false);
  web().answer = [working](const string& url, const string& body) {
    if (url.find("oauth2/token") == string::npos && !working->load()) return string();
    return capacitorDetails(url, body);
  };
  AppDriver app(folder);
  openOrderFile(app, folder);
  assert(app.waitUntil([&] { return app.shows("Couldn't get details for 2 parts"); }));
  working->store(true);
  app.press("R");
  assert(app.waitUntil([&] { return app.shows("Couldn't get details for 1 part"); }));
  app.press(KeyType::Enter);
  assert(folder.load().items().size() == 2);
}

// What the store has said by then is kept, and a part you already have gets it too.
void testTheAnswersSoFarStayWhenTheRestIsNotWaitedFor() {
  AppFolder folder("import-stop");
  folder.save(stockWithCapacitor());
  folder.setUpStores(true);
  const auto released = make_shared<atomic<bool>>(false);
  web().answer = [released](const string& url, const string& body) {
    while (url.find("160-LED-ND") != string::npos && !released->load()) this_thread::sleep_for(chrono::milliseconds(1));
    return capacitorDetails(url, body);
  };
  AppDriver app(folder);
  openOrderFile(app, folder);
  assert(app.waitUntil([&] { return app.shows("Getting the part details, 1 of 2."); }));
  app.press("s");
  assert(app.shows("Couldn't get details for 1 part, press R to retry"));
  app.press(KeyType::Enter);
  released->store(true);
  assert(stockOnDisk(folder) == make_pair(57, 20));
  const auto store = folder.load();
  for (const auto& item : store.items())
    if (item.digikeyPartNumber == "399-CAP-ND") assert(item.datasheetUrl == "https://example.com/capacitor.pdf");
}

// Leaving the order while its stores are still busy leaves nothing behind for the next one.
void testAnAnswerForADroppedOrderIsNotUsed() {
  AppFolder folder("import-dropped-lookup");
  folder.save({});
  folder.setUpStores(true);
  const auto released = make_shared<atomic<bool>>(false);
  const auto asked = make_shared<atomic<bool>>(false);
  web().answer = [released, asked](const string& url, const string& body) {
    asked->store(true);
    while (!released->load()) this_thread::sleep_for(chrono::milliseconds(1));
    return capacitorDetails(url, body);
  };
  AppDriver app(folder);
  openOrderFile(app, folder);
  assert(app.waitUntil([&] { return asked->load(); }));  // the answer has to be on its way when the order is left
  app.press(KeyType::Escape);
  assert(folder.load().items().empty());
  // The next order has a resistor in the row where the one before had the capacitor.
  const auto next = folder.root() / "next.csv";
  ofstream(next, ios::binary) << "Index,DigiKey Part #,Manufacturer Part Number,Description,Customer Reference,"
                                 "Quantity,Backorder,Unit Price,Extended Price\n"
                                 "1,311-RES-ND,RC0603FR-0710KL,RES 10K OHM 1% 0603,,30,0,0.01,0.30\n";
  app.openFile(next);
  released->store(true);
  assert(app.waitUntil([&] { return app.shows("Couldn't get details for 1 part"); }));
  app.press(KeyType::Enter);
  const auto store = folder.load();
  assert(store.items().size() == 1);
  assert(ratedVoltage(store.items().front()) == nullptr);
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

// A DigiKey order with capacitors and LEDs, some of them on backorder.
filesystem::path writeBackorder(const AppFolder& folder, const string& capacitors, const string& leds) {
  const auto path = folder.root() / "order.csv";
  ofstream(path, ios::binary) << "Index,DigiKey Part #,Manufacturer Part Number,Description,Customer Reference,"
                                 "Quantity,Backorder,Unit Price,Extended Price\n"
                                 "1,399-CAP-ND,C0603C105K4RACTU,CAP CER 1UF 16V X7R 0603,,50,"
                              << capacitors
                              << ",0.10,5.00\n"
                                 "2,160-LED-ND,LTST-C190GKT,LED GREEN CLEAR 0603,,20,"
                              << leds << ",0.20,4.00\n";
  return path;
}

int onTheWay(const AppFolder& folder, const string& digiKeyNumber) {
  const auto store = folder.load();
  for (const auto& item : store.items())
    if (item.digikeyPartNumber == digiKeyNumber) return item.onTheWay;
  assert(false);
  return -1;
}

void testBackorderedPiecesAreOnTheWay() {
  AppFolder folder("import-backorder");
  folder.save(stockWithCapacitor());
  const auto path = writeBackorder(folder, "10", "20");
  AppDriver app(folder);
  app.openFile(path);
  assert(app.shows("10 more are on backorder") || app.shows("20 more are on backorder"));
  app.press(KeyType::Enter);
  assert(app.shows("30 pcs are on backorder, so they aren't in your stock yet."));
  app.press(KeyType::Enter);
  assert(stockOnDisk(folder) == make_pair(47, 0));
  assert(onTheWay(folder, "399-CAP-ND") == 10 && onTheWay(folder, "160-LED-ND") == 20);

  // The same order downloaded again after the rest has shipped: the app already has it on the way.
  writeBackorder(folder, "0", "0");
  app.openFile(path);
  assert(app.shows("You have added this order before"));
  assert(!app.shows("missing then"));
  app.press(KeyType::Escape);
  assert(stockOnDisk(folder) == make_pair(47, 0));
}

// r on the part: the second package is there, is still to come, or never comes.
void testPiecesOnTheWayAreReceivedOnThePart() {
  AppFolder folder("import-receive");
  folder.save(stockWithCapacitor());
  const auto path = writeBackorder(folder, "10", "20");
  AppDriver app(folder);
  app.openFile(path);
  app.press(KeyType::Enter, 2);

  app.press("/LED");
  app.press(KeyType::Enter);
  assert(app.shows("20 on the way"));
  app.press("r");
  assert(app.shows("Did all 20 arrive?"));
  app.press("x");
  assert(onTheWay(folder, "160-LED-ND") == 20 && stockOnDisk(folder) == make_pair(47, 0));
  app.press("r");
  app.press(KeyType::Enter);  // Not a yes.
  assert(stockOnDisk(folder) == make_pair(47, 0));
  app.press("y");
  assert(onTheWay(folder, "160-LED-ND") == 0 && stockOnDisk(folder) == make_pair(47, 20));
  assert(!app.shows("on the way"));
  app.press("u");
  assert(onTheWay(folder, "160-LED-ND") == 20 && stockOnDisk(folder) == make_pair(47, 0));
  app.press("r");
  app.press(KeyType::Delete);
  assert(onTheWay(folder, "160-LED-ND") == 0 && stockOnDisk(folder) == make_pair(47, 0));
}

// + in the review: the bag has the backordered ones in it after all.
void testABackorderCanBeCountedIn() {
  AppFolder folder("import-counted-in");
  folder.save(stockWithCapacitor());
  const auto path = writeBackorder(folder, "10", "0");
  AppDriver app(folder);
  app.openFile(path);
  assert(app.shows("10 more are on backorder. Press + if you already have them"));
  app.press("+");
  assert(app.shows("Includes the 10 on backorder. Press - if they aren't here yet"));
  app.press("-");
  assert(app.shows("Press + if you already have them"));
  app.press("+");
  app.press(KeyType::Enter, 2);
  assert(stockOnDisk(folder) == make_pair(57, 20));
  assert(onTheWay(folder, "399-CAP-ND") == 0);
}

// A count typed in the review has the last word over the backorder. A row that was left out while all of it was on
// backorder can still be added later.
void testATypedCountAndASkippedBackorder() {
  AppFolder folder("import-typed-count");
  folder.save(stockWithCapacitor());
  const auto path = writeBackorder(folder, "10", "20");
  AppDriver app(folder);
  app.openFile(path);
  app.press("e");  // the capacitors: all 50 are in the bag
  for (int step = 0; step < 20 && !app.shows("Count"); ++step) app.press(KeyType::Tab);
  app.click("Count");
  app.press(KeyType::CtrlBackspace, 12);
  app.press("50");
  app.press(KeyType::Enter);
  assert(!app.shows("backorder"));
  app.press(KeyType::Down);
  app.press(KeyType::Delete);  // the LEDs
  app.press(KeyType::Enter, 2);
  assert(stockOnDisk(folder).first == 57 && onTheWay(folder, "399-CAP-ND") == 0);

  app.openFile(path);
  assert(app.shows("20 pieces were missing then"));
  app.press(KeyType::Enter, 3);
  assert(stockOnDisk(folder).first == 57 && onTheWay(folder, "160-LED-ND") == 20);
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
    // The 40 capacitors are on the way already, and the row with the other count is not counted again.
    assert(!app.shows("missing then"));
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
                                  << leds
                                  << ",0.20,4.00\n"
                                     "3,311-RES-ND,RC0603FR-0710KL,RES 10K OHM 1% 0603,,30,0,0.01,0.30\n";
    };
    write("15");
    {
      AppDriver app(folder);
      app.openFile(path);
      app.press(KeyType::Down);
      app.press(KeyType::Down);
      app.press(KeyType::Delete);  // the resistors, below the LEDs and the capacitors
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
    assert(app.shows("30 pieces were missing then") == !fromOlderVersion);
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
  tests.add("app", "AnImportOnlyAsksAStoreThatIsOn", testAnImportOnlyAsksAStoreThatIsOn);
  tests.add("app", "AnOpenedOrderAsksTheStore", testAnOpenedOrderAsksTheStore);
  tests.add("app", "AnOrderKeepsWhatThePartSays", testAnOrderKeepsWhatThePartSays);
  tests.add("app", "AnOwnListAsksByTheMakersNumber", testAnOwnListAsksByTheMakersNumber);
  tests.add("app", "AnotherProductByTheSameSkuOnlyAddsPieces", testAnotherProductByTheSameSkuOnlyAddsPieces);
  tests.add("app", "ACorrectedNumberDropsTheAnswer", testACorrectedNumberDropsTheAnswer);
  tests.add("app", "TypedValuesFollowACorrectedNumber", testTypedValuesFollowACorrectedNumber);
  tests.add("app", "TheStoresCanBeAskedAgainOrNotWaitedFor", testTheStoresCanBeAskedAgainOrNotWaitedFor);
  tests.add("app", "TheAnswersSoFarStayWhenTheRestIsNotWaitedFor", testTheAnswersSoFarStayWhenTheRestIsNotWaitedFor);
  tests.add("app", "AnAnswerForADroppedOrderIsNotUsed", testAnAnswerForADroppedOrderIsNotUsed);
  tests.add("app", "TheSameOrderTwiceAsksFirst", testTheSameOrderTwiceAsksFirst);
  tests.add("app", "BackorderedPiecesAreOnTheWay", testBackorderedPiecesAreOnTheWay);
  tests.add("app", "PiecesOnTheWayAreReceivedOnThePart", testPiecesOnTheWayAreReceivedOnThePart);
  tests.add("app", "ABackorderCanBeCountedIn", testABackorderCanBeCountedIn);
  tests.add("app", "ATypedCountAndASkippedBackorder", testATypedCountAndASkippedBackorder);
  tests.add("app", "AScanDuringAnImportStays", testAScanDuringAnImportStays);
  tests.add("app", "AnImportLeavesThePartInItsPlace", testAnImportLeavesThePartInItsPlace);
  tests.add("app", "ARowCorrectedInTheReviewIsNotCountedTwice", testARowCorrectedInTheReviewIsNotCountedTwice);
  tests.add("app", "TheRestOfAnOrderKnowsWhatHasArrived", testTheRestOfAnOrderKnowsWhatHasArrived);
#ifndef _WIN32
  tests.add("app", "AChangedReviewIsNotDroppedByAccident", testAChangedReviewIsNotDroppedByAccident);
#endif
}
