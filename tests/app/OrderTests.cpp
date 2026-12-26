// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// A project from its parts list to the build: choose, order, receive, take from stock.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "app/AppDriver.h"
#include "app/StandIns.h"
#include "app/ProjectFixtures.h"
#include "support/DatabaseCheck.h"
#include "support/DiskFaults.h"
#include "support/FileFixtures.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include "core/bom/BomMatch.h"
#include "core/bom/BomProjectProgress.h"
#include "core/bom/BomProjectStore.h"
#include "core/vendor/VendorOfferStore.h"
#include "core/inventory/VendorProvider.h"
#include "import/bom/BomImport.h"

#include <atomic>
#include <fstream>
#include <memory>

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// Ordering

// Three resistors are needed, but the store sells no fewer than ten.
void testCartFileHoldsWhatTheStoreWillSell() {
  AppFolder folder("cart");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project project;
  project.choose(folder, "10K", "RES-10K", 10);
  project.choose(folder, "100nF", "CAP-100N");
  project.save(folder);
  AppDriver app(folder);
  openStep(app, Step::Order);
  desktop().pick = folder.root() / "cart.csv";
  app.press("c");

  const auto cart = readTextFile(folder.root() / "cart.csv");
  assert(cart.find("10,\"RES-10K-ND\"") != string::npos || cart.find("10,RES-10K-ND") != string::npos);
  assert(cart.find("2,\"CAP-100N-ND\"") != string::npos || cart.find("2,CAP-100N-ND") != string::npos);
}

void testMarkingAnOrderKeepsTheOrderedQuantity() {
  AppFolder folder("mark-ordered");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project project;
  project.choose(folder, "10K", "RES-10K", 10);
  project.choose(folder, "100nF", "CAP-100N");
  project.save(folder);
  AppDriver app(folder);
  openStep(app, Step::Order);
  app.press("m");
  assert(!orderOnDisk(folder, "10K").has_value());  // It asks first.
  app.press("y");
  assert(orderOnDisk(folder, "10K") == 10);
  assert(orderOnDisk(folder, "100nF") == 2);
}

// The store has sold out of the capacitor, so the cart file leaves it out. It was not ordered.
void testAPartThatCannotBeBoughtIsNotMarkedAsOrdered() {
  AppFolder folder("mark-sold-out");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project project;
  project.choose(folder, "10K", "RES-10K");
  project.choose(folder, "100nF", "CAP-100N", 1, 0);
  project.save(folder);
  AppDriver app(folder);
  openStep(app, Step::Order);
  app.press("my");
  assert(orderOnDisk(folder, "10K") == 3);
  assert(!orderOnDisk(folder, "100nF").has_value());
}

// Receiving

void testReceivingAnOrderAddsThePiecesAndClosesIt() {
  AppFolder folder("receive");
  folder.save({mergeTestItem("led", "Red LED", 5), stockPart("res", "Resistor 10k", 2, "RES-10K")});
  Project project;
  project.order("10K", "RES-10K", 100);
  project.confirm(folder, "10K", "res");
  project.save(folder);
  AppDriver app(folder);
  openStep(app, Step::Receive);
  app.press(KeyType::Enter);
  app.press("90");  // Ten are missing from the bag.
  app.press(KeyType::Enter);
  assert(folder.count("res") == 92);
  assert(folder.count("led") == 5);
  assert(folder.load().items().size() == 2);
  assert(!orderOnDisk(folder, "10K").has_value());
}

void testReceivingFindsThePartByItsNumber() {
  AppFolder folder("receive-by-number");
  folder.save({mergeTestItem("led", "Red LED", 5), stockPart("res", "Precision part", 2, "RES-10K")});
  Project project;
  project.order("10K", "RES-10K", 100);
  project.save(folder);
  AppDriver app(folder);
  openStep(app, Step::Receive);
  app.press("a");
  assert(folder.count("res") == 102);
  assert(folder.load().items().size() == 2);
  assert(!orderOnDisk(folder, "10K").has_value());
}

// No offer is saved for the ordered part, so its store number is empty, as it is for the LED.
void testADeliveryWithoutAStoreNumberIsANewPart() {
  AppFolder folder("receive-no-number");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project project;
  project.order("10K", "RES-10K", 100);
  project.save(folder);
  AppDriver app(folder);
  openStep(app, Step::Receive);
  app.press("a");
  assert(folder.count("led") == 5);
  assert(folder.load().items().size() == 2);
}

void testReceivingZeroKeepsTheOrderOpen() {
  AppFolder folder("receive-zero");
  folder.save({stockPart("res", "Resistor 10k", 2, "RES-10K")});
  Project project;
  project.order("10K", "RES-10K", 100);
  project.confirm(folder, "10K", "res");
  project.save(folder);
  AppDriver app(folder);
  openStep(app, Step::Receive);
  app.press(KeyType::Enter);
  app.press("0");
  app.press(KeyType::Enter);
  assert(folder.count("res") == 2);
  assert(orderOnDisk(folder, "10K") == 100);
}

// The parts are only in memory, so the order must still be open on disk.
void testAnUnsavedDeliveryLeavesTheOrderOpen() {
  AppFolder folder("receive-full-disk");
  folder.save({stockPart("res", "Resistor 10k", 2, "RES-10K")});
  Project project;
  project.order("10K", "RES-10K", 100);
  project.confirm(folder, "10K", "res");
  project.save(folder);
  AppDriver app(folder);
  openStep(app, Step::Receive);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press("a");
  }
  app.press("q");
  assert(!app.closing());  // It asks what to do with the unsaved delivery.
  app.press(KeyType::Escape);
  assert(folder.count("res") == 2);
  assert(orderOnDisk(folder, "10K") == 100);
  app.press("R");
  assert(folder.count("res") == 102);
  assert(!orderOnDisk(folder, "10K").has_value());
}

// The pieces go out again, so the order must wait for them again. It says so, because the project is not on screen.
void testUndoingADeliveryOpensTheOrderAgain() {
  AppFolder folder("undo-receive");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project project;
  project.order("10K", "RES-10K", 100);
  project.order("100nF", "CAP-100N", 50);
  project.save(folder);
  {
    AppDriver app(folder);
    openStep(app, Step::Receive);
    app.press("a");
    assert(!orderOnDisk(folder, "10K").has_value());
    assert(folder.load().items().size() == 3);
    app.press("1");
    app.press("+");  // Something else in between.
  }
  AppDriver app(folder);
  app.press(KeyType::CtrlZ);
  assert(!orderOnDisk(folder, "10K").has_value());
  app.press(KeyType::CtrlZ);
  assert(folder.load().items().size() == 1);
  assert(orderOnDisk(folder, "10K") == 100);
  assert(orderOnDisk(folder, "100nF") == 50);
  assert(app.shows("Received 2 parts for psu"));
  assert(app.shows("open again"));
  assert(projectsOnDisk(folder).front().overrides.empty());

  // It arrives a second time.
  openStep(app, Step::Receive);
  app.press("a");
  assert(folder.load().items().size() == 3);
  assert(!orderOnDisk(folder, "10K").has_value());
}

// The same in the history, and back: a delivery that counts again may not be received twice.
void testReversingADeliveryFollowsTheOrder() {
  AppFolder folder("reverse-receive");
  folder.save({stockPart("res", "Resistor 10k", 2, "RES-10K")});
  Project project;
  project.order("10K", "RES-10K", 100);
  project.confirm(folder, "10K", "res");
  const auto confirmed = project.saved.overrides;
  project.save(folder);
  AppDriver app(folder);
  openStep(app, Step::Receive);
  app.press("a");
  assert(folder.count("res") == 102);
  app.press("5v");
  app.press(KeyType::Enter);
  assert(folder.count("res") == 2);
  assert(orderOnDisk(folder, "10K") == 100);
  assert(projectsOnDisk(folder).front().overrides == confirmed);
  app.press("1");
  app.press(KeyType::CtrlZ);
  assert(folder.count("res") == 102);
  assert(!orderOnDisk(folder, "10K").has_value());
}

// Projects

void testAFailedProjectSaveIsTriedAgain() {
  AppFolder folder("project-full-disk");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project().save(folder);
  AppDriver app(folder);
  app.press("4");
  app.press(KeyType::Enter);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press("+");
  }
  assert(projectsOnDisk(folder).front().boards == 1);
  app.press("R");
  assert(projectsOnDisk(folder).front().boards == 2);
}

void testOpeningAProjectKeepsWhatAnotherProgramChanged() {
  AppFolder folder("project-opened");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project project;
  project.save(folder);
  AppDriver app(folder);
  app.press("4");
  project.saved.boards = 7;
  project.save(folder);
  app.press(KeyType::Enter);
  const auto stored = projectsOnDisk(folder).front();
  assert(stored.boards == 7);
  assert(stored.lastOpened != 0);
}

void testImportingTheSameFileAgainKeepsTheOrders() {
  AppFolder folder("project-again");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const auto file = folder.root() / "psu.csv";
  ofstream(file, ios::binary) << kPartsList;
  Project project;
  project.order("10K", "RES-10K", 100);
  project.saved.sourcePath = file.u8string();
  project.save(folder);
  AppDriver app(folder);
  desktop().pick = file;
  app.press("4i");
  assert(projectsOnDisk(folder).size() == 1);
  assert(orderOnDisk(folder, "10K") == 100);
}

void testAnotherFileWithTheSameNameIsAnotherProject() {
  AppFolder folder("project-same-name");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project project;
  project.saved.sourcePath = (folder.root() / "old" / "psu.csv").u8string();
  project.save(folder);
  const auto file = folder.root() / "psu.csv";
  ofstream(file, ios::binary) << kPartsList;
  AppDriver app(folder);
  desktop().pick = file;
  app.press("4i");
  assert(projectsOnDisk(folder).size() == 2);
}

void testForgettingAProjectNeedsTwoPressesOnIt() {
  AppFolder folder("project-forget");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project first;
  first.save(folder);
  Project second;
  second.saved.id = second.saved.name = "amp";
  second.save(folder);
  AppDriver app(folder);
  app.press("4");
  app.press("d");
  app.press(KeyType::Down);
  app.press("d");  // The first press was for the other project.
  assert(projectsOnDisk(folder).size() == 2);
  app.press("d");
  assert(projectsOnDisk(folder).size() == 1);
}

void testAProjectKeepsItsOwnChoice() {
  AppFolder folder("project-choice");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project first;
  first.choose(folder, "10K", "RES-MINE");
  first.save(folder);
  Project second;
  second.saved.id = second.saved.name = "amp";
  second.choose(folder, "10K", "RES-OTHER");
  second.save(folder);
  AppDriver app(folder);
  app.press("4");
  app.press(KeyType::Enter);
  app.press(KeyType::Escape);
  app.press(KeyType::Down);
  app.press(KeyType::Enter);
  for (const auto& project : projectsOnDisk(folder)) {
    assert(bomEnrichmentPart(project.enrichment.at(lineKey("10K"))) == (project.id == "psu" ? "RES-MINE" : "RES-OTHER"));
  }
}

// Building

// 20 resistors and 20 capacitors in a drawer, both confirmed for the project: it needs 3 and 2.
void saveBuildableProject(const AppFolder& folder, int resistors = 20) {
  auto resistor = stockPart("res", "Resistor 10k", resistors, "RES-10K");
  auto capacitor = stockPart("cap", "Capacitor 100nF", 20, "CAP-100N");
  capacitor.category = "Capacitors";
  folder.save({resistor, capacitor});
  Project project;
  project.confirm(folder, "10K", "res");
  project.confirm(folder, "100nF", "cap");
  project.save(folder);
}

void testABuildTakesTheConfirmedAmounts() {
  AppFolder folder("build");
  saveBuildableProject(folder);
  AppDriver app(folder);
  walkToTheEndOfTheBuild(app);
  app.press(KeyType::Enter, 3);  // Enter was the key for the racks, so a repeat changes nothing.
  assert(folder.count("res") == 20);
  app.press("-");   // One less of the first part...
  app.press(KeyType::Down);
  app.press("++");  // ...and never more than planned of the second.
  app.press("y");
  const auto taken = make_pair(20 - *folder.count("res"), 20 - *folder.count("cap"));
  assert(taken == make_pair(2, 2) || taken == make_pair(3, 1));
  app.press(KeyType::CtrlZ);
  assert(folder.count("res") == 20);
  assert(folder.count("cap") == 20);
}

// The parts list writes one capacitor in two ways. Both amounts come out of the same slot.
void testASlotShowsWhatAllLinesTakeFromIt() {
  AppFolder folder("build-one-slot");
  auto capacitor = stockPart("cap", "CAP CER 100NF 50V X7R 0603", 20, "CAP-100N");
  capacitor.category = "Capacitors";
  folder.save({capacitor});
  Project project;
  project.saved.bomText =
      "\"Id\";\"Designator\";\"Footprint\";\"Quantity\";\"Designation\";\"Supplier and ref\";\n"
      "1;\"C1\";\"C_0603_1608Metric\";1;\"0.1uF\";;;\n"
      "2;\"C2, C3, C4, C5\";\"C_0603_1608Metric\";4;\"100nF\";;;\n";
  const auto store = folder.load();
  for (const auto& line : parseBomText(project.saved.bomText, "psu").lines) {
    project.saved.overrides[bomLineKey(line)] = encodeBomConfirmation({"cap", bomItemFingerprint(*store.findById("cap"))});
  }
  project.save(folder);
  AppDriver app(folder);
  app.press("4");
  app.press(KeyType::Enter);
  app.press("f");
  assert(app.shows("Take 5"));
  assert(app.shows("take 5 pieces from 1 slot"));
  app.press(KeyType::Enter);
  assert(app.shows("20 to 19"));
  assert(app.shows("19 to 15"));
}

void testABuildCanLeaveTheStockAlone() {
  AppFolder folder("build-keep");
  saveBuildableProject(folder);
  AppDriver app(folder);
  walkToTheEndOfTheBuild(app);
  app.press("n");
  assert(folder.count("res") == 20);
  assert(folder.count("cap") == 20);
  assert(projectsOnDisk(folder).front().lastBuilt != 0);
}

// Someone takes 19 resistors with the scanner while the app shows the racks.
void testABuildStopsWhenTheStockHasChanged() {
  AppFolder folder("build-changed");
  saveBuildableProject(folder);
  AppDriver app(folder);
  walkToTheEndOfTheBuild(app);
  folder.scan("res", -19);
  assert(app.waitUntil([&] { return folder.count("res") == 1; }));
  app.press("y");
  assert(folder.count("res") == 1);
  assert(folder.count("cap") == 20);
}

// Two of the three resistors are there. More arrive while the app shows the racks: the plan to take two
// is now short, and the board would count as built without its third.
void testABuildStopsWhenMorePartsHaveArrived() {
  AppFolder folder("build-arrived");
  saveBuildableProject(folder, 2);
  AppDriver app(folder);
  walkToTheEndOfTheBuild(app);
  folder.scan("res", 10);
  assert(app.waitUntil([&] { return folder.count("res") == 12; }));
  app.press("y");
  assert(folder.count("res") == 12);
  assert(folder.count("cap") == 20);
  assert(projectsOnDisk(folder).front().lastBuilt == 0);
}

// Choosing

// DigiKey's answer to a search for a 100 nF capacitor: these parts.
string capacitorsAtDigiKey(const vector<string>& numbers) {
  string products;
  for (const auto& number : numbers) {
    products += (products.empty() ? "" : ",") +
                string(R"j({"Description":{"ProductDescription":"CAP 0.1UF 0603"},"Manufacturer":{"Name":"Maker"},
      "ManufacturerProductNumber":")j") + number + R"j(","ProductStatus":{"Status":"Active"},"QuantityAvailable":500,
      "Parameters":[{"ParameterText":"Capacitance","ValueText":"0.1 uF"},
      {"ParameterText":"Package / Case","ValueText":"0603 (1608 Metric)"}],"ProductVariations":[
      {"DigiKeyProductNumber":")j" + number + R"j(-ND","PackageType":{"Name":"Cut Tape (CT)"},"MinimumOrderQuantity":1,
      "QuantityAvailableforPackageType":500,"StandardPricing":[{"BreakQuantity":1,"UnitPrice":0.09}],"MarketPlace":false}]})j";
  }
  return R"({"SearchLocaleUsed":{"Currency":"EUR"},"ExactMatches":[],"Products":[)" + products + "]}";
}

void setUpDigiKey() {
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.digiKeyClientId = "my-id";
  assert(saveAppSettings(appSettingsPath(), settings));
  keyring().secrets["digikey-client-secret"] = "my-secret";
}

constexpr const char* kDigiKeyToken = R"({"access_token":"token","expires_in":600})";

// DigiKey is slow. The user changes to TME, and only then the answer of DigiKey arrives: its part would
// be ordered from the wrong store.
void testALateAnswerOfTheLastStoreIsNotShown() {
  AppFolder folder("picker-late");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project().save(folder);
  setUpDigiKey();
  // The answer may be asked for after the test has ended, so it owns what it uses.
  const auto asked = make_shared<atomic<bool>>(false);
  const auto released = make_shared<atomic<bool>>(false);
  web().answer = [asked, released](const string& url, const string&) -> string {
    if (url.find("oauth2/token") != string::npos) return kDigiKeyToken;
    asked->store(true);
    waitFor([&] { return released->load(); });
    return capacitorsAtDigiKey({"LATE-PART"});
  };
  AppDriver app(folder);
  openStep(app, Step::Choose);
  assert(app.waitUntil([&] { return asked->load(); }));
  app.press("v");
  released->store(true);
  assert(app.waitUntil([&] { return app.shows("TME is not set up"); }));
  assert(!app.shows("LATE-PART"));
  app.press("vv");  // and back, by Mouser
  assert(app.waitUntil([&] { return app.shows("LATE-PART"); }));
}

void testAPartIsNotSearchedInAStoreThatIsOff() {
  AppFolder folder("picker-off");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project().save(folder);
  folder.setUpStores(false);
  AppDriver app(folder);
  openStep(app, Step::Choose);
  assert(app.shows("is off"));
  app.press("vv");
  for (int tick = 0; tick < 50; ++tick) app.tick();
  assert(webRequests() == 0);
}

// DigiKey has two capacitors for the line. The user moves down this often and takes the one there.
string chosenPart(const string& name, int down) {
  AppFolder folder(name);
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project().save(folder);
  setUpDigiKey();
  web().answer = [](const string& url, const string&) -> string {
    return url.find("oauth2/token") != string::npos ? kDigiKeyToken : capacitorsAtDigiKey({"CAP-A", "CAP-B"});
  };
  AppDriver app(folder);
  openStep(app, Step::Choose);
  assert(app.waitUntil([&] { return app.shows("CAP-A") && app.shows("CAP-B"); }));
  app.press(KeyType::Down, down);
  app.press(KeyType::Enter);
  return projectsOnDisk(folder).front().enrichment.at(lineKey("100nF"));
}

void testTheChosenPartIsTheOneUnderTheCursor() {
  assert(chosenPart("choose-first", 0) != chosenPart("choose-second", 1));
}

// The parts are on the page, and the user turns the store off before choosing one.
void testAPartFromAStoreThatWasTurnedOffIsNotSaved() {
  AppFolder folder("picker-turned-off");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project().save(folder);
  setUpDigiKey();
  web().answer = [](const string& url, const string&) -> string {
    return url.find("oauth2/token") != string::npos ? kDigiKeyToken : capacitorsAtDigiKey({"CAP-A", "CAP-B"});
  };
  AppDriver app(folder);
  openStep(app, Step::Choose);
  assert(app.waitUntil([&] { return app.shows("CAP-A") && app.shows("CAP-B"); }));
  app.press("6");
  app.press(KeyType::Right, 6);  // Vendors
  app.press(KeyType::Enter);
  app.press("s4");
  app.press(KeyType::Enter);
  assert(projectsOnDisk(folder).front().enrichment.count(lineKey("100nF")) == 0);
  vector<VendorOffer> offers;
  assert(!filesystem::exists(vendorOfferDatabasePath(folder.data())) ||
         readTextFile(vendorOfferDatabasePath(folder.data())).find("CAP-A") == string::npos);
}

// The part was chosen yesterday. Its price is gone with the app, and it can still be ordered.
void testAMouserPartCanBeOrderedTheNextDay() {
  AppFolder folder("mouser-next-day");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project project;
  project.choose(folder, "10K", "RES-10K");
  project.saved.enrichment[lineKey("100nF")] = encodeBomChoice("CAP-100N", true, kVendorProviderMouser);
  VendorOffer offer;
  offer.provider = kVendorProviderMouser;
  offer.sku = "80-CAP-100N";
  offer.productUrl = "https://www.mouser.com/ProductDetail/80-CAP-100N";
  offer.currency = "EUR";
  offer.breaks = {{1, 10000}};
  offer.stock = 1000;
  offer.minimumOrder = offer.multiple = 5;
  assert(saveVendorOffers(vendorOfferDatabasePath(folder.data()), offer.provider, "CAP-100N", {offer}));
  project.save(folder);
  AppDriver app(folder);
  openStep(app, Step::Order);
  assert(app.shows("See Mouser"));
  assert(app.shows("EUR + Mouser"));
  assert(!app.shows("Not buyable now"));
  // The shopping list still names the part, without a price.
  app.press(KeyType::Escape);
  desktop().pick = folder.root() / "list.csv";
  app.press("o");
  const auto list = readTextFile(folder.root() / "list.csv");
  assert(list.find(R"("Mouser","80-CAP-100N",5,,,,"https://www.mouser.com/ProductDetail/80-CAP-100N")") != string::npos);
  openStep(app, Step::Order);
  app.press("my");
  assert(orderOnDisk(folder, "100nF") == 5);
  assert(orderOnDisk(folder, "10K") == 3);
}

// The stock has two of the capacitors, bought at Mouser. For the rest the user has chosen another part there.
void testTheShoppingListNamesTheChosenMouserPart() {
  AppFolder folder("mouser-two-parts");
  auto stocked = stockPart("cap", "CAP CER 100NF 50V X7R 0603", 1, "OTHER-100N");
  stocked.vendorMetadata.provider = kVendorProviderMouser;
  stocked.vendorMetadata.providerProductNumber = "80-OTHER-100N";
  folder.save({stocked});
  Project project;
  project.confirm(folder, "100nF", "cap");
  project.saved.enrichment[lineKey("100nF")] = encodeBomChoice("CAP-100N", true, kVendorProviderMouser);
  for (const auto& [lookup, number] : {pair<string, string>{"80-OTHER-100N", "80-OTHER-100N"}, {"OTHER-100N", "80-OTHER-100N"},
                                       {"CAP-100N", "80-CAP-100N"}}) {
    VendorOffer offer;
    offer.provider = kVendorProviderMouser;
    offer.sku = number;
    offer.productUrl = "https://www.mouser.com/ProductDetail/" + number;
    offer.stock = 1000;
    assert(saveVendorOffers(vendorOfferDatabasePath(folder.data()), offer.provider, lookup, {offer}));
  }
  project.save(folder);
  AppDriver app(folder);
  openStep(app, Step::Order);
  app.press(KeyType::Escape);
  desktop().pick = folder.root() / "list.csv";
  app.press("o");
  const auto list = readTextFile(folder.root() / "list.csv");
  setTestNote(list);
  assert(list.find("80-CAP-100N") != string::npos);
  assert(list.find("80-OTHER-100N") == string::npos);
  setTestNote("");
}

const string kDiodeList =
    "\"Id\";\"Designator\";\"Footprint\";\"Quantity\";\"Designation\";\"Supplier and ref\";\n"
    "1;\"D1, D2\";\"D_SOD-123\";2;\"1N4148W\";;;\n"
    "2;\"R1\";\"R_0603_1608Metric\";1;\"10K\";;;\n"
    "3;\"U1\";\"SOIC-8\";1;\"LM358DR\";;;\n";

string diodeKey() { return bomLineKey(parseBomText(kDiodeList, "psu").lines.front()); }

// The diode waits for its order although the stock has a similar one, so it belongs to the parts that are not here.
void testAllLinesHasEachGroupOnce() {
  AppFolder folder("all-lines");
  auto one = stockPart("one", "RES 10K OHM", 5, "RES-ANY");
  one.category = "Resistors";
  auto diodes = stockPart("diode", "DIODE GEN PURP 100V 300MA SOD123", 1, "1N4148W-7-F");
  diodes.category = "Diodes";
  folder.save({diodes, one});
  Project project;
  project.saved.bomText = kDiodeList;
  project.saved.enrichment[bomOrderKey(diodeKey())] = encodeBomOrder({kVendorProviderDigiKey, "1N4148W", 10, 1700000000});
  project.save(folder);
  AppDriver app(folder);
  app.press("4");
  app.press(KeyType::Enter);
  app.press("t");
  const auto shown = app.screen();
  setTestNote(shown);
  const auto toConfirm = shown.find("To confirm");
  const auto diode = shown.find("1N4148W");
  assert(toConfirm != string::npos && diode != string::npos);
  assert(toConfirm < diode);
  setTestNote("");
}

// Another project uses a bought diode for this line. This one has a similar diode in the drawer, and it is offered first.
void testAChoiceFromAnotherProjectDoesNotHideTheDrawer() {
  AppFolder folder("choice-elsewhere");
  folder.save({stockPart("diode", "DIODE GEN PURP 100V 300MA SOD123", 5, "1N4148W-7-F")});
  Project first;
  Project second;
  first.saved.bomText = second.saved.bomText = kDiodeList;
  second.saved.id = second.saved.name = "older";
  first.saved.lastOpened = 1700009000;
  second.saved.enrichment[diodeKey()] = encodeBomChoice("1N4148W", true, kVendorProviderDigiKey);
  second.saved.enrichment[bomLineKey(parseBomText(kDiodeList, "psu").lines.back())] = encodeBomChoice("LM358DR", true, kVendorProviderDigiKey);
  assert(saveBomProjects(folder.database(), {first.saved, second.saved}, {first.saved.id, second.saved.id}));
  AppDriver app(folder);
  app.press("4");
  app.press(KeyType::Enter);
  for (const auto& project : projectsOnDisk(folder)) {
    if (project.id != "psu") continue;
    assert(project.enrichment.count(diodeKey()) == 0);
    assert(project.enrichment.size() == 1);  // The amplifier has nothing similar here, so the choice helps.
  }
}

// The line uses the resistors of another maker, as the user has said. The ordered ones go to the same part.
void testADeliveryGoesToThePartConfirmedForTheLine() {
  AppFolder folder("receive-confirmed");
  folder.save({stockPart("res", "Resistor 10k", 1, "OTHER-10K")});
  Project project;
  project.confirm(folder, "10K", "res");
  project.order("10K", "RES-10K", 100);
  project.save(folder);
  AppDriver app(folder);
  openStep(app, Step::Receive);
  app.press("a");
  assert(folder.count("res") == 101);
  assert(folder.load().items().size() == 1);
}

// Two deliveries are on their way: 100 resistors and 50 capacitors. The project needs 3 and 2.
void saveTwoOrders(const AppFolder& folder) {
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project project;
  project.order("10K", "RES-10K", 100);
  project.order("100nF", "CAP-100N", 50);
  project.save(folder);
}

// The user restores yesterday's inventory, from before the delivery. The parts are gone, so they are still to
// come. Undoing the restore receives them again.
void testARestoredSnapshotOpensTheOrderAgain() {
  AppFolder folder("restore-receive");
  saveTwoOrders(folder);
  AppDriver app(folder);
  openStep(app, Step::Receive);
  app.press("a");
  assert(folder.load().items().size() == 3);
  assert(!orderOnDisk(folder, "10K"));
  app.press("5");
  app.press(KeyType::Down);
  app.press("s");
  app.press(KeyType::Enter);
  assert(folder.load().items().size() == 1);
  assert(orderOnDisk(folder, "10K") == 100);
  assert(orderOnDisk(folder, "100nF") == 50);
  assert(app.shows("open again"));
  app.press("1");
  app.press(KeyType::CtrlZ);
  assert(folder.load().items().size() == 3);
  assert(!orderOnDisk(folder, "10K"));
  assert(!orderOnDisk(folder, "100nF"));
}

// Received, taken back, received again. A snapshot from the first delivery has the parts too, so nothing is on its way.
void testAnOrderStaysClosedWhileTheStockHasIt() {
  AppFolder folder("restore-received-twice");
  saveTwoOrders(folder);
  AppDriver app(folder);
  openStep(app, Step::Receive);
  app.press("a");
  app.press("1");
  app.press(KeyType::CtrlZ);
  assert(orderOnDisk(folder, "10K") == 100);
  openStep(app, Step::Receive);
  app.press("a");
  assert(folder.load().items().size() == 3);
  app.press("5");
  app.press(KeyType::Down, 2);  // the first delivery
  app.press("s");
  app.press(KeyType::Enter);
  assert(app.shows("Snapshot restored"));
  assert(folder.load().items().size() == 3);
  assert(!orderOnDisk(folder, "10K"));
  assert(!orderOnDisk(folder, "100nF"));
  app.press("1");
  app.press(KeyType::CtrlZ);
  assert(folder.load().items().size() == 3);
  assert(!orderOnDisk(folder, "10K"));
}

// The undo of a delivery cannot be saved, and the user goes on with something else. Saved together, the history would
// say that the parts are still there, and the order could be received twice.
void testAnUndoOfADeliveryIsSavedOrNotDone() {
  AppFolder folder("undo-receive-full");
  saveTwoOrders(folder);
  AppDriver app(folder);
  openStep(app, Step::Receive);
  app.press("a");
  app.press("1");
  {
    const FailingStatement refused("INTO inventatory_inventory_commits");
    app.press(KeyType::CtrlZ);
    assert(refused.happened());
  }
  assert(app.shows("Nothing was changed"));
  app.press("+");
  assert(folder.load().items().size() == 3);
  assert(!orderOnDisk(folder, "10K"));
  app.press(KeyType::CtrlZ);
  assert(folder.load().items().size() == 3);
  app.press(KeyType::CtrlZ);
  assert(folder.load().items().size() == 1);
  assert(orderOnDisk(folder, "10K") == 100);
}

void testReceivingTakesTheOrderUnderTheCursor() {
  AppFolder folder("receive-second");
  saveTwoOrders(folder);
  AppDriver app(folder);
  openStep(app, Step::Receive);
  app.press(KeyType::Down);
  app.press(KeyType::Enter);
  app.press(KeyType::Enter);
  const auto store = folder.load();
  assert(store.items().size() == 2);
  const auto& arrived = store.items()[store.items().front().id == "led" ? 1 : 0];
  assert(arrived.quantity == 100);  // all that were ordered, not the 3 that are needed
  assert(orderOnDisk(folder, "100nF") == 50);
  assert(!orderOnDisk(folder, "10K").has_value());
}

void testImportingTheSameFileAgainKeepsTheBoardsAndTheConfirmedParts() {
  AppFolder folder("project-again-boards");
  auto resistor = stockPart("res", "Resistor 10k", 100, "OTHER-10K");
  folder.save({resistor});
  const auto file = folder.root() / "psu.csv";
  ofstream(file, ios::binary) << kPartsList;
  Project project;
  project.confirm(folder, "10K", "res");
  project.saved.boards = 10;
  project.saved.sourcePath = file.u8string();
  project.save(folder);
  AppDriver app(folder);
  desktop().pick = file;
  app.press("4i");
  const auto after = projectsOnDisk(folder).front();
  assert(after.boards == 10);
  assert(after.overrides == project.saved.overrides);
}

// There are no capacitors, so the board is not finished. The resistors on it are gone all the same.
void testABuildThatLacksPartsIsNotMarkedAsBuilt() {
  AppFolder folder("build-partial");
  folder.save({stockPart("res", "Resistor 10k", 20, "RES-10K")});
  Project project;
  project.confirm(folder, "10K", "res");
  project.save(folder);
  AppDriver app(folder);
  walkToTheEndOfTheBuild(app);
  app.press("y");
  assert(folder.count("res") == 17);
  assert(projectsOnDisk(folder).front().lastBuilt == 0);
}

// Two resistors in stock could be the one for the line. The user moves down this often and uses the part there.
string confirmedPart(const string& name, int down) {
  AppFolder folder(name);
  vector<InventoryItem> resistors = {stockPart("first", "Resistor 10k 0603", 20, "MAKER-A"),
                                     stockPart("second", "Resistor 10k 0603", 20, "MAKER-B")};
  for (auto& item : resistors) {
    item.category = "Resistors";
    item.parameters = {{"Resistance", "10 kOhms"}, {"Package", "0603"}};
  }
  folder.save(resistors);
  Project().save(folder);
  AppDriver app(folder);
  openStep(app, Step::Confirm);
  app.press(KeyType::Down, down);
  app.press(KeyType::Enter);
  return decodeBomConfirmation(projectsOnDisk(folder).front().overrides.at(lineKey("10K")))->itemId;
}

void testTheConfirmedPartIsTheOneUnderTheCursor() {
  assert(confirmedPart("confirm-first", 0) != confirmedPart("confirm-second", 1));
}

void testRetryDoesNotSaySavedWhileTheDiskIsFull() {
  AppFolder folder("retry-full-disk");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project().save(folder);
  AppDriver app(folder);
  app.press("4");
  app.press(KeyType::Enter);
  const DiskFaults faults(DiskFaults::Kind::DiskFull);
  app.press("+R");
  assert(!app.shows("changes are saved"));
}

}  // namespace

void inventatory_test::registerAppOrderTests(TestList& tests) {
  tests.add("app", "CartFileHoldsWhatTheStoreWillSell", testCartFileHoldsWhatTheStoreWillSell);
  tests.add("app", "MarkingAnOrderKeepsTheOrderedQuantity", testMarkingAnOrderKeepsTheOrderedQuantity);
  tests.add("app", "APartThatCannotBeBoughtIsNotMarkedAsOrdered", testAPartThatCannotBeBoughtIsNotMarkedAsOrdered);
  tests.add("app", "ReceivingAnOrderAddsThePiecesAndClosesIt", testReceivingAnOrderAddsThePiecesAndClosesIt);
  tests.add("app", "ReceivingFindsThePartByItsNumber", testReceivingFindsThePartByItsNumber);
  tests.add("app", "ADeliveryWithoutAStoreNumberIsANewPart", testADeliveryWithoutAStoreNumberIsANewPart);
  tests.add("app", "ReceivingZeroKeepsTheOrderOpen", testReceivingZeroKeepsTheOrderOpen);
  tests.add("app", "AnUnsavedDeliveryLeavesTheOrderOpen", testAnUnsavedDeliveryLeavesTheOrderOpen);
  tests.add("app", "UndoingADeliveryOpensTheOrderAgain", testUndoingADeliveryOpensTheOrderAgain);
  tests.add("app", "ReversingADeliveryFollowsTheOrder", testReversingADeliveryFollowsTheOrder);
  tests.add("app", "AFailedProjectSaveIsTriedAgain", testAFailedProjectSaveIsTriedAgain);
  tests.add("app", "OpeningAProjectKeepsWhatAnotherProgramChanged", testOpeningAProjectKeepsWhatAnotherProgramChanged);
  tests.add("app", "ImportingTheSameFileAgainKeepsTheOrders", testImportingTheSameFileAgainKeepsTheOrders);
  tests.add("app", "AnotherFileWithTheSameNameIsAnotherProject", testAnotherFileWithTheSameNameIsAnotherProject);
  tests.add("app", "ForgettingAProjectNeedsTwoPressesOnIt", testForgettingAProjectNeedsTwoPressesOnIt);
  tests.add("app", "AProjectKeepsItsOwnChoice", testAProjectKeepsItsOwnChoice);
  tests.add("app", "ABuildTakesTheConfirmedAmounts", testABuildTakesTheConfirmedAmounts);
  tests.add("app", "ABuildCanLeaveTheStockAlone", testABuildCanLeaveTheStockAlone);
  tests.add("app", "ABuildStopsWhenTheStockHasChanged", testABuildStopsWhenTheStockHasChanged);
  tests.add("app", "ABuildStopsWhenMorePartsHaveArrived", testABuildStopsWhenMorePartsHaveArrived);
  tests.add("app", "ALateAnswerOfTheLastStoreIsNotShown", testALateAnswerOfTheLastStoreIsNotShown);
  tests.add("app", "ADeliveryGoesToThePartConfirmedForTheLine", testADeliveryGoesToThePartConfirmedForTheLine);
  tests.add("app", "ReceivingTakesTheOrderUnderTheCursor", testReceivingTakesTheOrderUnderTheCursor);
  tests.add("app", "ImportingTheSameFileAgainKeepsTheBoardsAndTheConfirmedParts", testImportingTheSameFileAgainKeepsTheBoardsAndTheConfirmedParts);
  tests.add("app", "ABuildThatLacksPartsIsNotMarkedAsBuilt", testABuildThatLacksPartsIsNotMarkedAsBuilt);
  tests.add("app", "TheConfirmedPartIsTheOneUnderTheCursor", testTheConfirmedPartIsTheOneUnderTheCursor);
  tests.add("app", "APartIsNotSearchedInAStoreThatIsOff", testAPartIsNotSearchedInAStoreThatIsOff);
  tests.add("app", "TheChosenPartIsTheOneUnderTheCursor", testTheChosenPartIsTheOneUnderTheCursor);
  tests.add("app", "AMouserPartCanBeOrderedTheNextDay", testAMouserPartCanBeOrderedTheNextDay);
  tests.add("app", "ARestoredSnapshotOpensTheOrderAgain", testARestoredSnapshotOpensTheOrderAgain);
  tests.add("app", "ASlotShowsWhatAllLinesTakeFromIt", testASlotShowsWhatAllLinesTakeFromIt);
  tests.add("app", "RetryDoesNotSaySavedWhileTheDiskIsFull", testRetryDoesNotSaySavedWhileTheDiskIsFull);
  tests.add("app", "AnOrderStaysClosedWhileTheStockHasIt", testAnOrderStaysClosedWhileTheStockHasIt);
  tests.add("app", "AnUndoOfADeliveryIsSavedOrNotDone", testAnUndoOfADeliveryIsSavedOrNotDone);
  tests.add("app", "APartFromAStoreThatWasTurnedOffIsNotSaved", testAPartFromAStoreThatWasTurnedOffIsNotSaved);
  tests.add("app", "TheShoppingListNamesTheChosenMouserPart", testTheShoppingListNamesTheChosenMouserPart);
  tests.add("app", "AllLinesHasEachGroupOnce", testAllLinesHasEachGroupOnce);
  tests.add("app", "AChoiceFromAnotherProjectDoesNotHideTheDrawer", testAChoiceFromAnotherProjectDoesNotHideTheDrawer);
}
