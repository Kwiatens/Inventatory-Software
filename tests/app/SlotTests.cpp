// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// A part with more pieces than one tube holds: the slots it gets, the note, and moving one of them.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "app/AppDriver.h"
#include "app/ProjectFixtures.h"
#include "app/StandIns.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include <fstream>
#include <iomanip>

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

InventoryItem chipResistor(int quantity) {
  auto item = resistor("r1", "10k", quantity);
  item.parameters.push_back({"Package / Case", "0603 (1608 Metric)"});
  return item;
}

InventoryItem onDisk(const AppFolder& folder) {
  const auto store = folder.load();
  assert(store.findById("r1") != nullptr);
  return *store.findById("r1");
}

void testALargeCountTakesMoreSlots() {
  AppFolder folder("slots-more");
  folder.save({chipResistor(100)});
  AppDriver app(folder);
  app.press(KeyType::Enter);
  app.setCount(6000);
  app.tick();
  assert(onDisk(folder).moreSlots.size() == 2);
  assert(app.shows("is in 3 slots now"));
  app.setCount(100);
  assert(onDisk(folder).moreSlots.empty());
}

void testTooManyForFiveSlotsGetsANote() {
  AppFolder folder("slots-note");
  auto item = chipResistor(20);
  item.perSlot = 10;
  folder.save({item});
  AppDriver app(folder);
  app.press(KeyType::Enter);
  app.setCount(200);
  app.tick();
  assert(onDisk(folder).moreSlots.size() == 4);
  assert(app.shows("might not fit"));
  // The note is only a hint: the count is kept.
  assert(onDisk(folder).quantity == 200);
}

void testALaterSlotMovesByItself() {
  AppFolder folder("slots-move");
  folder.save({chipResistor(6000)});
  AppDriver app(folder);
  const auto before = onDisk(folder);
  assert(before.rackSlot == "A1" && before.moreSlots.size() == 2 && before.moreSlots[0].slot == "A2");
  app.press("2");
  app.press(KeyType::Down);
  app.press("m");
  app.press(KeyType::Right);
  app.press(KeyType::Enter);
  const auto after = onDisk(folder);
  assert(after.rackSlot == "A1");
  assert(after.moreSlots[0].slot == "B2");
  // It is the same number of tubes, so there is no news about them.
  app.tick();
  assert(app.shows("Moved"));
  assert(!app.shows("slots now"));
}

void testASwapLeavesTheOtherSlotsWhereTheyAre() {
  AppFolder folder("slots-swap");
  auto other = resistor("r2", "1k", 100);
  other.parameters.push_back({"Package / Case", "0603 (1608 Metric)"});
  folder.save({chipResistor(6000), other});
  {
    // The second tube of the 10k goes somewhere the app wouldn't pick by itself.
    AppDriver app(folder);
    app.press("2");
    app.press(KeyType::Down, 2);
    app.press("m");
    app.press(KeyType::Right);
    app.press(KeyType::Enter);
    assert(app.shows("Moved"));
  }
  const auto before = onDisk(folder);
  assert(before.rackSlot == "A1" && before.moreSlots.size() == 2 && before.moreSlots[0].slot == "B3");
  AppDriver app(folder);
  app.press("2");
  app.press(KeyType::Down);
  app.press("m");
  app.press(KeyType::Up);
  app.press(KeyType::Enter);
  const auto after = onDisk(folder);
  assert(after.rackSlot == "A2");
  assert(after.moreSlots == before.moreSlots);
}

void testCollectingNamesEveryTubeItNeeds() {
  // Three tubes with one piece each, and the board needs all three.
  AppFolder folder("slots-collect");
  auto part = resistor("r1", "10k", 3);
  part.perSlot = 1;
  folder.save({part});
  Project project;
  project.confirm(folder, "10K", "r1");
  project.save(folder);
  AppDriver app(folder);
  openFirstProject(app);
  app.press("c");
  assert(app.shows("Then 1 from R1-A2, Then 1 from R1-A1"));
}

void testARackWithOnlyLaterTubesCanBeCounted() {
  AppFolder folder("slots-count");
  InventatoryRack first;
  first.id = "one";
  first.code = "R1";
  InventatoryRack second;
  second.id = "two";
  second.code = "R2";
  auto part = chipResistor(6000);
  part.rackId = "one";
  part.rackSlot = "A1";
  part.moreSlots = {{"two", "A1"}, {"two", "A2"}};
  part.rackAssignment = RackAssignmentMode::Manual;
  InventoryStore store;
  store.racks() = {first, second};
  store.items() = {part};
  ensureInventoryIdentifiers(store.items());
  assert(store.save(folder.database()));
  assert(ensureInventoryCommitHistory(folder.database(), store));
  AppDriver app(folder);
  app.press("2]");
  app.action("Count what is in");
  assert(!app.shows("There is nothing in here to count"));
}

// With a printer set up: 20000 capacitors are five tubes. One still fits the rack, the others start a new one.
void testAnOrderPrintsALabelForEveryTube() {
  AppFolder folder("slots-order-labels");
  vector<InventoryItem> stock;
  for (int index = 0; index < 24; ++index) {
    stock.push_back(capacitor("cap" + to_string(index), to_string(index + 1) + " nF", 5));
  }
  folder.save(stock);
  folder.setUpStores(true);
  web().answer = [](const string& url, const string&) {
    if (url.find("oauth2/token") != string::npos) return string(R"({"access_token":"token","expires_in":600})");
    return string(R"j({"Product":{"ManufacturerProductNumber":"C0603C105K4RACTU","ProductVariations":[],
      "Parameters":[{"ParameterText":"Package / Case","ValueText":"0603 (1608 Metric)"}]}})j");
  };
  ofstream(folder.data() / "printer.conf") << quoted(string(kTestPrinterName)) << '\n';
  const auto path = folder.root() / "order.csv";
  ofstream(path, ios::binary) << "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,"
                                 "Quantity,Unit Price,Extended Price\n"
                                 "1,399-CAP-ND,C0603C105K4RACTU,KEMET,CAP CER 1UF 16V X7R 0603,20000,0.01,200.00\n";
  AppDriver app(folder);
  app.openFile(path);
  assert(app.waitUntil([&] { return !app.shows("Getting the part details"); }));
  app.press(KeyType::Enter, 2);
  const auto store = folder.load();
  assert(store.racks().size() == 2);
  // Five tubes and the new rack.
  assert(app.waitUntil([&] { return printedLabels().size() == 6; }));
  for (int tick = 0; tick < 100; ++tick) app.tick();
  assert(printedLabels().size() == 6);
}

// A list of one's own prints no labels by itself, so its later tubes get none either.
void testAnOwnListPrintsNoLabelsByItself() {
  AppFolder folder("slots-own-labels");
  folder.save({});
  ofstream(folder.data() / "printer.conf") << quoted(string(kTestPrinterName)) << '\n';
  const auto path = folder.root() / "own.csv";
  ofstream(path, ios::binary) << "Part name,Quantity,Value,Package,Type\nMine,6000,10k,0603,Resistors\n";
  AppDriver app(folder);
  app.openFile(path);
  app.press(KeyType::Enter);
  app.press(KeyType::Enter, 2);
  const auto store = folder.load();
  assert(store.items().size() == 1 && !store.items().front().moreSlots.empty());
  for (int tick = 0; tick < 100; ++tick) app.tick();
  assert(printedLabels().empty());
}

void testAnOrganizerKeepsItsSlotSize() {
  AppFolder folder("slots-organizer");
  folder.save({chipResistor(100)});
  AppDriver app(folder);
  app.press("2n");
  app.press(KeyType::Tab);
  app.press("Red case");
  app.press(KeyType::Tab, 3);
  app.press("30");
  // Half a size is not saved.
  app.press(KeyType::Enter);
  assert(app.shows("Fill in all three, in mm"));
  app.press(KeyType::Tab);
  app.press("20");
  app.press(KeyType::Tab);
  app.press("15");
  app.press(KeyType::Enter);
  const auto store = folder.load();
  const auto& organizer = store.racks().back();
  assert(organizer.code == "Red case");
  assert(organizer.slotWidth == 30 && organizer.slotDepth == 20 && organizer.slotHeight == 15);
}

}  // namespace

void inventatory_test::registerAppSlotTests(TestList& tests) {
  tests.add("app", "ALargeCountTakesMoreSlots", testALargeCountTakesMoreSlots);
  tests.add("app", "TooManyForFiveSlotsGetsANote", testTooManyForFiveSlotsGetsANote);
  tests.add("app", "ALaterSlotMovesByItself", testALaterSlotMovesByItself);
  tests.add("app", "ASwapLeavesTheOtherSlotsWhereTheyAre", testASwapLeavesTheOtherSlotsWhereTheyAre);
  tests.add("app", "AnOrganizerKeepsItsSlotSize", testAnOrganizerKeepsItsSlotSize);
  tests.add("app", "CollectingNamesEveryTubeItNeeds", testCollectingNamesEveryTubeItNeeds);
  tests.add("app", "AnOrderPrintsALabelForEveryTube", testAnOrderPrintsALabelForEveryTube);
  tests.add("app", "AnOwnListPrintsNoLabelsByItself", testAnOwnListPrintsNoLabelsByItself);
  tests.add("app", "ARackWithOnlyLaterTubesCanBeCounted", testARackWithOnlyLaterTubesCanBeCounted);
}
