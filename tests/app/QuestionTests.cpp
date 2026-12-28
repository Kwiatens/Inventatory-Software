// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// An answer or a typed number only changes what the page was asking about, whatever happened in between.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "app/AppDriver.h"
#include "app/ProjectFixtures.h"
#include "app/StandIns.h"
#include "support/DiskFaults.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"
#include "platform/system/UpdateService.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <thread>

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

string placeOf(const AppFolder& folder, const string& id) {
  const auto store = folder.load();
  const auto& item = *store.findById(id);
  return item.rackId.empty() ? item.location : rackLocation(item, store.racks());
}

InventoryItem inDrawer(InventoryItem item, const string& drawer) {
  item.location = drawer;
  item.rackAssignment = RackAssignmentMode::Unassigned;
  return item;
}

void typeOver(AppDriver& app, const string& text) {
  app.press(KeyType::Backspace);
  app.press(text);
}

void countFirstOfRack(AppDriver& app, const string& pieces) {
  app.press("2");
  app.action("Count what is in");
  app.press(pieces);
  app.press(KeyType::Enter);
  app.press(KeyType::Escape);
}

// The search finds only the other part, but saving changes the counted one.
void testCountReviewShowsAllCounts() {
  AppFolder folder("ask-count-search");
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9)});
  AppDriver app(folder);
  countFirstOfRack(app, "18");
  app.press("1/22k");
  app.press(KeyType::Enter);
  app.action("Save 1 count");
  assert(app.shows("20 to 18"));
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 18);
}

// 18 were counted, and then the user sets the part to 18 by hand. That is the same count and not a second one.
void testACountByHandReplacesTheOlderOne() {
  AppFolder folder("ask-count-twice");
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9)});
  AppDriver app(folder);
  countFirstOfRack(app, "18");
  app.press(KeyType::Up);
  app.press("a18");
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 18);
  app.action("Save 1 count");
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 18);
}

void testClosingAsksAgainAboutCounts() {
  AppFolder folder("ask-close");
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9)});
  AppDriver app(folder);
  countFirstOfRack(app, "18");
  app.press("q");
  app.press("1");
  app.press("q");
  assert(!app.closing());
  app.press("q");
  assert(app.closing());
}

// A build from between two releases has a version like 0.1.9-dev+branch, and the app offers it no update.
bool updatesAreOffered() { return isVersionNewer("99.0.0", Inventatory_VERSION_STRING); }

void testAnUpdateWaitsForCounts() {
  if (!updatesAreOffered()) return;
  AppFolder folder("ask-update");
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9)});
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.latestAvailableVersion = "99.0.0";
  assert(saveAppSettings(appSettingsPath(), settings));
  AppDriver app(folder);
  countFirstOfRack(app, "18");
  app.openSetting("version");
  app.click("Update to 99.0.0");
  assert(app.shows("1 count that isn't saved"));
  assert(app.shows("Look for updates"));
}

// 25 parts fill the first rack, so the last one is in the second.
void testATypedCountStaysWithItsPart() {
  AppFolder folder("ask-amount");
  vector<InventoryItem> items;
  for (int index = 1; index <= 26; ++index) items.push_back(resistor("r" + to_string(index), to_string(index) + "k", 10));
  folder.save(items);
  AppDriver app(folder);
  app.press("2a50");
  app.click("R2");
  app.press(KeyType::Enter);
  assert(!app.shows("isn't here any more"));
  const auto stock = folder.load();
  for (const auto& item : stock.items()) assert(item.quantity == 10);
}

void testDeletingARackEndsWhenAnotherIsClicked() {
  AppFolder folder("ask-rack");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  app.press("2n");
  app.press("Drawers");
  app.press(KeyType::Enter);
  app.action("Delete Drawers");
  assert(app.shows("Delete Drawers?"));
  app.click("R1");
  assert(!app.shows("Delete "));
  app.press(KeyType::Enter);
  assert(findStorageByCode(folder.load(), "Drawers") != nullptr);
}

// The search finds the first project. The second one was opened from a file, and that is the one to delete.
void testDeletingAProjectNamesIt() {
  AppFolder folder("ask-project");
  folder.save({resistor("r10", "10k", 20)});
  Project().save(folder);
  AppDriver app(folder);
  app.press("3/psu");
  app.press(KeyType::Enter);
  const auto file = folder.root() / "lamp.csv";
  ofstream(file, ios::binary) << kPartsList;
  app.openFile(file);
  assert(projectsOnDisk(folder).size() == 2);
  app.action("Delete lamp");
  assert(app.shows("Delete lamp?"));
  app.press("y");
  const auto left = projectsOnDisk(folder);
  assert(left.size() == 1 && left.front().name == "psu");
}

// `c` on a project that can't be read, while another one is open behind the list.
void testCollectingStaysWithTheChosenProject() {
  AppFolder folder("ask-collect");
  folder.save({resistor("r10", "10k", 20)});
  Project good;
  good.confirm(folder, "10K", "r10");
  Project broken;
  broken.saved.id = broken.saved.name = "broken";
  broken.saved.bomText = "nothing";
  assert(saveBomProjects(folder.database(), {good.saved, broken.saved}, {good.saved.id, broken.saved.id}));
  AppDriver app(folder);
  app.press("3/psu");
  app.press(KeyType::Enter, 2);
  app.press(KeyType::Escape, 2);
  app.press("/broken");
  app.press(KeyType::Enter);
  app.press("c");
  assert(app.shows("can't be read"));
  assert(!app.shows("Collecting for"));
}

void testCollectingSaysWhatIsLeft() {
  AppFolder folder("ask-collect-left");
  folder.save({resistor("r10", "10k", 20)});
  Project project;
  project.confirm(folder, "10K", "r10");
  project.save(folder);
  AppDriver app(folder);
  app.press("3c");
  for (int stop = 0; stop < 5 && !app.shows("out of your stock?"); ++stop) app.press(KeyType::Enter);
  app.press("y");
  assert(folder.count("r10") == 17);
  assert(app.shows("1 line is still on the shopping list"));
}

// Two of the user's parts have the value. The scan changes which one comes first in the list.
void testTheChosenPartStaysChosen() {
  AppFolder folder("ask-own-part");
  folder.save({resistor("a", "10k", 30), resistor("b", "10k", 20)});
  Project().save(folder);
  AppDriver app(folder);
  app.press("3");
  app.press(KeyType::Enter);
  app.press(KeyType::Down);
  assert(app.shows("Choose a part to buy"));
  app.press("i");
  app.press("10k");
  app.press(KeyType::Down);
  folder.scan("b", 50);
  assert(app.waitUntil([&] { return folder.count("b") == 70; }));
  app.press(KeyType::Enter);
  assert(app.shows("is used for 100nF"));
  assert(projectsOnDisk(folder).front().overrides.at(lineKey("100nF")).find("b") == 0);
}

// One part after the other, without deleting the search from before. Right goes on with it.
void testANewSearchReplacesTheOldOne() {
  AppFolder folder("ask-search");
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9)});
  AppDriver app(folder);
  app.press("/10k");
  app.press(KeyType::Enter);
  app.press("/22k");
  app.press(KeyType::Enter);
  app.press("t1");
  app.press(KeyType::Enter);
  assert(folder.count("r22") == 8 && folder.count("r10") == 20);
  app.press("/");
  app.press(KeyType::Right);
  app.press(" ohm");
  assert(app.shows("22k ohm"));
}

// A place that is no slot: another drawer, and out of the rack.
void testMovesToATypedPlace() {
  AppFolder folder("ask-place");
  folder.save({inDrawer(resistor("r10", "10k", 20), "Drawer 3"), resistor("r22", "22k", 9)});
  AppDriver app(folder);
  app.press("/10k");
  app.press(KeyType::Enter);
  app.press("me");
  assert(app.shows("Moving 10k"));
  typeOver(app, "Drawer 5");
  assert(app.shows("was Drawer 3"));
  app.press(KeyType::Enter);
  assert(placeOf(folder, "r10") == "Drawer 5");
  assert(app.shows("Moved 10k to Drawer 5"));
  app.press("4");
  assert(app.shows("Moved 10k from Drawer 3 to Drawer 5"));
  app.press("u");
  assert(placeOf(folder, "r10") == "Drawer 3");

  app.press("2me");
  typeOver(app, "No slot yet");
  app.press(KeyType::Enter);
  assert(placeOf(folder, "r22").empty());
  assert(folder.count("r22") == 9);
  app.press("u");
  assert(!placeOf(folder, "r22").empty());
}

void testMovesWithoutAnyRack() {
  AppFolder folder("ask-place-no-rack");
  folder.save({inDrawer(resistor("r10", "10k", 20), "Drawer 3")});
  AppDriver app(folder);
  app.press("m");
  typeOver(app, "Drawer 5");
  app.press(KeyType::Enter);
  assert(placeOf(folder, "r10") == "Drawer 5");
}

// The order adds two parts. Taking it back shows both of them, and Enter is no answer.
void testTakingBackAnOrderShowsItFirst() {
  AppFolder folder("ask-take-back");
  folder.save({resistor("r10", "10k", 20)});
  const auto path = folder.root() / "order.csv";
  ofstream(path, ios::binary) << "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity,Unit Price,Extended Price\n"
                                 "1,399-CAP-ND,C0603C105K4RACTU,KEMET,CAP CER 1UF 16V X7R 0603,50,0.10,5.00\n"
                                 "2,160-LED-ND,LTST-C190GKT,Lite-On,LED GREEN CLEAR 0603,20,0.20,4.00\n";
  AppDriver app(folder);
  app.openFile(path);
  app.press(KeyType::Enter, 2);
  assert(folder.load().items().size() == 3);
  app.press("4");
  app.action("Take back the whole order");
  assert(app.shows("Take back the whole order?"));
  assert(app.shows("will be gone"));
  app.press(KeyType::Enter);
  assert(folder.load().items().size() == 3);
  app.press("x");
  assert(!app.shows("Take back the whole order?"));
  app.action("Take back the whole order");
  app.press("y");
  assert(folder.load().items().size() == 1);
  app.press("u");
  assert(folder.load().items().size() == 3);
}

// A scan came in after the order was added, and `u` beside "Added 2 parts" isn't about that scan.
void testUndoAfterAnOrderAsks() {
  AppFolder folder("ask-undo-order");
  folder.save({resistor("r10", "10k", 20)});
  const auto path = folder.root() / "order.csv";
  ofstream(path, ios::binary) << "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity,Unit Price,Extended Price\n"
                                 "1,399-CAP-ND,C0603C105K4RACTU,KEMET,CAP CER 1UF 16V X7R 0603,50,0.10,5.00\n";
  AppDriver app(folder);
  app.openFile(path);
  app.press(KeyType::Enter);
  folder.scan("r10", 3);
  assert(app.waitUntil([&] { return folder.count("r10") == 23; }));
  app.press(KeyType::Enter);
  assert(app.shows("Added 1 part"));
  app.press("u");
  assert(folder.count("r10") == 23);
  assert(app.shows("Something else has changed"));
}

const char* const kOwnList = "Name,Anzahl,MPN\n10k 0603 resistor,120,RC0603FR-0710KL\n";

// A second file is dropped while the columns of the first one are being chosen.
#ifndef _WIN32  // A dropped file only does something where paths start with a slash.
void testTheSecondFileIsShown() {
  AppFolder folder("ask-second-file");
  folder.save({resistor("r10", "10k", 20)});
  const auto own = folder.root() / "drawer.csv";
  ofstream(own, ios::binary) << kOwnList;
  const auto order = folder.root() / "order.csv";
  ofstream(order, ios::binary) << "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity,Unit Price,Extended Price\n"
                                  "1,399-CAP-ND,C0603C105K4RACTU,KEMET,CAP CER 1UF 16V X7R 0603,50,0.10,5.00\n";
  AppDriver app(folder);
  app.openFile(own);
  assert(app.shows("Goes to"));
  app.drop(order);
  assert(!app.shows("Goes to"));
  assert(app.shows("order.csv"));
  app.press(KeyType::Enter);
  assert(folder.load().items().size() == 2);
}
#endif

#ifndef _WIN32  // A dropped file only does something where paths start with a slash.
void testADroppedFileAsksAboutTheOpenRow() {
  AppFolder folder("ask-dropped-row");
  folder.save({resistor("r10", "10k", 20)});
  const auto order = folder.root() / "order.csv";
  ofstream(order, ios::binary) << "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity,Unit Price,Extended Price\n"
                                  "1,399-CAP-ND,C0603C105K4RACTU,KEMET,CAP CER 1UF 16V X7R 0603,50,0.10,5.00\n";
  AppDriver app(folder);
  app.openFile(order);
  app.press("e");
  app.click("Count");
  app.press("17");
  app.drop(order);
  assert(app.shows("Save the change?"));
  app.press(KeyType::Enter, 2);
  int pieces = 0;
  const auto stock = folder.load();
  for (const auto& item : stock.items()) pieces += item.quantity;
  assert(pieces == 37);
}
#endif

// The stores answer while the user types a note. The note stays, and Enter saves the part.
void testStoreAnswersWaitForTheUser() {
  AppFolder folder("ask-stores");
  auto part = stockPart("cap", "Capacitor", 5, "CAP-A");
  part.vendorMetadata.provider.clear();  // typed in by hand
  folder.save({part, resistor("r10", "10k", 20)});
  setUpDigiKey();
  web().answer = [](const string& url, const string&) -> string {
    if (url.find("oauth2/token") != string::npos) return kDigiKeyToken;
    return R"({"Product":{"Description":{"ProductDescription":"CAP CER 0.1UF 0603"},"Manufacturer":{"Name":"Maker"},
               "ManufacturerProductNumber":"CAP-A","ProductVariations":[]}})";
  };
  AppDriver app(folder);
  app.press("/CAP-A");
  app.press(KeyType::Enter);
  app.press("e");
  app.click("Fill in the rest");
  app.click("Notes");
  app.press("from the old lamp");
  assert(app.waitUntil([&] { return app.shows("1 store has CAP-A"); }));
  assert(app.shows("from the old lamp"));
  app.press(KeyType::Enter);
  assert(folder.load().findById("cap")->notes == "from the old lamp");
  assert(folder.load().findById("cap")->vendorMetadata.provider.empty());

  // They were for the capacitor, so the resistor doesn't get them.
  app.press("e");
  app.click("Fill in the rest");
  app.press(KeyType::Escape);
  app.press(KeyType::Escape);
  app.press("/10k");
  app.press(KeyType::Enter);
  app.press("e");
  assert(app.waitUntil([&] { return app.shows("after you closed the part"); }));
  assert(!app.shows("Fill it in"));

  // Still on the button when they come, so they open.
  app.press(KeyType::Escape);
  app.press("/CAP-A");
  app.press(KeyType::Enter);
  app.press("e");
  app.click("Fill in the rest");
  assert(app.waitUntil([&] { return app.shows("Fill it in"); }));
  app.press(KeyType::Enter);
  app.press(KeyType::Enter);
  assert(folder.load().findById("cap")->vendorMetadata.provider == "digikey");
}

// "Pair it anyway?" was left with Esc, and the next setup starts from the beginning.
void testScannerSetupStartsAgainAfterItsQuestion() {
  AppFolder folder("ask-pair");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  app.scannerReports(3);
  app.tick();
  bluetooth().nearby = {{0x123456789abcU, "Inventatory Scanner R1", -40}};
  app.openSetting("scanner");
  app.click("Pair another one");
  app.press(KeyType::Enter);
  app.press("Home Wi-Fi");
  app.press(KeyType::Enter);
  app.press("a password");
  app.press(KeyType::Enter);
  app.press("123456");
  app.press(KeyType::Enter, 3);
  assert(app.shows("Pair it anyway?"));
  app.press(KeyType::Escape);
  assert(app.shows("Send this to the scanner?"));
  app.press(KeyType::Enter);
  assert(app.shows("Pair it anyway?"));
  app.press("x");
  assert(app.shows("Send this to the scanner?"));
}

// Esc from the list of actions, on a page where a project gets its parts.
void testTheListOfActionsGoesBack() {
  AppFolder folder("ask-back");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project project;
  project.order("10K", "RES-10K", 100);
  project.save(folder);
  AppDriver app(folder);
  openStep(app, Step::Receive);
  assert(app.shows("On the way for psu"));
  app.press(" ");
  app.press("search");
  assert(app.shows("Nothing here is called that"));
  app.press(KeyType::Escape);
  app.action("Back to the project");
  assert(!app.shows("On the way for psu"));
}

void testANewFolderIsNoFileToReplace() {
  AppFolder folder("ask-path");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  app.action("Back up everything");
  const auto target = folder.root() / "stick" / "new";
  app.press(target.string());
  app.press(KeyType::Enter);
  assert(app.shows("That folder doesn't exist yet"));
  assert(!app.shows("There is a file with this name"));
}

// The line has a part already, so changing the store asks for nothing new. The answer that is still out is from the
// store before.
void testAnAnswerStaysWithItsStore() {
  AppFolder folder("ask-store-answer");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project project;
  project.choose(folder, "10K", "RES-10K");
  project.choose(folder, "100nF", "CAP-100N");
  project.save(folder);
  setUpDigiKey();
  const auto asked = make_shared<atomic<bool>>(false);
  const auto released = make_shared<atomic<bool>>(false);
  web().answer = [asked, released](const string& url, const string&) -> string {
    if (url.find("oauth2/token") != string::npos) return kDigiKeyToken;
    asked->store(true);
    waitFor([&] { return released->load(); });
    return capacitorsAtDigiKey({"LATE-PART"});
  };
  AppDriver app(folder);
  openFirstProject(app);
  app.action("See every line");
  app.press(KeyType::Enter);
  assert(app.shows("You chose"));
  app.press("/other words");
  app.press(KeyType::Enter);
  assert(app.waitUntil([&] { return asked->load(); }));
  app.press("v");
  released->store(true);
  for (int tick = 0; tick < 50; ++tick) {
    app.tick();
    this_thread::sleep_for(chrono::milliseconds(10));
  }
  assert(!app.shows("LATE-PART"));
}

#ifndef _WIN32  // A dropped file only does something where paths start with a slash.
void testADroppedProjectEndsTheQuestion() {
  AppFolder folder("ask-dropped-project");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project project;
  project.choose(folder, "10K", "RES-10K");
  project.save(folder);
  const auto other = folder.root() / "amp.csv";
  ofstream(other, ios::binary) << kPartsList;
  AppDriver app(folder);
  openStep(app, Step::Order);
  app.press("f");
  assert(app.shows("Did you order"));
  app.drop(other);
  assert(app.shows("amp"));
  app.press("y");
  app.press("3");
  assert(!app.shows("On the way"));
  for (const auto& each : projectsOnDisk(folder)) {
    for (const auto& [key, value] : each.enrichment) assert(value.find("ordered") == string::npos);
  }
}
#endif

// The part with more pieces comes first, and a scan has just turned that around.
void testAScanDoesNotChangeTheAnswer() {
  AppFolder folder("ask-candidates");
  folder.save({resistor("r10", "10k", 20), resistor("r11", "10k", 7)});
  Project().save(folder);
  AppDriver app(folder);
  openFirstProject(app);
  assert(app.shows("20 pcs"));
  app.tick();
  folder.scan("r11", 50);
  assert(app.waitUntil([&] { return folder.count("r11") == 57; }));
  assert(app.shows("20 pcs"));
  app.press(KeyType::Enter);
  assert(projectsOnDisk(folder).front().overrides.at(lineKey("10K")).find("r10") != string::npos);
}

void testANewOrganizerWithItsSlot() {
  AppFolder folder("ask-organizer-slot");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  app.press("/M3 screw");
  app.press(KeyType::Enter, 2);
  app.press(KeyType::Tab);
  app.press("100");
  app.press(KeyType::Tab);
  app.press("Blue box, B4");
  app.press(KeyType::Tab);
  app.press("4x6");
  app.press(KeyType::Enter);
  const auto store = folder.load();
  assert(store.racks().size() == 2);
  assert(any_of(store.racks().begin(), store.racks().end(), [](const InventatoryRack& rack) { return rack.code == "Blue box"; }));
  assert(any_of(store.items().begin(), store.items().end(), [&](const InventoryItem& item) { return rackLocation(item, store.racks()) == "Blue box-B4"; }));
}

// The bag was scanned while its order was open, so its pieces are in stock already.
void testAScannedBagDoesNotArriveTwice() {
  for (const bool typing : {false, true}) {
    AppFolder folder(typing ? "ask-bag-typing" : "ask-bag");
    folder.save({stockPart("res", "Resistor 10k", 1, "RES-10K")});
    Project project;
    project.confirm(folder, "10K", "res");
    project.order("10K", "RES-10K", 100);
    project.save(folder);
    AppDriver app(folder);
    openStep(app, Step::Receive);
    if (typing) app.press(KeyType::Enter);
    folder.scan("res", 100);
    assert(app.waitUntil([&] { return folder.count("res") == 101; }));
    app.press(KeyType::Enter);
    if (typing) assert(app.shows("isn't waiting any more"));
    app.press("fy");
    assert(folder.count("res") == 101);
  }
}

void testAFileThatHasChangedIsLoadedAgain() {
  AppFolder folder("ask-changed-file");
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9)});
  AppDriver app(folder);
  countFirstOfRack(app, "18");
  {
    AppDriver other(folder);
    other.press("/22k");
    other.press(KeyType::Enter);
    other.take(4);
  }
  app.press("1");
  app.press("/10k");
  app.press(KeyType::Enter);
  app.take(1);
  assert(app.shows("Another program changed your inventory"));
  assert(folder.count("r10") == 20);
  app.press("R");
  assert(app.shows("This drops everything that isn't saved"));
  assert(folder.count("r22") == 5);
  app.press("R");
  assert(app.shows("as it is in the file now"));
  app.press("1");
  app.press("/22k");
  app.press(KeyType::Enter);
  app.take(1);
  assert(folder.count("r22") == 4);
  app.action("Save 1 count");
  assert(app.shows("20 to 18"));
}

void testAFailedSearchCanBeTriedAgain() {
  AppFolder folder("ask-search-again");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project().save(folder);
  setUpDigiKey();
  AppDriver app(folder);
  openStep(app, Step::Choose);
  assert(app.waitUntil([&] { return app.shows("Press / and Enter to try again"); }));
  web().answer = [](const string& url, const string&) -> string {
    return url.find("oauth2/token") != string::npos ? kDigiKeyToken : capacitorsAtDigiKey({"CAP-NOW"});
  };
  app.press("/");
  app.press(KeyType::Enter);
  assert(app.waitUntil([&] { return app.shows("CAP-NOW"); }));
}

void testAWrongWifiPasswordCanBeChanged() {
  AppFolder folder("ask-wifi");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  bluetooth().nearby = {{0x123456789abcU, "Inventatory Scanner R1", -40}};
  bluetooth().outcome = BleProvisioningOutcome::Failed;
  app.openSetting("scanner");
  app.press(KeyType::Enter);
  for (const auto* answer : {"Home Wi-Fi", "wrong", "123456"}) {
    app.press(answer);
    app.press(KeyType::Enter);
  }
  app.press(KeyType::Enter, 2);
  assert(app.waitUntil([&] { return app.shows("That didn't work"); }));
  bluetooth().outcome = BleProvisioningOutcome::Succeeded;
  app.press("e");
  assert(app.shows("Home Wi-Fi"));
  app.press(KeyType::Enter, 4);
  assert(app.shows("Send this to the scanner?"));
  app.press("e");
  app.press(KeyType::Enter);
  app.press("right");
  app.press(KeyType::Enter, 4);
  assert(app.waitUntil([&] { return app.shows("The scanner is joining your Wi-Fi"); }));
  assert(bluetooth().received.wifiSsid == "Home Wi-Fi");
  assert(bluetooth().received.wifiPassword == "right");
  assert(bluetooth().received.pairingCode == "123456");
}

#ifndef _WIN32  // The search for an update would really go online there.
void testTheSearchForAnUpdateCanBeLeft() {
  if (!updatesAreOffered()) return;
  AppFolder folder("ask-update-leave");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.latestAvailableVersion = "99.0.0";
  assert(saveAppSettings(appSettingsPath(), settings));
  AppDriver app(folder);
  app.openSetting("version");
  app.click("Update to 99.0.0");
  assert(app.shows("Looking for the newest version"));
  app.press(KeyType::Escape);
  assert(!app.shows("Looking for the newest version"));
  for (int tick = 0; tick < 50; ++tick) {
    app.tick();
    this_thread::sleep_for(chrono::milliseconds(10));
  }
  assert(!app.shows("The update didn't work"));
}

void testAFailedUpdateIsShownOnce() {
  AppFolder folder("ask-update-failed");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  ofstream(appSettingsDirectory() / "update-status.conf", ios::binary) << "schema_version=1\nstate=failed\nversion=99.0.0\nerror=The disk is full\n";
  {
    AppDriver app(folder);
    assert(app.shows("The disk is full"));
    app.press("r");
    app.press(KeyType::Escape);
  }
  AppDriver again(folder);
  assert(!again.shows("The update didn't work"));
}
#endif

void testCapsLockClosesToo() {
  AppFolder folder("ask-caps");
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9)});
  AppDriver app(folder);
  countFirstOfRack(app, "18");
  app.press("Q");
  assert(!app.closing());
  app.press("Q");
  assert(app.closing());
}

void testStoresSayWhyTheyFoundNothing() {
  AppFolder folder("ask-stores-why");
  auto part = stockPart("cap", "Capacitor", 5, "CAP-A");
  part.vendorMetadata.provider.clear();
  folder.save({part});
  setUpDigiKey();
  AppDriver app(folder);
  app.press("e");
  app.click("Fill in the rest");
  assert(app.waitUntil([&] { return app.shows("Nothing found for CAP-A. No network"); }));
  assert(!app.shows("No store has"));
  assert(!app.shows("isn't connected"));
}

// The number was corrected while the stores looked for the old one.
void testAnAnswerForTheOldNumberIsDropped() {
  AppFolder folder("ask-old-number");
  auto part = stockPart("cap", "Capacitor", 5, "CAP-A");
  part.vendorMetadata.provider.clear();
  folder.save({part});
  setUpDigiKey();
  const auto released = make_shared<atomic<bool>>(false);
  web().answer = [released](const string& url, const string&) -> string {
    if (url.find("oauth2/token") != string::npos) return kDigiKeyToken;
    waitFor([&] { return released->load(); });
    return R"({"Product":{"Description":{"ProductDescription":"CAP CER 0.1UF 0603"},"Manufacturer":{"Name":"Maker"},
               "ManufacturerProductNumber":"CAP-A","ProductVariations":[]}})";
  };
  AppDriver app(folder);
  app.press("e");
  app.click("Fill in the rest");
  app.click("Part number");
  app.press("BC");
  app.click("Fill in the rest");
  released->store(true);
  assert(app.waitUntil([&] { return app.shows("you have changed the number since then"); }));
  assert(!app.shows("Fill it in"));
}

void testNothingToOrderIsSaid() {
  AppFolder folder("ask-sold-out");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project project;
  project.choose(folder, "100nF", "CAP-100N", 1, 0);
  project.save(folder);
  AppDriver app(folder);
  openStep(app, Step::Order);
  app.press("f");
  assert(app.shows("All of it is sold out"));
  assert(!app.shows("Did you order"));
}

// The answers of the stores are over the form, and a click on another page asks about it.
void testAClickAwayAsksAboutTheForm() {
  AppFolder folder("ask-form-answers");
  auto part = stockPart("cap", "Capacitor", 5, "CAP-A");
  part.vendorMetadata.provider.clear();
  folder.save({part});
  setUpDigiKey();
  web().answer = [](const string& url, const string&) -> string {
    if (url.find("oauth2/token") != string::npos) return kDigiKeyToken;
    return R"({"Product":{"Description":{"ProductDescription":"CAP CER 0.1UF 0603"},"Manufacturer":{"Name":"Maker"},
               "ManufacturerProductNumber":"CAP-A","ProductVariations":[]}})";
  };
  AppDriver app(folder);
  app.press("e");
  app.click("Notes");
  app.press("from the old lamp");
  app.click("Fill in the rest");
  assert(app.waitUntil([&] { return app.shows("Fill it in"); }));
  app.click("Racks");
  assert(app.shows("Save the change?"));
}

void testAskingAboutAllPartsCanBeStopped() {
  AppFolder folder("ask-refresh-stop");
  vector<InventoryItem> items;
  for (int index = 0; index < 6; ++index) {
    auto item = stockPart("cap" + to_string(index), "Capacitor " + to_string(index), 5, "CAP-" + to_string(index));
    item.vendorMetadata.provider = "digikey";
    item.vendorMetadata.providerProductNumber = "CAP-" + to_string(index) + "-ND";
    items.push_back(item);
  }
  folder.save(items);
  setUpDigiKey();
  const auto released = make_shared<atomic<bool>>(false);
  const auto details = make_shared<atomic<int>>(0);
  web().answer = [released, details](const string& url, const string&) -> string {
    if (url.find("oauth2/token") != string::npos) return kDigiKeyToken;
    details->fetch_add(1);
    waitFor([&] { return released->load(); });
    return R"({"Product":{"Description":{"ProductDescription":"CAP CER 0.1UF 0603"},"Manufacturer":{"Name":"Maker"},
               "ManufacturerProductNumber":"CAP-0","ProductVariations":[]}})";
  };
  AppDriver app(folder);
  app.openSetting("names and specs");
  assert(app.waitUntil([&] { return details->load() == 1; }));
  app.openSetting("names and specs");
  app.click("Stop");
  released->store(true);
  assert(app.waitUntil([&] { return app.shows("DigiKey updated 1 part"); }));
  assert(app.shows("Update them"));
  assert(details->load() == 1);
}

void testAPartWithoutALinkIsLookedUp() {
  AppFolder folder("ask-look-up");
  folder.save({stockPart("cap", "Capacitor", 5, "CAP-A")});
  AppDriver app(folder);
  app.action("Look for it at DigiKey");
  assert(desktop().openedPages.size() == 1);
  assert(desktop().openedPages.front().find("CAP-A") != string::npos);
}

// What a bag holds decides which rack it goes into, so a scanned one gets its slot with the answer of the store.
void digiKeyKnowsAResistor() {
  setUpDigiKey();
  web().answer = [](const string& url, const string&) -> string {
    if (url.find("oauth2/token") != string::npos) return kDigiKeyToken;
    return R"({"Product":{"Description":{"ProductDescription":"RES 33K OHM 0603"},"Manufacturer":{"Name":"Maker"},
               "ManufacturerProductNumber":"RES-33K","ProductVariations":[],"Category":{"Name":"Resistors"}}})";
  };
}

bool anyInARack(const AppFolder& folder, const string& name) {
  const auto items = folder.load().items();
  return any_of(items.begin(), items.end(), [&](const InventoryItem& item) { return item.partName.find(name) != string::npos && !item.rackId.empty(); });
}

// The slot was free when the form was opened, and a scanned bag went into it before the form was saved.
void testANewPartWhoseSlotWasTaken() {
  AppFolder folder("ask-slot-taken");
  folder.save({resistor("r10", "10k", 20)});
  digiKeyKnowsAResistor();
  AppDriver app(folder);
  app.press("2");
  app.press(KeyType::Down);
  assert(app.shows("Free slot"));
  app.press(KeyType::Enter);
  app.press("22k resistor");
  app.press(KeyType::Tab, 2);
  app.press("100");
  folder.scanBag("RES-33K-ND", "RES-33K", 50);
  assert(app.waitUntil([&] { return anyInARack(folder, "33K"); }));
  app.press(KeyType::Enter);
  const auto store = folder.load();
  assert(store.items().size() == 3);
  set<string> places;
  for (const auto& item : store.items()) places.insert(rackLocation(item, store.racks()));
  assert(places.size() == 3);
  assert(app.shows("Its slot was taken in the meantime"));
}

// Only the answer of the store says what is in the bag, and that is what closes the order.
void testTheAnswerOfTheStoreClosesTheOrder() {
  AppFolder folder("ask-bag-answer");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project project;
  project.order("100nF", "CAP-A", 100);
  project.save(folder);
  setUpDigiKey();
  const auto released = make_shared<atomic<bool>>(false);
  web().answer = [released](const string& url, const string&) -> string {
    if (url.find("oauth2/token") != string::npos) return kDigiKeyToken;
    waitFor([&] { return released->load(); });
    return R"json({"Product":{"Description":{"ProductDescription":"CAP CER 0.1UF 16V X7R 0603"},"Manufacturer":{"Name":"Maker"},
        "ManufacturerProductNumber":"CAP-A","ProductVariations":[],"Category":{"Name":"Capacitors"},
        "Parameters":[{"ParameterText":"Capacitance","ValueText":"0.1 µF"},{"ParameterText":"Package / Case","ValueText":"0603 (1608 Metric)"}]}})json";
  };
  AppDriver app(folder);
  openStep(app, Step::Receive);
  folder.scanBag("CAP-A-ND", "CAP-A", 100);
  assert(app.waitUntil([&] { return folder.load().items().size() == 2; }));
  assert(app.shows("100nF"));
  released->store(true);
  assert(app.shows("On the way for psu"));
  assert(app.waitUntil([&] { return !app.shows("On the way for psu"); }));
  app.press("fy");
  int pieces = 0;
  const auto stock = folder.load();
  for (const auto& item : stock.items()) pieces += item.quantity;
  assert(pieces == 105);
}

vector<InventoryItem> partsFromDigiKey(int count) {
  vector<InventoryItem> items;
  for (int index = 1; index <= count; ++index) items.push_back(stockPart("p" + to_string(index), "Part " + to_string(index), 10, "PART-" + to_string(index)));
  for (auto& item : items) {
    item.digikeyPartNumber = item.id + "-ND";
    item.vendorMetadata.provider = "digikey";
    item.vendorMetadata.providerProductNumber = item.digikeyPartNumber;
    item.manufacturer = "Unknown";
  }
  return items;
}

// A scan and an undo in the middle of the run must not find an inventory that isn't saved.
void testScansGoOnWhileTheStoresAreAsked() {
  AppFolder folder("ask-all-parts");
  folder.save(partsFromDigiKey(3));
  setUpDigiKey();
  const auto answers = make_shared<atomic<int>>(0);
  const auto released = make_shared<atomic<bool>>(false);
  web().answer = [answers, released](const string& url, const string&) -> string {
    if (url.find("oauth2/token") != string::npos) return kDigiKeyToken;
    if (answers->fetch_add(1) > 0) waitFor([&] { return released->load(); });
    return R"({"Product":{"Description":{"ProductDescription":"New words"},"Manufacturer":{"Name":"Maker"},
               "ManufacturerProductNumber":"ANY","ProductVariations":[]}})";
  };
  AppDriver app(folder);
  app.openSetting("names and specs");
  assert(app.waitUntil([&] { return answers->load() == 2; }));
  folder.scan("p1", 5);
  assert(app.waitUntil([&] { return folder.count("p1") == 15; }));
  assert(!app.shows("Press R"));
  const auto entries = [&] {
    vector<InventoryCommit> commits;
    assert(loadInventoryCommits(folder.database(), commits));
    return commits.size();
  };
  const auto before = entries();
  released->store(true);
  assert(app.waitUntil([&] { return app.shows("DigiKey updated 3 parts"); }));
  const auto stock = folder.load();
  for (const auto& item : stock.items()) assert(item.manufacturer == "Maker");
  assert(folder.count("p1") == 15);
  assert(entries() == before + 1);  // hundreds of them would hide what the user did
  assert(app.shows("Updated"));
}

// The first part is answered and the second one takes long, so the run is in the middle.
struct StoresAreAsked {
  explicit StoresAreAsked(const string& name) : folder(name) {
    folder.save(partsFromDigiKey(3));
    setUpDigiKey();
    web().answer = [answers = answers, released = released](const string& url, const string&) -> string {
      if (url.find("oauth2/token") != string::npos) return kDigiKeyToken;
      if (answers->fetch_add(1) > 0) waitFor([&] { return released->load(); });
      return R"({"Product":{"Description":{"ProductDescription":"New words"},"Manufacturer":{"Name":"Maker"},
                 "ManufacturerProductNumber":"ANY","ProductVariations":[]}})";
    };
    app.emplace(folder);
    app->openSetting("names and specs");
    assert(app->waitUntil([&] { return answers->load() == 2; }));
  }
  ~StoresAreAsked() { released->store(true); }
  string makerOf(const string& id) const { return folder.load().findById(id)->manufacturer; }

  AppFolder folder;
  shared_ptr<atomic<int>> answers = make_shared<atomic<int>>(0);
  shared_ptr<atomic<bool>> released = make_shared<atomic<bool>>(false);
  optional<AppDriver> app;
};

string firstAsked(const StoresAreAsked& stores) {
  for (const char* id : {"p1", "p2", "p3"}) {
    if (stores.makerOf(id) == "Maker") return id;
  }
  return {};
}

// `q` closes the app, and so does closing its window.
void testClosingKeepsWhatTheStoresHaveSent() {
  for (const bool window : {false, true}) {
    StoresAreAsked stores(window ? "ask-all-window" : "ask-all-close");
    if (!window) stores.app->press("1q");
    stores.released->store(true);
    assert(stores.app->quit());
    assert(!firstAsked(stores).empty());
  }
}

// "Close without it" is about everything that isn't saved.
void testClosingWithoutSavingSavesNothing() {
  StoresAreAsked stores("ask-all-drop");
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    stores.app->press("1");
    stores.app->press(KeyType::Enter);
    stores.app->setCount(4);
    stores.app->press("q");
    assert(stores.app->shows("Close without it"));
    // The page has a button for that, and R would do nothing here.
    assert(!stores.app->shows("Press R"));
    stores.app->press("d");
  }
  stores.released->store(true);
  assert(stores.app->quit());
  const auto stock = stores.folder.load();
  for (const auto& item : stock.items()) assert(item.quantity == 10);
}

// The user corrects the number of a part while the store still looks for the old one.
void testACorrectedNumberIsNotFilledWithTheOldPart() {
  StoresAreAsked stores("ask-all-corrected");
  auto& app = *stores.app;
  app.press("1/Part 3");
  app.press(KeyType::Enter);
  app.press("e");
  for (int field = 0; field < 20 && !app.shows("DigiKey no."); ++field) app.press(KeyType::Tab);
  app.click("DigiKey no.");
  app.press("X");
  app.press(KeyType::Enter);
  assert(stores.folder.load().findById("p3")->digikeyPartNumber == "p3-NDX");
  stores.released->store(true);
  assert(app.waitUntil([&] { return app.shows("DigiKey updated 2 parts"); }));
  assert(stores.makerOf("p1") == "Maker");
  assert(stores.makerOf("p3") == "Unknown");
}

// The answer for the old number is there already, but it isn't in the inventory yet.
void testACorrectedNumberDropsTheAnswerThatWaits() {
  StoresAreAsked stores("ask-all-corrected-late");
  auto& app = *stores.app;
  app.press("1/Part 1");
  app.press(KeyType::Enter);
  app.press("e");
  for (int field = 0; field < 20 && !app.shows("DigiKey no."); ++field) app.press(KeyType::Tab);
  app.click("DigiKey no.");
  app.press("X");
  app.press(KeyType::Enter);
  assert(stores.folder.load().findById("p1")->digikeyPartNumber == "p1-NDX");
  assert(stores.makerOf("p1") == "Unknown");
  stores.released->store(true);
  assert(app.waitUntil([&] { return app.shows("DigiKey updated 2 parts, 1 left as it was"); }));
  assert(stores.makerOf("p1") == "Unknown");
  assert(stores.makerOf("p3") == "Maker");
}

// The answers are saved when the app closes. If that doesn't work, the user can still stay.
void testClosingAsksWhenAnAnswerCannotBeSaved() {
  StoresAreAsked stores("ask-all-close-full");
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    stores.app->press("1q");
    assert(stores.app->shows("Close without it"));
    stores.app->press(KeyType::Escape);
  }
  stores.app->press("R");
  assert(!firstAsked(stores).empty());
  stores.released->store(true);
}

// The answer is there already, and the user has another name for the maker.
void testWhatTheUserTypesWinsOverTheStore() {
  StoresAreAsked stores("ask-all-typed");
  auto& app = *stores.app;
  app.press("1/Part 1");
  app.press(KeyType::Enter);
  app.press("e");
  app.click("Notes");
  app.press("from the old lamp");
  app.press(KeyType::Enter);
  const auto saved = *stores.folder.load().findById("p1");
  assert(saved.notes == "from the old lamp");
  assert(saved.manufacturer == "Maker");
}

void testARowThatIsMissingIsNamed() {
  AppFolder folder("ask-missing-row");
  folder.save({resistor("r10", "10k", 20)});
  const auto file = folder.root() / "lamp.csv";
  ofstream(file, ios::binary) << "Designator,Designation,Footprint,Quantity\nR1,10k,R_0603,1\n\"C1,C2\",,C_0603,2\n"
                                 "C3,1uF,C_0603,lots\nH1,,MountingHole_3.2mm,1\n";
  AppDriver app(folder);
  app.openFile(file);
  assert(app.shows("Check these rows in your file"));
  assert(app.shows("Row 3: no value for C1,C2"));
  assert(app.shows("Row 4: 1uF has a count that can't be read"));
  assert(!app.shows("Row 5"));
  assert(app.shows("1 row in the file is nothing you buy"));
  assert(!app.shows("You have every part"));
}

void testUndoOfANewPartClosesIt() {
  AppFolder folder("ask-undo-new");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  app.press("nM3 screw");
  app.press(KeyType::Enter);
  app.press(KeyType::Tab);
  app.press("100");
  app.press(KeyType::Enter);
  assert(folder.load().items().size() == 2);
  assert(app.shows("Specs"));
  app.press("u");
  assert(folder.load().items().size() == 1);
  app.tick();
  assert(!app.shows("Specs"));
}

void testASearchInAnEmptyInventoryIsShown() {
  AppFolder folder("ask-empty");
  folder.save({});
  AppDriver app(folder);
  app.press("/M3 screw");
  assert(app.shows("You don't have M3 screw yet."));
  app.press(KeyType::Escape);
  app.press("2");
  assert(app.shows("rack"));
}

// The page says "Press R", so R has to work on it.
void testRSavesWhileCounting() {
  AppFolder folder("ask-count-retry");
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9)});
  AppDriver app(folder);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press("/10k");
    app.press(KeyType::Enter);
    app.take(1);
    app.press("u");
    assert(faults.happened());
  }
  app.press("2");
  app.action("Count what is in");
  assert(app.shows("Press R"));
  app.press("R");
  assert(!app.shows("Press R"));
  assert(app.shows("Counting"));
}

#ifndef _WIN32  // A dropped file only does something where paths start with a slash.
void testADroppedFileThatCantBeUsedChangesNothing() {
  AppFolder folder("ask-drop-columns");
  folder.save({resistor("r10", "10k", 20)});
  const auto parts = folder.root() / "parts.csv";
  ofstream(parts, ios::binary) << "What,How many\nM3 screw,100\n";
  const auto broken = folder.root() / "broken.csv";
  ofstream(broken, ios::binary) << "Designator,Footprint,Quantity\nR1,R_0603,1\n";
  AppDriver app(folder);
  app.openFile(parts);
  assert(app.shows("Goes to"));
  app.drop(broken);
  assert(app.shows("no column with values"));
  assert(app.shows("Goes to"));
}
#endif

#ifndef _WIN32  // A dropped file only does something where paths start with a slash.
void testAPartsListOpensOverAnOrder() {
  AppFolder folder("ask-drop-list");
  folder.save({resistor("r10", "10k", 20)});
  const auto order = folder.root() / "order.csv";
  ofstream(order, ios::binary) << "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity,Unit Price,Extended Price\n"
                                  "1,160-LED-ND,LTST-C190GKT,Lite-On,LED GREEN CLEAR 0603,20,0.20,4.00\n";
  const auto list = folder.root() / "lamp.csv";
  ofstream(list, ios::binary) << kPartsList;
  AppDriver app(folder);
  app.openFile(order);
  assert(app.shows("New"));
  app.drop(list);
  assert(app.shows("lamp"));
  assert(app.shows("To choose") || app.shows("To confirm"));
  app.press("1");
  assert(app.shows("1 part"));
}
#endif

void testAnImportSaysThatAllIsFilledIn() {
  AppFolder folder("ask-import-filled");
  folder.save({resistor("r10", "10k", 20)});
  const auto order = folder.root() / "order.csv";
  ofstream(order, ios::binary) << "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity,Unit Price,Extended Price\n"
                                  "1,160-LED-ND,LTST-C190GKT,Lite-On,LED GREEN CLEAR 0603,20,0.20,4.00\n";
  setUpDigiKey();
  web().answer = [](const string& url, const string&) -> string {
    if (url.find("oauth2/token") != string::npos) return kDigiKeyToken;
    return R"({"Product":{"Description":{"ProductDescription":"LED GREEN"},"Manufacturer":{"Name":"Lite-On"},
               "ManufacturerProductNumber":"LTST-C190GKT","ProductVariations":[]}})";
  };
  AppDriver app(folder);
  app.openFile(order);
  app.press(KeyType::Enter);
  app.press(KeyType::Enter);
  assert(app.waitUntil([&] { return app.shows("DigiKey filled in 1 part"); }));
  assert(!app.shows("didn't answer"));
}

// A scan has put a part into the rack while the question was open.
void testARackThatFillsUpIsNotDeleted() {
  AppFolder folder("ask-rack-fills");
  folder.save({});
  digiKeyKnowsAResistor();
  AppDriver app(folder);
  app.press("2n");
  app.click("Printed rack");
  app.press(KeyType::Tab);
  app.press("Resistors");
  app.press(KeyType::Enter);
  assert(folder.load().racks().size() == 1);
  app.action("Delete ");
  assert(app.shows("It is empty."));
  folder.scanBag("RES-33K-ND", "RES-33K", 50);
  assert(app.waitUntil([&] { return anyInARack(folder, "33K"); }));
  app.tick();
  assert(app.shows("There is a part in it now"));
  app.press(KeyType::Enter);
  assert(folder.load().racks().size() == 1);
}

// The scan took more than what the count leaves.
void testACountNeverGoesBelowZero() {
  AppFolder folder("ask-count-zero");
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9)});
  AppDriver app(folder);
  app.press("2");
  app.action("Count what is in");
  app.press("5");
  app.press(KeyType::Enter);
  folder.scan("r10", -18);
  assert(app.waitUntil([&] { return folder.count("r10") == 2; }));
  app.press("f");
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 0);
}

void connectDigiKey(AppDriver& app, const string& clientId, const string& secret) {
  app.press(KeyType::Enter);
  app.press(clientId);
  app.press(KeyType::Enter);
  app.press(secret);
  app.press(KeyType::Enter, 3);
}

// The stored ID is in the field, and a pasted one has to replace it.
void testANewKeyReplacesTheOldOne() {
  AppFolder folder("ask-new-key");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  setUpDigiKey();
  web().answer = [](const string&, const string&) -> string { return kDigiKeyToken; };
  AppDriver app(folder);
  app.openSetting("DigiKey");
  app.click("Change the keys");
  connectDigiKey(app, "NEW-ID", "new-secret ");
  AppSettings saved;
  assert(loadAppSettings(appSettingsPath(), saved));
  assert(saved.digiKeyClientId == "NEW-ID");
  assert(keyring().secrets["digikey-client-secret"] == "new-secret");
}

void testAWrongKeyIsSaidAtOnce() {
  AppFolder folder("ask-wrong-key");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  web().answer = [](const string&, const string&) -> string { return R"({"error":"invalid_client"})"; };
  AppDriver app(folder);
  app.openSetting("DigiKey");
  app.press(KeyType::Enter, 2);
  assert(app.shows("Type the client ID"));
  app.press("MY-ID");
  app.press(KeyType::Enter);
  app.press("wrong");
  app.press(KeyType::Enter, 3);
  assert(app.waitUntil([&] { return app.shows("DigiKey doesn't work yet"); }));
}

// The store still looks at the wrong key when the right one is typed.
void testANewKeyIsTestedAfterTheOldOne() {
  AppFolder folder("ask-new-key");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const auto released = make_shared<atomic<bool>>(false);
  web().answer = [released](const string& url, const string&) -> string {
    if (url.find("old-key") == string::npos) return R"({"Errors":[],"SearchResults":{"NumberOfResult":0,"Parts":[]}})";
    waitFor([&] { return released->load(); });
    return R"({"Errors":[{"Message":"Invalid unique identifier."}],"SearchResults":null})";
  };
  AppDriver app(folder);
  app.openSetting("Mouser");
  const auto type = [&](const string& key) {
    app.press(KeyType::Enter);
    app.press(key);
    app.press(KeyType::Enter, 2);
  };
  type("old-key");
  app.click("Change the keys");
  type("new-key");
  released->store(true);
  assert(app.waitUntil([&] { return app.shows("Mouser works") || app.shows("Mouser doesn't work yet"); }));
  assert(app.shows("Mouser works"));
}

// The result of the change before still offers its own undo.
void testUndoAfterALongMessageIsAboutTheLastChange() {
  AppFolder folder("ask-undo-long");
  folder.save({stockPart("res", "Resistor 10k", 2, "RES-10K"), stockPart("cap", "Capacitor 100nF", 1, "CAP-A"), mergeTestItem("led", "Red LED", 5)});
  Project project;
  project.order("10K", "RES-10K", 100);
  project.confirm(folder, "10K", "res");
  project.order("100nF", "CAP-A", 50);
  project.confirm(folder, "100nF", "cap");
  project.save(folder);
  AppDriver app(folder);
  openStep(app, Step::Receive);
  app.press("fy");
  assert(folder.count("res") == 102);
  assert(folder.count("cap") == 51);
  app.press("1/Red LED");
  app.press(KeyType::Enter);
  app.setCount(6);
  assert(app.shows("u undo"));
  app.press("4/10k");
  app.press(KeyType::Enter);
  app.action("Take back the whole delivery");
  app.press("y");
  assert(folder.count("res") == 2);
  assert(app.shows("The orders are open again"));
  app.press("u");
  assert(folder.count("res") == 102);
  assert(folder.count("led") == 6);
}

// A DigiKey part that was also scanned from a Mouser bag.
void testThePageOfAnotherStoreOpens() {
  AppFolder folder("ask-other-store");
  auto part = stockPart("cap", "Capacitor", 5, "CAP-A");
  part.productUrl = "https://example.invalid/digikey/cap-a";
  VendorProductMetadata mouser;
  mouser.provider = "mouser";
  mouser.providerProductNumber = "80-CAP-A";
  mouser.productUrl = "https://example.invalid/mouser/cap-a";
  part.vendorSources = {mouser};
  folder.save({part});
  AppDriver app(folder);
  app.action("Open its page at Mouser");
  assert(desktop().openedPages == vector<string>{mouser.productUrl});
}

}  // namespace

void inventatory_test::registerAppQuestionTests(TestList& tests) {
  tests.add("app", "CountReviewShowsAllCounts", testCountReviewShowsAllCounts);
  tests.add("app", "ACountByHandReplacesTheOlderOne", testACountByHandReplacesTheOlderOne);
  tests.add("app", "ClosingAsksAgainAboutCounts", testClosingAsksAgainAboutCounts);
  tests.add("app", "AnUpdateWaitsForCounts", testAnUpdateWaitsForCounts);
  tests.add("app", "ATypedCountStaysWithItsPart", testATypedCountStaysWithItsPart);
  tests.add("app", "DeletingARackEndsWhenAnotherIsClicked", testDeletingARackEndsWhenAnotherIsClicked);
  tests.add("app", "DeletingAProjectNamesIt", testDeletingAProjectNamesIt);
  tests.add("app", "CollectingStaysWithTheChosenProject", testCollectingStaysWithTheChosenProject);
  tests.add("app", "CollectingSaysWhatIsLeft", testCollectingSaysWhatIsLeft);
  tests.add("app", "TheChosenPartStaysChosen", testTheChosenPartStaysChosen);
  tests.add("app", "ANewSearchReplacesTheOldOne", testANewSearchReplacesTheOldOne);
  tests.add("app", "MovesToATypedPlace", testMovesToATypedPlace);
  tests.add("app", "MovesWithoutAnyRack", testMovesWithoutAnyRack);
  tests.add("app", "TakingBackAnOrderShowsItFirst", testTakingBackAnOrderShowsItFirst);
  tests.add("app", "UndoAfterAnOrderAsks", testUndoAfterAnOrderAsks);
#ifndef _WIN32
  tests.add("app", "TheSecondFileIsShown", testTheSecondFileIsShown);
  tests.add("app", "ADroppedFileAsksAboutTheOpenRow", testADroppedFileAsksAboutTheOpenRow);
#endif
  tests.add("app", "StoreAnswersWaitForTheUser", testStoreAnswersWaitForTheUser);
  tests.add("app", "ScannerSetupStartsAgainAfterItsQuestion", testScannerSetupStartsAgainAfterItsQuestion);
  tests.add("app", "TheListOfActionsGoesBack", testTheListOfActionsGoesBack);
  tests.add("app", "ANewFolderIsNoFileToReplace", testANewFolderIsNoFileToReplace);
  tests.add("app", "AnAnswerStaysWithItsStore", testAnAnswerStaysWithItsStore);
#ifndef _WIN32
  tests.add("app", "ADroppedProjectEndsTheQuestion", testADroppedProjectEndsTheQuestion);
#endif
  tests.add("app", "AScanDoesNotChangeTheAnswer", testAScanDoesNotChangeTheAnswer);
  tests.add("app", "ANewOrganizerWithItsSlot", testANewOrganizerWithItsSlot);
  tests.add("app", "AScannedBagDoesNotArriveTwice", testAScannedBagDoesNotArriveTwice);
  tests.add("app", "AFileThatHasChangedIsLoadedAgain", testAFileThatHasChangedIsLoadedAgain);
  tests.add("app", "AFailedSearchCanBeTriedAgain", testAFailedSearchCanBeTriedAgain);
  tests.add("app", "AWrongWifiPasswordCanBeChanged", testAWrongWifiPasswordCanBeChanged);
#ifndef _WIN32
  tests.add("app", "TheSearchForAnUpdateCanBeLeft", testTheSearchForAnUpdateCanBeLeft);
  tests.add("app", "AFailedUpdateIsShownOnce", testAFailedUpdateIsShownOnce);
#endif
  tests.add("app", "CapsLockClosesToo", testCapsLockClosesToo);
  tests.add("app", "StoresSayWhyTheyFoundNothing", testStoresSayWhyTheyFoundNothing);
  tests.add("app", "AnAnswerForTheOldNumberIsDropped", testAnAnswerForTheOldNumberIsDropped);
  tests.add("app", "NothingToOrderIsSaid", testNothingToOrderIsSaid);
  tests.add("app", "AClickAwayAsksAboutTheForm", testAClickAwayAsksAboutTheForm);
  tests.add("app", "AskingAboutAllPartsCanBeStopped", testAskingAboutAllPartsCanBeStopped);
  tests.add("app", "APartWithoutALinkIsLookedUp", testAPartWithoutALinkIsLookedUp);
  tests.add("app", "ANewPartWhoseSlotWasTaken", testANewPartWhoseSlotWasTaken);
  tests.add("app", "TheAnswerOfTheStoreClosesTheOrder", testTheAnswerOfTheStoreClosesTheOrder);
  tests.add("app", "ScansGoOnWhileTheStoresAreAsked", testScansGoOnWhileTheStoresAreAsked);
  tests.add("app", "ClosingKeepsWhatTheStoresHaveSent", testClosingKeepsWhatTheStoresHaveSent);
  tests.add("app", "ARowThatIsMissingIsNamed", testARowThatIsMissingIsNamed);
  tests.add("app", "UndoOfANewPartClosesIt", testUndoOfANewPartClosesIt);
  tests.add("app", "ASearchInAnEmptyInventoryIsShown", testASearchInAnEmptyInventoryIsShown);
  tests.add("app", "RSavesWhileCounting", testRSavesWhileCounting);
#ifndef _WIN32
  tests.add("app", "ADroppedFileThatCantBeUsedChangesNothing", testADroppedFileThatCantBeUsedChangesNothing);
  tests.add("app", "APartsListOpensOverAnOrder", testAPartsListOpensOverAnOrder);
#endif
  tests.add("app", "AnImportSaysThatAllIsFilledIn", testAnImportSaysThatAllIsFilledIn);
  tests.add("app", "ARackThatFillsUpIsNotDeleted", testARackThatFillsUpIsNotDeleted);
  tests.add("app", "ACountNeverGoesBelowZero", testACountNeverGoesBelowZero);
  tests.add("app", "ClosingWithoutSavingSavesNothing", testClosingWithoutSavingSavesNothing);
  tests.add("app", "ACorrectedNumberIsNotFilledWithTheOldPart", testACorrectedNumberIsNotFilledWithTheOldPart);
  tests.add("app", "ACorrectedNumberDropsTheAnswerThatWaits", testACorrectedNumberDropsTheAnswerThatWaits);
  tests.add("app", "ClosingAsksWhenAnAnswerCannotBeSaved", testClosingAsksWhenAnAnswerCannotBeSaved);
  tests.add("app", "ANewKeyIsTestedAfterTheOldOne", testANewKeyIsTestedAfterTheOldOne);
  tests.add("app", "WhatTheUserTypesWinsOverTheStore", testWhatTheUserTypesWinsOverTheStore);
  tests.add("app", "ANewKeyReplacesTheOldOne", testANewKeyReplacesTheOldOne);
  tests.add("app", "AWrongKeyIsSaidAtOnce", testAWrongKeyIsSaidAtOnce);
  tests.add("app", "UndoAfterALongMessageIsAboutTheLastChange", testUndoAfterALongMessageIsAboutTheLastChange);
  tests.add("app", "ThePageOfAnotherStoreOpens", testThePageOfAnotherStoreOpens);
}
