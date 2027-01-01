// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Saved projects, the picking plan, builds and the list of missing parts.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/BomFixtures.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include "core/bom/BomMatch.h"
#include "core/bom/BomPickPlan.h"
#include "core/bom/BomProjectProgress.h"
#include "core/bom/BomProjectStore.h"
#include "core/inventory/Inventory.h"
#include "core/inventory/VendorProvider.h"
#include "core/storage/InventorySqlite.h"
#include "import/bom/BomImport.h"
#include "import/kicad/KicadBom.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// Rack 1 is another place than the box: whoever goes there takes the wrong part.
// One line, delivered twice. It can wait for one order only, and an order that the stock still holds is not open.
void testTakingDeliveriesBackOpensTheRightOrders() {
  const string line = "line";
  const auto first = encodeBomOrder({kVendorProviderDigiKey, "RES-10K", 100, 1700000000});
  const auto second = encodeBomOrder({kVendorProviderDigiKey, "RES-10K", 50, 1700005000});
  BomProject project;
  const auto receive = [&](const string& order, const string& commitBefore) {
    project.enrichment[bomOrderKey(line)] = order;
    closeBomOrder(project, line, {}, commitBefore);
  };
  receive(first, "c1");
  receive(second, "c2");
  auto reopened = reopenBomOrders(project, "c1", {});
  assert(reopened.opened == 1);
  assert(project.enrichment.at(bomOrderKey(line)) == first);
  reopened = reopenBomOrders(project, "c2", {});
  assert(reopened.opened == 0);
  assert(reopened.noRoom == 1);

  // The first order was received again on top of c5, and that delivery goes. The one on top of c1 counts.
  receive(first, "c5");
  reopened = reopenBomOrders(project, "c5", {"c1"});
  assert(reopened.opened == 0);
  assert(reopened.noRoom == 0);
  assert(project.enrichment.count(bomOrderKey(line)) == 0);
  assert(reopenBomOrders(project, "c5", {"c2", "c4"}).opened == 1);
}

// The stock has 1N4148W-7-F, and the user has ordered the 1N4148W of the parts list. The hint does not hide the order.
void testASimilarNumberDoesNotHideAnOrder() {
  InventoryItem diode;
  diode.id = "diode";
  diode.partName = "DIODE GEN PURP 100V 300MA SOD123";
  diode.sku = "1N4148W-7-F";
  diode.quantity = 1;
  const auto analysis = analyzeBom(bomTestFile({bomTestLine("1N4148W", "D_SOD-123", 2)}), {diode}, 1, {});
  const auto& match = analysis.matches.front();
  assert(match.check == BomCheckReason::SimilarNumber);
  map<string, string> enrichment;
  assert(bomLineState(match, "line", enrichment) == BomLineState::ToConfirm);
  enrichment["line"] = encodeBomChoice("1N4148W", true, kVendorProviderDigiKey);
  assert(bomLineState(match, "line", enrichment) == BomLineState::Chosen);
  enrichment[bomOrderKey("line")] = encodeBomOrder({kVendorProviderDigiKey, "1N4148W", 10, 1700000000});
  assert(bomLineState(match, "line", enrichment) == BomLineState::Ordered);
  // An order has to be received, whatever turned up in the stock since. A choice can wait for the question.
  auto open = match;
  open.check = BomCheckReason::Ambiguous;
  assert(bomLineState(open, "line", enrichment) == BomLineState::Ordered);
  enrichment.erase(bomOrderKey("line"));
  assert(bomLineState(open, "line", enrichment) == BomLineState::ToConfirm);
}

void testAPlaceNamesItsContainer() {
  vector<InventatoryRack> racks(3);
  racks[0].id = "r12";
  racks[0].code = "R12";
  racks[1].id = "green";
  racks[1].code = "Green box";
  racks[2].id = "smd";
  racks[2].code = "SMD-small";
  InventoryItem item;
  item.rackSlot = "A2";
  item.rackId = "r12";
  assert(bomItemPlace(item, racks) == "Rack 12  A2");
  item.rackId = "green";
  assert(bomItemPlace(item, racks) == "Green box  A2");
  item.rackId = "smd";
  assert(bomItemPlace(item, racks) == "SMD-small  A2");
  item.rackId = "gone";
  item.location = "Drawer 4";
  assert(bomItemPlace(item, racks) == "Drawer 4");
}

void testBomPickCommitsAndProblems() {
  InventoryStore store;
  InventoryItem dk;
  dk.id = "res-dk";
  dk.partName = "RES 10K 1% 0402";
  dk.digikeyPartNumber = "311-10.0KLRCT-ND";
  dk.quantity = 20;
  dk.parameters = {{"Resistance", "10 kOhms"}, {"Package / Case", "0402 (1005 Metric)"}};
  store.items().push_back(dk);

  // Two lines draw on one item. Both are identified by the same DigiKey number, so both confirm.
  const auto bom = bomTestFile({bomTestLine("10k", "R0402", 5, "DigiKey", "311-10.0KLRCT-ND"),
                                bomTestLine("10k", "R0402", 7, "DigiKey", "311-10.0KLRCT-ND")});
  const auto analysis = analyzeBom(bom, store.items(), 1, {});
  const auto plan = planBomPicks(analysis, store);
  const auto commits = bomPickCommits(plan, analysis, store);
  assert(commits.size() == 2);
  assert(commits[0].quantity == 5);
  assert(commits[1].quantity == 7);
  assert(sameBomPickCommits(commits, commits));
  assert(bomPickProblems(commits, {5, 7}, store).empty());

  // Stock below the walkthrough's take is reported with its units. Nothing is clamped.
  store.items()[0].quantity = 10;
  const auto shortage = bomPickProblems(commits, {5, 7}, store);
  assert(shortage.size() == 1);
  assert(shortage.front().find("has only 10 left, and you took 12") != string::npos);

  // An item edited after the walkthrough began is reported as changed.
  store.items()[0].quantity = 20;
  store.items()[0].partName = "RES 10K 0.1% 0402";
  const auto changed = bomPickProblems(commits, {5, 7}, store);
  assert(!changed.empty());
  assert(changed.front().find("has changed since you started") != string::npos);

  // An item that has gone is reported. A pick the user took zero from is not a problem.
  store.items().clear();
  const auto gone = bomPickProblems(commits, {5, 7}, store);
  assert(!gone.empty());
  assert(gone.front().find("isn't in your stock any more") != string::npos);
  assert(bomPickProblems(commits, {0, 0}, store).empty());

  // The commit list differs when the plan does, so a deduction against a changed plan is refused.
  auto other = commits;
  other[1].quantity = 6;
  assert(!sameBomPickCommits(commits, other));
}

void testBomUnconfirmedLinesAreNeverPicked() {
  InventoryStore store;
  InventoryItem loose;
  loose.id = "res-1pct";
  loose.partName = "RES 10K 1% 0402";
  loose.quantity = 40;
  loose.parameters = {{"Resistance", "10 kOhms"}, {"Package / Case", "0402 (1005 Metric)"}};
  InventoryItem tight = loose;
  tight.id = "res-01pct";
  tight.partName = "RES 10K 0.1% 0402";
  store.items() = {loose, tight};

  const auto analysis = analyzeBom(bomTestFile({bomTestLine("10k", "R0402", 3)}), store.items(), 1, {});
  const auto plan = planBomPicks(analysis, store);
  assert(plan.empty());  // nothing is picked from a match the user has not confirmed
  assert(plan.pickLines == 0);
  assert(plan.pieces == 0);
  assert(plan.unconfirmedMatches == vector<size_t>{0});
  assert(!bomBuildReady(analysis));
  assert(analysis.confirmCount == 1);
  assert(analysis.shortCount == 0);
}

void testProjectStorePersistence() {
  const auto path = testTempRoot() / "inventatory-bom-projects-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  BomProject project;
  project.id = "bom-roundtrip";
  project.name = "Astro Arrow PCB R1 2.1";
  project.sourcePath = "C:/tmp/Astro_Arrow_PCB_R1_2.1.csv";
  project.boards = 3;
  project.createdAt = 1710000000;
  project.lastOpened = 1710000100;
  project.lastBuilt = 1710000200;
  project.bomText = kicadBom;  // multi-line, quoted, semicolon delimited
  project.overrides = {{"100nf|c06031608metric", "cap-100nf-0603"}, {"a=b;c", "weird|id"}};
  project.enrichment = {{"100uf|cpradiald50mmp250mm", "493-13399-ND"}};

  assert(InventoryStore().save(path));
  assert(saveBomProjects(path, {project}, {project.id}));
  vector<BomProject> loaded;
  assert(loadBomProjects(path, loaded));
  assert(loaded.size() == 1);
  assert(loaded.front().id == project.id);
  assert(loaded.front().name == project.name);
  assert(loaded.front().boards == 3);
  assert(loaded.front().lastBuilt == 1710000200);
  assert(loaded.front().bomText == kicadBom);
  assert(loaded.front().overrides == project.overrides);
  assert(loaded.front().enrichment == project.enrichment);

  {
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    assert(execSql(connection, "UPDATE inventatory_bom_projects SET overrides='v1:malformed'"));
  }
  loaded.clear();
  assert(!loadBomProjects(path, loaded));

  // A changed project that is no longer in the list is deleted, even when its row cannot be read.
  assert(saveBomProjects(path, {}, {project.id}));
  vector<BomProject> empty;
  assert(loadBomProjects(path, empty));
  assert(empty.empty());

  filesystem::remove(path, cleanupError);
}

void testProjectSaveKeepsOtherRows() {
  const auto path = testTempRoot() / "inventatory-bom-projects-two-writers.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  const auto named = [](const string& id, int boards, time_t opened) {
    BomProject project;
    project.id = id;
    project.name = id;
    project.boards = boards;
    project.createdAt = 1710000000;
    project.lastOpened = opened;
    project.bomText = kicadBom;
    return project;
  };
  vector<BomProject> open = {named("mine", 1, 1710000300), named("forgotten", 1, 1710000200)};
  // The data folder was moved away: a new database would hold one project and nothing else.
  assert(!saveBomProjects(path, open, {"mine"}));
  assert(!filesystem::exists(path));

  assert(InventoryStore().save(path));
  assert(saveBomProjects(path, open, {"mine", "forgotten"}));

  // Another program adds a project and changes one that is not being edited here.
  assert(saveBomProjects(path, {named("added", 5, 1710000100), named("forgotten", 9, 1710000200)},
                         {"added", "forgotten"}));

  open[0].boards = 4;
  assert(saveBomProjects(path, open, {"mine"}));
  vector<BomProject> loaded;
  assert(loadBomProjects(path, loaded));
  assert(loaded.size() == 3U);
  assert(loaded[0].id == "mine");
  assert(loaded[0].boards == 4);
  assert(loaded[1].id == "forgotten");
  assert(loaded[1].boards == 9);
  assert(loaded[2].id == "added");
  assert(loaded[2].boards == 5);

  open.pop_back();
  assert(saveBomProjects(path, open, {"forgotten"}));
  assert(loadBomProjects(path, loaded));
  assert(loaded.size() == 2U);
  assert(loaded[0].id == "mine");
  assert(loaded[1].id == "added");

  filesystem::remove(path, cleanupError);
}

void testShortageExport() {
  // The shortage export keeps markers out, cells formula-safe, and in-stock lines out.
  KicadBomFile shortageBom;
  shortageBom.ok = true;
  const auto addShortageLine = [&](const string& designation, const string& footprint, const string& designator,
                                   int quantity) {
    BomLine line;
    line.designation = designation;
    line.footprint = footprint;
    line.designators = {designator};
    line.quantityPerBoard = quantity;
    shortageBom.lines.push_back(line);
  };
  addShortageLine("100uF", "CP_Radial_D5.0mm_P2.50mm", "C1", 2);
  addShortageLine("10k", "R_0603_1608Metric", "R1", 1);
  addShortageLine("=SUM(1)", "", "U1", 3);
  addShortageLine("1k", "R_0603_1608Metric", "R2", 1);
  InventoryItem stocked;
  stocked.id = "stocked-1k";
  stocked.partName = "RES 1K OHM 0603";
  stocked.category = "Resistors";
  stocked.quantity = 10;
  stocked.parameters = {{"Resistance", "1 kOhms"}, {"Package / Case", "0603 (1608 Metric)"}};
  const auto shortageAnalysis = analyzeBom(shortageBom, {stocked}, 1, {});
  map<string, string> shortageEnrichment;
  shortageEnrichment[bomLineKey(shortageBom.lines[0])] = "493-13399-ND";
  shortageEnrichment[bomLineKey(shortageBom.lines[1])] = "-";
  shortageEnrichment[bomLineKey(shortageBom.lines[2])] = kBomEnrichmentNoMatch;
  const auto shortageCsv = buildBomShortageCsv(shortageAnalysis, shortageEnrichment);
  assert(shortageCsv.rows == 3);
  // A suggestion stored before verification existed is exported as "check before ordering".
  assert(shortageCsv.text ==
         "Designation,Footprint,Package,Designators,Needed,On hand,Suggested part,Supplier,Suggestion check\r\n"
         "\"100uF\",\"CP_Radial_D5.0mm_P2.50mm\",\"Radial 5.0mm\",\"C1\",2,0,\"493-13399-ND\",\"DigiKey\","
         "\"check before ordering\"\r\n"
         "\"10k\",\"R_0603_1608Metric\",\"0603\",\"R1\",1,0,\"\",\"\",\"\"\r\n"
         "\"\t=SUM(1)\",\"\",\"\",\"U1\",3,0,\"\",\"\",\"\"\r\n");
  assert(shortageCsv.text.find("\"-\"") == string::npos);

  // A verified suggestion is exported as verified, and the prefix never reaches the part number.
  map<string, string> verifiedEnrichment;
  verifiedEnrichment[bomLineKey(shortageBom.lines[0])] =
      "verified\x1e"
      "493-13399-ND";
  const auto verifiedCsv = buildBomShortageCsv(shortageAnalysis, verifiedEnrichment);
  assert(verifiedCsv.text.find("\"493-13399-ND\",\"DigiKey\",\"verified\"") != string::npos);
  assert(verifiedCsv.text.find(kBomEnrichmentVerified) == string::npos);
  assert(bomEnrichmentPart(verifiedEnrichment[bomLineKey(shortageBom.lines[0])]) == "493-13399-ND");
  assert(bomEnrichmentFlags(verifiedEnrichment[bomLineKey(shortageBom.lines[0])]).verified);
  assert(!bomEnrichmentFlags("493-13399-ND").verified);  // stored before verification existed
  assert(bomEnrichmentSupplier("493-13399-ND") == "DigiKey");

  // A TME suggestion has its own marker: the part reads back without it, and the supplier is TME.
  const string tmeEntry =
      "verified\x1etme\x1e"
      "0ZCM0010FF2G";
  assert(bomEnrichmentPart(tmeEntry) == "0ZCM0010FF2G");
  assert(bomEnrichmentSupplier(tmeEntry) == "TME");
  assert(bomEnrichmentFlags(tmeEntry).verified);
  assert(bomEnrichmentPart("tme\x1e"
                           "0ZCM0010FF2G") == "0ZCM0010FF2G");
  assert(bomEnrichmentSupplier(kBomEnrichmentNoMatch).empty());
  map<string, string> tmeEnrichment;
  tmeEnrichment[bomLineKey(shortageBom.lines[0])] = tmeEntry;
  assert(buildBomShortageCsv(shortageAnalysis, tmeEnrichment).text.find("\"0ZCM0010FF2G\",\"TME\",\"verified\"") !=
         string::npos);

  // A line awaiting confirmation is listed with nothing on hand; its stock is not yet accepted.
  InventoryItem candidate;
  candidate.id = "res-1pct";
  candidate.partName = "RES 10K 1% 0402";
  candidate.quantity = 40;
  candidate.parameters = {{"Resistance", "10 kOhms"}, {"Package / Case", "0402 (1005 Metric)"}};
  InventoryItem candidateTight = candidate;
  candidateTight.id = "res-01pct";
  candidateTight.partName = "RES 10K 0.1% 0402";
  const auto waitingAnalysis = analyzeBom(bomTestFile({bomTestLine("10k", "R0402", 3)}), {candidate, candidateTight}, 1,
                                          {});
  const auto waitingCsv = buildBomShortageCsv(waitingAnalysis, {});
  assert(waitingCsv.rows == 1);
  assert(waitingCsv.text.find(",3,0,") != string::npos);
}

void testBomProjectProgress() {
  // Each line has one state, and the project page counts where the stocked parts are.
  InventoryStore store;
  store.racks().push_back({"rack-1", "R1", "Resistors", 5, 5, 0});
  const auto item = [](const string& id, const string& name, const string& value, const string& package) {
    InventoryItem part;
    part.id = id;
    part.partName = name;
    part.category = value.back() == 'F' ? "Capacitors" : "Resistors";
    part.quantity = 100;
    part.parameters = {{value.back() == 'F' ? "Capacitance" : "Resistance", value}, {"Package", package}};
    part.rackAssignment = RackAssignmentMode::Manual;
    return part;
  };
  auto racked = item("p-10k", "10k resistor 0603", "10k", "0603");
  racked.rackId = "rack-1";
  racked.rackSlot = "A1";
  auto drawer = item("p-100n", "100nF capacitor 0603", "100nF", "0603");
  drawer.location = "Drawer 4";
  const auto loose = item("p-1k", "1k resistor 0603", "1k", "0603");
  const auto first = item("p-4k7-a", "4.7k resistor 0603 1%", "4.7k", "0603");
  const auto second = item("p-4k7-b", "4.7k resistor 0603 5%", "4.7k", "0603");
  InventoryItem header;
  header.id = "p-header";
  header.partName = "Received part";
  header.quantity = 10;
  header.location = "Drawer 4";
  store.items() = {racked, drawer, loose, first, second, header};

  const auto line = [](const string& value, const string& footprint) {
    BomLine bomLine;
    bomLine.designators = {"X1"};
    bomLine.designation = value;
    bomLine.footprint = footprint;
    bomLine.quantityPerBoard = 1;
    return bomLine;
  };
  KicadBomFile bom;
  bom.ok = true;
  bom.lines = {line("10k", "R_0603_1608Metric"),  line("100nF", "C_0603_1608Metric"),
               line("1k", "R_0603_1608Metric"),   line("4.7k", "R_0603_1608Metric"),
               line("22uF", "C_0805_2012Metric"), line("2-pin header", "PinHeader_1x02")};
  map<string, string> confirmations;
  map<string, string> enrichment;
  auto analysis = analyzeBom(bom, store.items(), 1, confirmations);
  auto progress = bomProjectProgress(analysis, enrichment, store);
  assert(progress.lines == 6);
  assert(progress.inStock == 3);
  assert(progress.inRacks == 1);
  assert(progress.otherPlaces == 1);
  assert(progress.noLocation == 1);
  assert(progress.places == vector<string>{"Drawer 4"});
  assert(progress.noLocationParts == vector<string>{"1k 0603"});
  assert(progress.toConfirm == 1);
  assert(progress.toChoose == 2);
  assert(progress.chosen == 0);
  assert(progress.ordered == 0);

  // A chosen part, then an order for it.
  const auto capacitorKey = bomLineKey(bom.lines[4]);
  enrichment[capacitorKey] = encodeBomChoice("CL21A226MAQNNNE", false, kVendorProviderTme);
  progress = bomProjectProgress(analysis, enrichment, store);
  assert(progress.toChoose == 1);
  assert(progress.chosen == 1);
  const BomOrder order{kVendorProviderTme, "CL21A226MAQNNNE", 10, 1700000000};
  assert(decodeBomOrder(encodeBomOrder(order))->quantity == 10);
  assert(!decodeBomOrder("tme\x1fpart\x1fx\x1f"
                         "1")
              .has_value());
  enrichment[bomOrderKey(capacitorKey)] = encodeBomOrder(order);
  progress = bomProjectProgress(analysis, enrichment, store);
  assert(progress.chosen == 0);
  assert(progress.ordered == 1);

  // "None of these" sends the line to buying. A part confirmed for a line counts though the matcher would not list it.
  confirmations[bomLineKey(bom.lines[3])] = kBomNotInStock;
  confirmations[bomLineKey(bom.lines[5])] = encodeBomConfirmation({"p-header", bomItemFingerprint(header)});
  analysis = analyzeBom(bom, store.items(), 1, confirmations);
  progress = bomProjectProgress(analysis, enrichment, store);
  assert(progress.toConfirm == 0);
  assert(progress.inStock == 4);
  assert(progress.otherPlaces == 2);
  assert(progress.toChoose == 1);
  assert(bomQuantityToBuy(analysis.matches[3]) == 1);
  header.partName = "Renamed part";
  store.items().back() = header;
  analysis = analyzeBom(bom, store.items(), 1, confirmations);
  assert(bomProjectProgress(analysis, enrichment, store).inStock == 3);
}

void testBomEnrichmentFlags() {
  // A part the user picked: stored with its store, and with whether the vendor's record fits the line.
  const auto tme = encodeBomChoice("0ZCM0010FF2G", false, kVendorProviderTme);
  assert(tme ==
         "chosen\x1etme\x1e"
         "0ZCM0010FF2G");
  assert(bomEnrichmentProvider(tme) == kVendorProviderTme);
  assert(bomEnrichmentChosen(tme));
  assert(bomSuggestionCheckText(tme) == "chosen by you");
  const auto fitting = encodeBomChoice(" SYN-0001-ND ", true, kVendorProviderDigiKey);
  assert(fitting ==
         "verified\x1e"
         "chosen\x1eSYN-0001-ND");
  assert(bomEnrichmentPart(fitting) == "SYN-0001-ND");
  assert(bomEnrichmentFlags(fitting).verified);
  assert(bomEnrichmentProvider(fitting) == kVendorProviderDigiKey);

  // What the automatic lookup of older versions left behind still reads.
  const string variant =
      "verified\x1e"
      "check\x1enote\x1fvariants: N4, N8\x1e"
      "ESP32-S3-WROOM-1-N4";
  assert(bomEnrichmentPart(variant) == "ESP32-S3-WROOM-1-N4");
  const auto read = bomEnrichmentFlags(variant);
  assert(read.verified);
  assert(read.check);
  assert(!read.chosen);
  assert(read.note == "variants: N4, N8");
  assert(bomSuggestionCheckText(variant) == "check: variants: N4, N8");
  // No part: the note says why, and a line many parts fit waits for the user's pick.
  const string missing = "note\x1fnot sold as 16-HTSSOP at DigiKey\x1e(no match)";
  assert(bomEnrichmentPart(missing).empty());
  assert(bomEnrichmentProvider(missing).empty());
  assert(bomSuggestionCheckText(missing) == "not sold as 16-HTSSOP at DigiKey");
  assert(bomEnrichmentPart("(pick a part)").empty());
  assert(bomSuggestionCheckText("(pick a part)") == "pick a part");
  // Values written before the flags read as they did.
  assert(bomSuggestionCheckText("verified\x1eSYN-1") == "verified");
  assert(!bomEnrichmentFlags("verified\x1eSYN-1").check);
  assert(bomSuggestionCheckText("SYN-1") == "check before ordering");
  // A pick in one project is offered to the others with the same line.
  vector<BomProject> projects(2);
  projects[0].id = "a";
  projects[1].id = "b";
  projects[0].enrichment["led|led0603"] = tme;
  projects[1].enrichment["led|led0603"] = "SYN-2";
  assert(bomChosenElsewhere(projects, "b", "led|led0603") == tme);
  assert(bomChosenElsewhere(projects, "a", "led|led0603").empty());
  assert(bomChosenElsewhere(projects, "b", "other").empty());
}

// How a part to buy is stored, for every supplier.
void testStoredPartFormats() {
  // Existing databases hold these forms: DigiKey parts are bare, TME and Mouser parts carry their
  // supplier's marker after the flags.
  const string mouserEntry =
      "mouser\x1e"
      "999-SYN-OPA-0001";
  const string verifiedMouserEntry =
      "verified\x1emouser\x1e"
      "999-SYN-OPA-0001";
  assert(encodeBomChoice("999-SYN-OPA-0001", true, kVendorProviderMouser) ==
         "verified\x1e"
         "chosen\x1emouser\x1e"
         "999-SYN-OPA-0001");
  // The Mouser marker is not the start of any other marker, and none of them is the start of it.
  for (const char* other : {kBomEnrichmentTme, kBomEnrichmentVerified, kBomEnrichmentNoMatch}) {
    assert(string(other).rfind(kBomEnrichmentMouser, 0) != 0);
    assert(string(kBomEnrichmentMouser).rfind(other, 0) != 0);
  }

  // The stored suggestion reads back as its part number, with its verification and its supplier.
  assert(bomEnrichmentPart(mouserEntry) == "999-SYN-OPA-0001");
  assert(bomEnrichmentPart(verifiedMouserEntry) == "999-SYN-OPA-0001");
  assert(!bomEnrichmentFlags(mouserEntry).verified);
  assert(bomEnrichmentFlags(verifiedMouserEntry).verified);
  assert(bomEnrichmentPart(kBomEnrichmentMouser).empty());

  assert(bomEnrichmentSupplier(mouserEntry) == "Mouser");
  assert(bomEnrichmentSupplier(verifiedMouserEntry) == "Mouser");
  assert(bomEnrichmentSupplier("tme\x1eSYN-TME-0001") == "TME");
  assert(bomEnrichmentSupplier("verified\x1etme\x1eSYN-TME-0001") == "TME");
  assert(bomEnrichmentSupplier("SYN-0001-ND") == "DigiKey");
  assert(bomEnrichmentSupplier("verified\x1eSYN-0001-ND") == "DigiKey");
  assert(bomEnrichmentSupplier("").empty());
  assert(bomEnrichmentSupplier("-").empty());
  assert(bomEnrichmentSupplier(kBomEnrichmentNoMatch).empty());
  assert(bomEnrichmentSupplier(kBomEnrichmentMouser).empty());  // a marker alone names no part

  // Each supplier's entry survives a save and a reload unchanged.
  const auto path = testTempRoot() / "inventatory-bom-mouser-suggestion-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  BomProject project;
  project.id = "bom-mouser";
  project.name = "Synthetic Mouser project";
  project.createdAt = 1710000000;
  project.lastOpened = 1710000100;
  project.bomText = kicadBom;
  project.enrichment = {{"digikey", "verified\x1eSYN-0001-ND"},
                        {"tme", "tme\x1eSYN-TME-0001"},
                        {"mouser", verifiedMouserEntry},
                        {"mouser-check", mouserEntry},
                        {"none", kBomEnrichmentNoMatch}};
  assert(InventoryStore().save(path));
  assert(saveBomProjects(path, {project}, {project.id}));
  vector<BomProject> loaded;
  assert(loadBomProjects(path, loaded));
  assert(loaded.size() == 1);
  assert(loaded.front().enrichment == project.enrichment);
  assert(bomEnrichmentSupplier(loaded.front().enrichment.at("mouser")) == "Mouser");
  assert(bomEnrichmentSupplier(loaded.front().enrichment.at("tme")) == "TME");
  assert(bomEnrichmentSupplier(loaded.front().enrichment.at("digikey")) == "DigiKey");
  filesystem::remove(path, cleanupError);

  // The shopping list names Mouser beside the part, and the markers never reach it.
  const auto shortageBom = bomTestFile({bomTestLine("SYN-OPA-0001", "SOIC-8_3.9x4.9mm_P1.27mm", 2)});
  const auto shortage = analyzeBom(shortageBom, {}, 1, {});
  map<string, string> enrichment = {{bomLineKey(shortageBom.lines[0]), verifiedMouserEntry}};
  const auto verifiedCsv = buildBomShortageCsv(shortage, enrichment);
  assert(verifiedCsv.rows == 1);
  assert(verifiedCsv.text.find("\"999-SYN-OPA-0001\",\"Mouser\",\"verified\"\r\n") != string::npos);
  assert(verifiedCsv.text.find(kBomEnrichmentMouser) == string::npos);
  enrichment[bomLineKey(shortageBom.lines[0])] = mouserEntry;
  assert(buildBomShortageCsv(shortage, enrichment)
             .text.find("\"999-SYN-OPA-0001\",\"Mouser\",\"check before ordering\"\r\n") != string::npos);
}

// The walkthrough took one part, and by the time it ends the line points at another one, or the part
// was edited. Deducting then would take pieces of the wrong part.
void testAPlanForAnotherPartIsNotTheSamePlan() {
  const vector<BomPickCommit> plan = {{"10k|0402", "10k", "reel-a", 5, "0123456789abcdef"}};
  auto anotherPart = plan;
  anotherPart.front().itemId = "reel-b";
  assert(!sameBomPickCommits(plan, anotherPart));
  auto editedPart = plan;
  editedPart.front().fingerprint = "fedcba9876543210";
  assert(!sameBomPickCommits(plan, editedPart));
}

// Two reels fit a line and the user has not chosen. Neither counts as there, so all five are bought.
void testTheAmountToBuyIgnoresStockThatIsNotConfirmed() {
  BomMatch match;
  match.needed = 5;
  match.available = 40;
  match.confirmed = false;
  assert(bomQuantityToBuy(match) == 5U);
  match.confirmed = true;
  assert(bomQuantityToBuy(match) == 0U);
  match.available = 2;
  assert(bomQuantityToBuy(match) == 3U);
}

BomProject namedProject(const string& id, int boards) {
  BomProject project;
  project.id = project.name = id;
  project.boards = boards;
  project.bomText = kicadBom;
  return project;
}

void testProjectChangesAreSavedTogetherOrNotAtAll() {
  const auto path = testTempRoot() / "projects-together.db";
  assert(InventoryStore().save(path));
  assert(saveBomProjects(path, {namedProject("first", 1), namedProject("second", 1)}, {"first", "second"}));
  {
    const FailingStatement secondRefused("INTO inventatory_bom_projects", 2);
    assert(!saveBomProjects(path, {namedProject("first", 7), namedProject("second", 7)}, {"first", "second"}));
    assert(secondRefused.happened());
  }
  vector<BomProject> projects;
  assert(loadBomProjects(path, projects));
  assert(projects.size() == 2U);
  for (const auto& project : projects) assert(project.boards == 1);
}

// A restore and a change of the data folder ask this before they take a database into use.
void testADatabaseWithDamagedProjectDataIsNotAccepted() {
  for (const string column : {"overrides", "enrichment"}) {
    setTestNote(column);
    const auto path = testTempRoot() / ("projects-damaged-" + column + ".db");
    assert(InventoryStore().save(path));
    assert(saveBomProjects(path, {namedProject("board", 1)}, {"board"}));
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    string error;
    assert(validateBomProjects(connection, &error));
    assert(execSql(connection, "UPDATE inventatory_bom_projects SET " + column + "='v1:malformed'"));
    assert(!validateBomProjects(connection, &error));
  }
}

// "4.7k" and "47k" used to share a key. What was saved moves to the new key, unless two lines shared it.
void testAnswersSavedUnderEarlierKeysAreKept() {
  const auto directory = filesystem::temp_directory_path() / "inventatory-bom-earlier-keys";
  filesystem::remove_all(directory);
  filesystem::create_directories(directory);
  const auto path = directory / "inventory.db";
  BomProject project;
  project.id = project.name = "old";
  project.bomText = "Reference,Value,Footprint,Quantity\nU1,3.3V,SOT-23,1\nR1,4.7k,R_0603,1\nR2,47k,R_0603,1\n";
  const auto lines = parseBomText(project.bomText, "old").lines;
  const auto alone = earlierBomLineKey(lines[0]);
  const auto shared = earlierBomLineKey(lines[1]);
  assert(alone != bomLineKey(lines[0]) && shared == earlierBomLineKey(lines[2]));
  assert(bomLineKey(lines[1]) != bomLineKey(lines[2]));
  project.overrides = {{alone, "yes"}, {shared, "whose"}};
  project.enrichment = {{alone, "chosen"}, {bomOrderKey(alone), "ordered"}, {"@received:7:" + alone, "got"}};
  assert(InventoryStore().save(path));
  assert(saveBomProjects(path, {project}, {project.id}));

  vector<BomProject> loaded;
  assert(loadBomProjects(path, loaded));
  const auto now = bomLineKey(lines[0]);
  assert(loaded.front().overrides.at(now) == "yes" && loaded.front().overrides.count(alone) == 0);
  assert(loaded.front().enrichment.at(now) == "chosen");
  assert(loaded.front().enrichment.at(bomOrderKey(now)) == "ordered");
  assert(loaded.front().enrichment.at("@received:7:" + now) == "got");
  assert(loaded.front().overrides.at(shared) == "whose");
  filesystem::remove_all(directory);
}

void testAnUndoneCollectIsForgotten() {
  uint64_t sequence = 0;
  const auto commit = [&](const char* id, const char* source, time_t when, const char* reverted = "",
                          const char* message = "") {
    InventoryCommit entry;
    entry.id = id;
    entry.sequence = ++sequence;
    entry.source = source;
    entry.reference = string(source) == "bom_build" ? "psu" : "";
    entry.timestamp = when;
    entry.revertedCommitId = reverted;
    entry.message = message;
    return entry;
  };
  const auto first = commit("1", "bom_build", 100);
  const auto second = commit("2", "bom_build", 200);
  assert(!lastCollectedFor({}, "psu"));
  assert(!lastCollectedFor({first}, "other"));
  assert(lastCollectedFor({second, first}, "psu") == 200);
  const auto undoSecond = commit("3", "undo", 300, "2");
  assert(lastCollectedFor({undoSecond, second, first}, "psu") == 100);
  // Undoing the undo takes the parts out again.
  assert(lastCollectedFor({commit("4", "undo", 400, "3"), undoSecond, second, first}, "psu") == 200);
  // Going back to a collect keeps that one, and everything after it is gone.
  assert(lastCollectedFor({commit("5", "revert", 500, "1", "Restored snapshot from commit #1"), second, first},
                          "psu") == 100);
  const auto added = commit("6", "manual", 600);
  assert(!lastCollectedFor({commit("7", "revert", 700, "6", "Restored snapshot from commit #6"),
                            commit("8", "bom_build", 650), added},
                           "psu"));
}

}  // namespace

void inventatory_test::registerBomProjectTests(TestList& tests) {
  tests.add("bom", "AnswersSavedUnderEarlierKeysAreKept", testAnswersSavedUnderEarlierKeysAreKept);
  tests.add("bom", "BomPickCommitsAndProblems", testBomPickCommitsAndProblems);
  tests.add("bom", "BomUnconfirmedLinesAreNeverPicked", testBomUnconfirmedLinesAreNeverPicked);
  tests.add("bom", "ProjectStorePersistence", testProjectStorePersistence);
  tests.add("bom", "ProjectSaveKeepsOtherRows", testProjectSaveKeepsOtherRows);
  tests.add("bom", "ShortageExport", testShortageExport);
  tests.add("bom", "StoredPartFormats", testStoredPartFormats);
  tests.add("bom", "BomProjectProgress", testBomProjectProgress);
  tests.add("bom", "BomEnrichmentFlags", testBomEnrichmentFlags);
  tests.add("bom", "APlanForAnotherPartIsNotTheSamePlan", testAPlanForAnotherPartIsNotTheSamePlan);
  tests.add("bom", "TheAmountToBuyIgnoresStockThatIsNotConfirmed", testTheAmountToBuyIgnoresStockThatIsNotConfirmed);
  tests.add("bom", "ProjectChangesAreSavedTogetherOrNotAtAll", testProjectChangesAreSavedTogetherOrNotAtAll);
  tests.add("bom", "APlaceNamesItsContainer", testAPlaceNamesItsContainer);
  tests.add("bom", "ADatabaseWithDamagedProjectDataIsNotAccepted", testADatabaseWithDamagedProjectDataIsNotAccepted);
  tests.add("bom", "TakingDeliveriesBackOpensTheRightOrders", testTakingDeliveriesBackOpensTheRightOrders);
  tests.add("bom", "ASimilarNumberDoesNotHideAnOrder", testASimilarNumberDoesNotHideAnOrder);
  tests.add("bom", "AnUndoneCollectIsForgotten", testAnUndoneCollectIsForgotten);
}
