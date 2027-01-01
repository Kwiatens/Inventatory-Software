// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Editing the stock: counts, the part form, undo, history and the stocktake.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "app/AppDriver.h"
#include "app/StandIns.h"
#include "support/DatabaseCheck.h"
#include "support/DiskFaults.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// The newest change in the history on disk.
InventoryCommit newestCommit(const AppFolder& folder) {
  vector<InventoryCommit> commits;
  assert(loadInventoryCommits(folder.database(), commits));
  assert(!commits.empty());
  return commits.front();
}

// Counts and names

void testStockCountIsSavedAtOnce() {
  AppFolder folder("stock-count");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  app.setCount(6);
  assert(folder.count("led") == 6);
  app.take(2);
  assert(folder.count("led") == 4);
  app.setCount(120);
  assert(folder.count("led") == 120);
}

void testTheCountBoxAddsTakesAndSets() {
  AppFolder folder("stock-count-box");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  const auto type = [&](const char* text) {
    app.press("a");
    app.press(text);
    app.press(KeyType::Enter);
  };
  app.press(KeyType::Enter);
  app.press("a");
  assert(app.shows("Type +5 to add or -5 to take out"));
  app.press(KeyType::Escape);
  type("+20");
  assert(folder.count("led") == 25);
  type("-10");
  assert(folder.count("led") == 15);
  type("37");
  assert(folder.count("led") == 37);
  // More than there is, and a sign with no number, change nothing.
  app.press("a-99");
  assert(app.shows("There are only 37"));
  app.press(KeyType::Enter);
  app.press(KeyType::Escape);
  type("+");
  app.press(KeyType::Escape);
  assert(folder.count("led") == 37);
  // Up and Down go on from a change, and the other sign swaps it.
  app.press("a+3");
  app.press(KeyType::Up);
  app.press("-");
  app.press(KeyType::Enter);
  assert(folder.count("led") == 33);
}

void testStockCountSurvivesAFullDisk() {
  AppFolder folder("stock-full-disk");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.setCount(6);
    assert(app.shows("6 pcs"));
    assert(app.shows("Not saved yet"));
  }
  assert(folder.count("led") == 5);
  // The disk has room again: R saves it, once.
  app.press("R");
  assert(folder.count("led") == 6);
  assert(newestCommit(folder).sequence == 2);
}

// Deleting

void testDeleteTakesTheArmedPart() {
  AppFolder folder("stock-delete");
  folder.save({mergeTestItem("led", "A LED", 5), mergeTestItem("fuse", "B fuse", 7)});
  AppDriver app(folder);
  app.press(KeyType::Delete);
  assert(folder.count("led") == 5);  // nothing yet
  app.press(KeyType::Enter);
  assert(!folder.count("led").has_value());
  assert(folder.count("fuse") == 7);
}

void testAPartIsKeptWhenTheUserSaysSo() {
  AppFolder folder("stock-delete-cancel");
  folder.save({mergeTestItem("led", "A LED", 5), mergeTestItem("fuse", "B fuse", 7)});
  AppDriver app(folder);
  app.press(KeyType::Delete);
  app.press(KeyType::Escape);
  app.press(KeyType::Enter);
  assert(folder.count("led") == 5);
  assert(folder.count("fuse") == 7);
}

// Undo and history

void testUndoTakesBackOneChangeAtATime() {
  AppFolder folder("undo");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  app.setCount(6);
  app.setCount(50);
  const auto changed = newestCommit(folder);

  app.press("u");
  assert(folder.count("led") == 6);
  // The history says which change was taken back.
  assert(newestCommit(folder).corrective);
  assert(newestCommit(folder).revertedCommitId == changed.id);

  app.press(KeyType::CtrlZ);  // the same as u
  assert(folder.count("led") == 5);
  app.press("u");  // Nothing is left to undo.
  assert(folder.count("led") == 5);
  databaseSummary(folder.database());
}

void testUndoWaitsForAnUnsavedChange() {
  AppFolder folder("undo-unsaved");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  app.setCount(50);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.setCount(51);
  }
  app.press("u");
  app.press("R");
  assert(folder.count("led") == 51);
}

// The disk was full, and has room again when the window is closed.
void testClosingSavesTheLastChangeAsWhatItWas() {
  AppFolder folder("quit-unsaved");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press("t3");
    app.press(KeyType::Enter);
    assert(faults.happened());
  }
  assert(folder.count("led") == 5);
  assert(app.quit());
  assert(folder.count("led") == 2);
  assert(newestCommit(folder).message.find("Took 3") != string::npos);
}

// One part goes back to its count from before, and the undo after that brings back only this one.
void testGoingBackChangesOnePart() {
  AppFolder folder("undo-after-going-back");
  folder.save({mergeTestItem("led", "A LED", 5), mergeTestItem("fuse", "B fuse", 10)});
  AppDriver app(folder);
  app.setCount(50);  // the LED
  app.press(KeyType::Down);
  app.setCount(11);  // the fuse
  app.press("4");
  app.press(KeyType::Down);
  app.press(KeyType::Enter);
  assert(app.shows("5 to 50"));
  app.press(KeyType::Down);
  app.press("b");
  assert(folder.count("led") == 5);
  assert(folder.count("fuse") == 11);

  app.press("u");
  assert(folder.count("led") == 50);
  assert(folder.count("fuse") == 11);
  // The next one goes further back, to the fuse.
  app.press("u");
  assert(folder.count("led") == 50);
  assert(folder.count("fuse") == 10);
}

void testGoingBackSeveralChangesIsOneUndo() {
  AppFolder folder("undo-after-going-far-back");
  folder.save({mergeTestItem("led", "Red LED", 1)});
  AppDriver app(folder);
  for (const int count : {2, 3, 4}) app.setCount(count);
  app.press("4");
  app.press(KeyType::Enter);
  app.press(KeyType::Down, 2);  // the change to 2
  app.press("b");
  assert(folder.count("led") == 2);
  app.press("u");
  assert(folder.count("led") == 4);
}

// Stocktake

// Counts the only part there is, up to the question whether to save it.
void countThePart(AppDriver& app, const string& count) {
  app.action("Count all parts");
  app.press(count);
  app.press(KeyType::Enter);
  app.press("f");
}

void testAStocktakeWaitsUntilItIsSaved() {
  AppFolder folder("stocktake-unsaved");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  countThePart(app, "4");
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press(KeyType::Enter);
  }
  assert(folder.count("led") == 5);
  app.press("R");
  assert(folder.count("led") == 4);
  assert(newestCommit(folder).source == "stocktake");
  app.press("u");
  assert(folder.count("led") == 5);
}

// Editing, deleting and counting take a while, and scans keep coming in

void testAScanWhileADeleteIsAskedDoesNotChangeWhatIsDeleted() {
  AppFolder folder("delete-scan");
  auto regulator = mergeTestItem("regulator", "Regulator", 5);
  regulator.category = "Voltage regulators";
  folder.save({regulator});
  AppDriver app(folder);
  app.press(KeyType::Delete);
  folder.scanBag("FUSE-1A-ND", "FUSE-1A", 50);  // a new part, above the regulator in the list
  assert(app.waitUntil([&] { return folder.load().items().size() == 2; }));
  app.press(KeyType::Enter);
  const auto store = folder.load();
  assert(store.items().size() == 1);
  assert(store.items().front().id != "regulator");
}

void testTwoUnsavedStocktakesAreOneUndo() {
  AppFolder folder("stocktake-twice");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    for (const string count : {"9", "8"}) {  // counted, not saved, counted again, still not saved
      countThePart(app, count);
      app.press(KeyType::Enter);
    }
    assert(faults.happened());
  }
  app.press("R");
  assert(folder.count("led") == 8);
  app.press("u");
  assert(folder.count("led") == 5);
}

void testAStocktakeGoesToThePartThatIsNotCounted() {
  AppFolder folder("stocktake-next");
  folder.save({resistor("r10", "10k", 5), resistor("r22", "22k", 10), resistor("r47", "47k", 7)});
  AppDriver app(folder);
  app.press("2");
  app.action("Count what is in");
  app.press(KeyType::Down);
  for (int part = 0; part < 2; ++part) {  // the two after the first one
    app.press("3");
    app.press(KeyType::Enter);
  }
  assert(app.shows("2 of 3 counted"));
  // Enter has gone around the end, to the one that was left out.
  app.press("4");
  app.press(KeyType::Enter);
  assert(app.shows("Everything here is counted"));
  app.press("f");
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 4);
  assert(folder.count("r22") == 3);
  assert(folder.count("r47") == 3);
}

void testATestPrintPrints() {
  AppFolder folder("test-print");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  app.press("p");  // no printer yet, so it opens the settings of the printer
  assert(app.shows("Label printer"));
  assert(app.waitUntil([&] { return app.shows(kTestPrinterName); }));
  app.press(KeyType::Enter);
  app.click("Print a test label");
  assert(app.waitUntil([&] { return printedLabels().size() == 1; }));
  assert(printedLabels().front().find("TEST") != string::npos);
}

// Racks

// The app stands still while a file window is open. What is typed then was not meant for the stock.
void testKeysTypedBehindAFileWindowAreDropped() {
  AppFolder folder("file-window");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  app.setCount(6);
  desktop().pick = folder.root() / "stock.csv";
  app.pressBehindFileWindow([&] { app.action("Save the list as a file"); }, "u");
  assert(filesystem::exists(folder.root() / "stock.csv"));
  assert(folder.count("led") == 6);
  app.press("u");
  assert(folder.count("led") == 5);
}

// The last change can be a scan from last week. That is not what the hand just did.
void testUndoingAnOldChangeAsksFirst() {
  AppFolder folder("old-undo");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  {
    AppDriver app(folder);
    app.setCount(6);
    app.setCount(7);
    assert(app.quit());
  }
  {
    SqliteConnection connection;
    assert(openDatabase(folder.database(), connection));
    assert(execSql(connection, "UPDATE inventatory_inventory_commits SET committed_at = committed_at - 7200"));
  }
  AppDriver app(folder);
  app.press("u");
  assert(folder.count("led") == 7);
  assert(app.shows("Press u again"));
  app.press("u");
  assert(folder.count("led") == 6);
  app.press("u");  // The one before it is another change, so it asks again.
  assert(folder.count("led") == 6);

  // A scan comes in before the answer. The answer was not about the scan.
  folder.scan("led", 3);
  assert(app.waitUntil([&] { return folder.count("led") == 9; }));
  app.press("u");
  assert(folder.count("led") == 9);
  assert(app.shows("Press u again"));
  app.press("u");
  assert(folder.count("led") == 6);
}

void testALongBoxNameKeepsItsSlot() {
  AppFolder folder("long-box");
  folder.save({mergeTestItem("res", "RES 10K OHM 1% 1/10W 0603", 5)});
  AppDriver app(folder);
  app.press("2n");
  app.press(KeyType::Tab);
  app.press("Second drawer under the bench");
  app.press(KeyType::Enter);
  app.press("1");
  app.press(KeyType::Enter);
  app.press("m[");
  app.press(KeyType::Down);
  app.press(KeyType::Enter);
  app.press(KeyType::Escape);
  assert(app.shows("Second drawer..., A2"));
}

void testAPartMovesToAnotherRack() {
  AppFolder folder("rack-move");
  auto capacitor = mergeTestItem("cap", "CAP CER 100NF 50V X7R 0603", 5);
  capacitor.category = "Capacitors";
  folder.save({mergeTestItem("res", "RES 10K OHM 1% 1/10W 0603", 5), capacitor});
  AppDriver app(folder);
  const auto before = folder.load();
  assert(before.racks().size() == 2);
  app.press("2m]");
  app.press(KeyType::Down);
  // The other rack is for the other kind of part, so the first Enter only says so.
  app.press(KeyType::Enter);
  assert(app.shows(" is for ") && app.shows("Press Enter again if you still want it here."));
  assert(folder.load().items().front().rackId != folder.load().items().back().rackId);
  app.press(KeyType::Enter);
  const auto after = folder.load();
  const auto* first = after.findById(before.racks().front().componentType == "Resistors" ? "res" : "cap");
  const auto* other = after.findById(first->id == "res" ? "cap" : "res");
  assert(first->rackId == other->rackId);
  assert(first->rackSlot != other->rackSlot);
}

// An undo that cannot be saved is not done at all, so there is nothing left of it to save when the user quits.
void testAnUndoThatCannotBeSavedIsNotDone() {
  AppFolder folder("quit-undo");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  {
    AppDriver app(folder);
    app.setCount(6);
    {
      const FailingStatement refused("INTO inventatory_items");
      app.press("u");
      assert(refused.happened());
    }
    assert(app.shows("Nothing was changed"));
    assert(folder.count("led") == 6);
    assert(app.quit());
  }
  assert(folder.count("led") == 6);
  assert(!newestCommit(folder).corrective);
  AppDriver app(folder);
  app.press("u");
  assert(folder.count("led") == 5);
  app.press("u");
  assert(folder.count("led") == 5);
}

void testNothingIsCalledSavedWhenItIsNot() {
  for (const auto kind : {DiskFaults::Kind::DiskFull, DiskFaults::Kind::Broken}) {
    AppFolder folder(kind == DiskFaults::Kind::Broken ? "not-saved-broken" : "not-saved-full");
    folder.save({mergeTestItem("led", "Red LED", 5)});
    AppDriver app(folder);
    {
      const DiskFaults faults(kind);
      app.press("e");
      app.press("s");
      app.press(KeyType::Enter);
      assert(app.shows("Red LEDs"));
      assert(app.shows("Not saved yet"));
      assert(!app.shows("Saved"));
      app.press(KeyType::Delete);
      app.press(KeyType::Enter);
      assert(!app.shows("Deleted"));
    }
    assert(folder.load().findById("led")->partName == "Red LED");
  }
}

// A regulator that a new fuse is listed above, once somebody scans a bag of fuses.
void saveRegulator(const AppFolder& folder) {
  auto regulator = mergeTestItem("regulator", "Regulator", 5);
  regulator.category = "Voltage regulators";
  folder.save({regulator});
}

void scanNewFuses(AppDriver& app, AppFolder& folder) {
  folder.scanBag("FUSE-1A-ND", "FUSE-1A", 50);
  assert(app.waitUntil([&] { return folder.load().items().size() == 2; }));
}

int fusesIn(const AppFolder& folder) {
  const auto store = folder.load();
  const auto& items = store.items();
  assert(items.size() == 2);
  return items[items.front().id == "regulator" ? 1 : 0].quantity;
}

void testANewPartAboveDoesNotTakeTheTypedCount() {
  AppFolder folder("count-scan");
  saveRegulator(folder);
  AppDriver app(folder);
  app.press("a");
  scanNewFuses(app, folder);
  app.press("7");
  app.press(KeyType::Enter);
  assert(folder.count("regulator") == 7);
  assert(fusesIn(folder) == 50);
}

void testTheSelectionStaysOnItsPart() {
  AppFolder folder("select-scan");
  saveRegulator(folder);
  AppDriver app(folder);
  app.setCount(6);
  scanNewFuses(app, folder);
  app.setCount(7);
  assert(folder.count("regulator") == 7);
  assert(fusesIn(folder) == 50);
}

// A change is opened in the history, then a scan puts a new one above it. The key still belongs to the opened one.
void testAScanDoesNotMoveTheOpenedChange() {
  AppFolder folder("history-scan");
  folder.save({mergeTestItem("led", "A LED", 1), mergeTestItem("fuse", "B fuse", 10)});
  AppDriver app(folder);
  app.setCount(2);
  app.press(KeyType::Down);
  app.setCount(11);
  app.press("4");
  app.press(KeyType::Down);
  app.press(KeyType::Enter);
  app.press(KeyType::Down);
  assert(app.shows("go back to 1"));
  folder.scanBag("WIRE-1-ND", "WIRE-1", 50);
  assert(app.waitUntil([&] { return folder.load().items().size() == 3; }));
  assert(app.shows("go back to 1"));
  app.press("b");
  assert(folder.count("led") == 1);
  assert(folder.count("fuse") == 11);
}

// A scan of the opened part itself becomes one more line above the chosen one.
void testAScanDoesNotMoveTheChosenCount() {
  AppFolder folder("history-scan-same");
  folder.save({mergeTestItem("led", "Red LED", 1)});
  AppDriver app(folder);
  for (const int count : {2, 3, 4}) app.setCount(count);
  app.press("4");
  app.press(KeyType::Enter);
  app.press(KeyType::Down, 2);
  assert(app.shows("go back to 2"));
  folder.scan("led", 10);
  assert(app.waitUntil([&] { return folder.count("led") == 14; }));
  assert(app.shows("go back to 2"));
  app.press("b");
  assert(folder.count("led") == 2);
}

// The list shows only parts that run low. A scan brings the counted part out of that list, and the
// selection has to go to another part.
void testATypedCountGoesToAPartThatLeftTheList() {
  AppFolder folder("count-list-left");
  folder.save({mergeTestItem("a", "A part", 1), mergeTestItem("b", "B part", 1)});
  AppDriver app(folder);
  app.press("/status:low");
  app.press(KeyType::Enter);
  assert(app.shows("2 parts"));
  app.press("a");
  folder.scan("a", 500);
  assert(app.waitUntil([&] { return folder.count("a") == 501; }));
  app.press("3");
  app.press(KeyType::Enter);
  assert(folder.count("b") == 1);
  assert(folder.count("a") == 503);
}

// The list shows only parts that run low. A scan brings the part out of that list while the app asks
// whether to delete it, and the selection has to go to the other part.
void testTheAskedPartIsDeletedAlsoAfterItLeftTheList() {
  AppFolder folder("delete-list-left");
  folder.save({mergeTestItem("a", "A part", 1), mergeTestItem("b", "B part", 1)});
  AppDriver app(folder);
  app.press("/status:low");
  app.press(KeyType::Enter);
  app.press(KeyType::Delete);
  folder.scan("a", 500);
  assert(app.waitUntil([&] { return folder.count("a") == 501; }));
  app.press(KeyType::Enter);
  assert(folder.count("b") == 1);
  assert(!folder.count("a").has_value());
}

// The user has turned the stores off, so the form for a part doesn't offer to ask them.
void testThePartFormDoesNotAskAStoreThatIsOff() {
  AppFolder folder("form-store-off");
  auto part = mergeTestItem("led", "Red LED", 5);
  part.sku = "LED-1";
  folder.save({part});
  folder.setUpStores(false);
  AppDriver app(folder);
  app.press("e");
  assert(app.shows("Nothing changed yet"));
  assert(!app.shows("Fill in the rest from a store"));
  for (int tick = 0; tick < 50; ++tick) app.tick();
  assert(webRequests() == 0);
}

// One store is on. The other two are set up, but the user has turned them off.
void testThePartFormAsksOnlyTheStoreThatIsOn() {
  const vector<pair<string, bool AppSettings::*>> stores = {{"digikey", &AppSettings::digiKeyEnabled},
                                                            {"tme", &AppSettings::tmeEnabled},
                                                            {"mouser", &AppSettings::mouserEnabled}};
  for (const auto& [name, enabled] : stores) {
    setTestNote("only " + name + " is on");
    AppFolder folder("form-one-store-" + name);
    auto part = mergeTestItem("led", "Red LED", 5);
    part.sku = "LED-1";
    folder.save({part});
    folder.setUpStores(false);
    AppSettings settings;
    assert(loadAppSettings(appSettingsPath(), settings));
    settings.*enabled = true;
    assert(saveAppSettings(appSettingsPath(), settings));
    const auto asked = make_shared<pair<mutex, set<string>>>();
    web().answer = [asked](const string& url, const string&) -> string {
      const lock_guard<mutex> lock(asked->first);
      for (const char* store : {"digikey", "tme", "mouser"}) {
        if (url.find(store) != string::npos) asked->second.insert(store);
      }
      return {};
    };
    AppDriver app(folder);
    app.press("e");
    app.click("Fill in the rest from a store");
    const auto hosts = [&] {
      const lock_guard<mutex> lock(asked->first);
      return asked->second;
    };
    assert(app.waitUntil([&] { return !hosts().empty(); }));
    assert(app.quit());  // It waits for the stores.
    assert(hosts() == set<string>{name});
  }
  setTestNote("");
}

}  // namespace

void inventatory_test::registerAppStockTests(TestList& tests) {
  tests.add("app", "ThePartFormDoesNotAskAStoreThatIsOff", testThePartFormDoesNotAskAStoreThatIsOff);
  tests.add("app", "ThePartFormAsksOnlyTheStoreThatIsOn", testThePartFormAsksOnlyTheStoreThatIsOn);
  tests.add("app", "StockCountIsSavedAtOnce", testStockCountIsSavedAtOnce);
  tests.add("app", "TheCountBoxAddsTakesAndSets", testTheCountBoxAddsTakesAndSets);
  tests.add("app", "StockCountSurvivesAFullDisk", testStockCountSurvivesAFullDisk);
  tests.add("app", "DeleteTakesTheArmedPart", testDeleteTakesTheArmedPart);
  tests.add("app", "APartIsKeptWhenTheUserSaysSo", testAPartIsKeptWhenTheUserSaysSo);
  tests.add("app", "UndoTakesBackOneChangeAtATime", testUndoTakesBackOneChangeAtATime);
  tests.add("app", "UndoWaitsForAnUnsavedChange", testUndoWaitsForAnUnsavedChange);
  tests.add("app", "ClosingSavesTheLastChangeAsWhatItWas", testClosingSavesTheLastChangeAsWhatItWas);
  tests.add("app", "GoingBackChangesOnePart", testGoingBackChangesOnePart);
  tests.add("app", "GoingBackSeveralChangesIsOneUndo", testGoingBackSeveralChangesIsOneUndo);
  tests.add("app", "AStocktakeWaitsUntilItIsSaved", testAStocktakeWaitsUntilItIsSaved);
  tests.add("app", "AScanWhileADeleteIsAskedDoesNotChangeWhatIsDeleted",
            testAScanWhileADeleteIsAskedDoesNotChangeWhatIsDeleted);
  tests.add("app", "TwoUnsavedStocktakesAreOneUndo", testTwoUnsavedStocktakesAreOneUndo);
  tests.add("app", "AnUndoThatCannotBeSavedIsNotDone", testAnUndoThatCannotBeSavedIsNotDone);
  tests.add("app", "NothingIsCalledSavedWhenItIsNot", testNothingIsCalledSavedWhenItIsNot);
  tests.add("app", "ANewPartAboveDoesNotTakeTheTypedCount", testANewPartAboveDoesNotTakeTheTypedCount);
  tests.add("app", "TheSelectionStaysOnItsPart", testTheSelectionStaysOnItsPart);
  tests.add("app", "AScanDoesNotMoveTheOpenedChange", testAScanDoesNotMoveTheOpenedChange);
  tests.add("app", "AScanDoesNotMoveTheChosenCount", testAScanDoesNotMoveTheChosenCount);
  tests.add("app", "ATypedCountGoesToAPartThatLeftTheList", testATypedCountGoesToAPartThatLeftTheList);
  tests.add("app", "AStocktakeGoesToThePartThatIsNotCounted", testAStocktakeGoesToThePartThatIsNotCounted);
  tests.add("app", "ATestPrintPrints", testATestPrintPrints);
  tests.add("app", "APartMovesToAnotherRack", testAPartMovesToAnotherRack);
  tests.add("app", "ALongBoxNameKeepsItsSlot", testALongBoxNameKeepsItsSlot);
  tests.add("app", "KeysTypedBehindAFileWindowAreDropped", testKeysTypedBehindAFileWindowAreDropped);
  tests.add("app", "UndoingAnOldChangeAsksFirst", testUndoingAnOldChangeAsksFirst);
  tests.add("app", "TheAskedPartIsDeletedAlsoAfterItLeftTheList", testTheAskedPartIsDeletedAlsoAfterItLeftTheList);
}
