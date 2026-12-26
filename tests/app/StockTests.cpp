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
  app.press("+");
  assert(folder.count("led") == 6);
  app.press("--");
  assert(folder.count("led") == 4);
  app.press("a120");
  app.press(KeyType::Enter);
  assert(folder.count("led") == 120);
}

void testStockCountNeverGoesBelowZero() {
  AppFolder folder("stock-below-zero");
  folder.save({mergeTestItem("led", "Red LED", 1)});
  AppDriver app(folder);
  app.press("---");
  assert(folder.count("led") == 0);
}

void testStockCountSurvivesAFullDisk() {
  AppFolder folder("stock-full-disk");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press("+");
    assert(app.shows("6"));
  }
  assert(folder.count("led") == 5);
  // The disk has room again: R saves it, once.
  app.press("R");
  assert(folder.count("led") == 6);
  assert(newestCommit(folder).sequence == 2);
}

void testReloadKeepsAnUnsavedCount() {
  AppFolder folder("stock-reload");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press("+");
  }
  app.press("r");
  app.press("R");
  assert(folder.count("led") == 6);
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

void testAnyOtherKeyCancelsADelete() {
  AppFolder folder("stock-delete-cancel");
  folder.save({mergeTestItem("led", "A LED", 5), mergeTestItem("fuse", "B fuse", 7)});
  AppDriver app(folder);
  app.press(KeyType::Delete);
  app.press("j");
  app.press(KeyType::Enter);
  assert(folder.count("led") == 5);
  assert(folder.count("fuse") == 7);
}

// Undo and history

void testUndoTakesBackOneChangeAtATime() {
  AppFolder folder("undo");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  app.press("+");
  app.press("a50");
  app.press(KeyType::Enter);
  const auto changed = newestCommit(folder);

  app.press(KeyType::CtrlZ);
  assert(folder.count("led") == 6);
  // The history says which change was taken back.
  assert(newestCommit(folder).corrective);
  assert(newestCommit(folder).revertedCommitId == changed.id);

  app.press(KeyType::CtrlZ);
  assert(folder.count("led") == 5);
  app.press(KeyType::CtrlZ);  // Nothing is left to undo.
  assert(folder.count("led") == 5);
  databaseSummary(folder.database());
}

void testUndoWaitsForAnUnsavedChange() {
  AppFolder folder("undo-unsaved");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  app.press("a50");
  app.press(KeyType::Enter);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press("+");
  }
  app.press(KeyType::CtrlZ);
  app.press("R");
  assert(folder.count("led") == 51);
}

// A change is reversed in the history, then Ctrl+Z. It takes back the reverse and nothing else.
void testUndoTakesBackAReverse() {
  AppFolder folder("undo-after-reverse");
  folder.save({mergeTestItem("led", "A LED", 5), mergeTestItem("fuse", "B fuse", 10)});
  AppDriver app(folder);
  app.press("a50");  // LED 5 -> 50
  app.press(KeyType::Enter);
  app.press(KeyType::Down);
  app.press("a11");  // Fuse 10 -> 11
  app.press(KeyType::Enter);
  app.press("5");  // History: reverse the LED change
  app.press(KeyType::Down);
  app.press("v");
  app.press(KeyType::Enter);
  assert(folder.count("led") == 5);
  assert(folder.count("fuse") == 11);

  app.press(KeyType::CtrlZ);
  assert(folder.count("led") == 50);
  assert(folder.count("fuse") == 11);
  // The next one goes further back, to the fuse.
  app.press(KeyType::CtrlZ);
  assert(folder.count("led") == 50);
  assert(folder.count("fuse") == 10);
}

void testUndoTakesBackARestoredSnapshot() {
  AppFolder folder("undo-after-snapshot");
  folder.save({mergeTestItem("led", "Red LED", 1)});
  AppDriver app(folder);
  app.press("+++");  // 2, 3, 4
  app.press("5");
  app.press(KeyType::Down, 2);  // the change to 2
  app.press("s");
  app.press(KeyType::Enter);
  assert(folder.count("led") == 2);
  app.press(KeyType::CtrlZ);
  assert(folder.count("led") == 4);
}

void testReverseKeepsLaterChanges() {
  AppFolder folder("reverse");
  folder.save({mergeTestItem("led", "A LED", 5), mergeTestItem("fuse", "B fuse", 10)});
  AppDriver app(folder);
  app.press("a50");
  app.press(KeyType::Enter);
  app.press(KeyType::Down);
  app.press("a11");
  app.press(KeyType::Enter);
  app.press("5");
  app.press(KeyType::Down);
  app.press("v");
  app.press(KeyType::Enter);
  assert(folder.count("led") == 5);
  assert(folder.count("fuse") == 11);  // A later change to another part stays.
}

// Stocktake

void testStocktakeNeedsEveryPart() {
  AppFolder folder("stocktake-all");
  folder.save({mergeTestItem("led", "A LED", 5), mergeTestItem("fuse", "B fuse", 10)});
  AppDriver app(folder);
  app.press("t");
  app.press(KeyType::Enter);
  app.press("4");
  app.press(KeyType::Enter);
  app.press("s");  // The fuse is not counted.
  assert(folder.count("led") == 5);
  app.press(KeyType::Enter);
  app.press("12");
  app.press(KeyType::Enter);
  app.press("s");
  assert(folder.count("led") == 4);
  assert(folder.count("fuse") == 12);
}

void testStocktakeStaysOpenUntilItIsSaved() {
  AppFolder folder("stocktake-unsaved");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  app.press("t");
  app.press(KeyType::Enter);
  app.press("4");
  app.press(KeyType::Enter);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press("s");
  }
  assert(folder.count("led") == 5);
  app.press("s");
  assert(folder.count("led") == 4);
  assert(newestCommit(folder).source == "stocktake");
}

void testDiscardedStocktakeGoesBackToTheCountsBefore() {
  AppFolder folder("stocktake-discard");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  app.press("t");
  app.press(KeyType::Enter);
  app.press("4");
  app.press(KeyType::Enter);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press("ss");  // Two tries.
  }
  app.press("qy");
  app.press("+");
  assert(folder.count("led") == 6);
}

// Editing, deleting and counting take a while, and scans keep coming in

void testAScanWhileAPartIsBeingEditedIsKept() {
  AppFolder folder("edit-scan");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  app.press("e");
  app.press(KeyType::Enter);
  app.press("Old LED");
  app.press(KeyType::Enter);
  folder.scan("led", 3);
  assert(app.waitUntil([&] { return folder.count("led") == 8; }));
  app.press("s");
  assert(folder.count("led") == 8);
  assert(folder.load().findById("led")->partName == "Old LED");
}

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

void testAStocktakeThatCannotBeSavedCanBeDiscarded() {
  AppFolder folder("stocktake-discard");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press("t");
    for (const string count : {"9", "8"}) {  // counted, not saved, counted again, still not saved
      app.press(KeyType::Enter);
      app.press(count);
      app.press(KeyType::Enter);
      app.press("s");
    }
    assert(faults.happened());
    app.press("qy");
  }
  app.press("+");
  assert(folder.count("led") == 6);
}

// Counting a cupboard takes an hour, and Esc is what everybody presses to close something.
void testLeavingAStocktakeAsksFirst() {
  AppFolder folder("stocktake-leave");
  folder.save({mergeTestItem("led", "A LED", 5), mergeTestItem("fuse", "B fuse", 10)});
  AppDriver app(folder);
  app.press("t");
  app.press(KeyType::Enter);
  app.press("4");
  app.press(KeyType::Enter);
  app.press(KeyType::Escape);
  assert(app.shows("1/2 counted"));
  assert(app.shows("Drop 1 count?"));
  app.press(KeyType::Escape);
  assert(app.shows("1/2 counted"));
  app.press("q");
  app.press("y");
  assert(!app.shows("counted"));
  assert(folder.count("led") == 5);
  // Nothing is lost when nothing was counted.
  app.press("t");
  app.press(KeyType::Escape);
  assert(!app.shows("0/2 counted"));
}

void testAStocktakeGoesToThePartThatIsNotCounted() {
  AppFolder folder("stocktake-next");
  folder.save({mergeTestItem("led", "A LED", 5), mergeTestItem("fuse", "B fuse", 10), mergeTestItem("wire", "C wire", 7)});
  AppDriver app(folder);
  app.press("t");
  app.press(KeyType::Down);
  for (int part = 0; part < 2; ++part) {  // the fuse and the wire
    app.press(KeyType::Enter);
    app.press("3");
    app.press(KeyType::Enter);
  }
  app.press("s");
  assert(app.shows("1 part still to count"));
  app.press(KeyType::Enter);
  app.press("5");
  app.press(KeyType::Enter);
  app.press("s");
  assert(app.shows("3 parts counted, 2 different"));
  assert(folder.count("led") == 5);
  assert(folder.count("fuse") == 3);
  assert(folder.count("wire") == 3);
}

// A new user sees an empty app first.
void testAnEmptyInventorySaysHowToStart() {
  AppFolder folder("empty");
  folder.save({});
  AppDriver app(folder);
  assert(app.shows("No parts yet"));
  assert(!app.shows("match"));
  app.press("2");
  assert(app.shows("No storage yet"));
  assert(app.shows("a box of your own"));
}

void testATestPrintPrints() {
  AppFolder folder("test-print");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  app.press("p");  // no printer yet, so it opens the settings of the printer
  assert(app.waitUntil([&] { return app.shows("No printer is selected"); }));
  app.press(KeyType::Enter);
  assert(app.shows(kTestPrinterName));
  app.press("t");
  assert(app.waitUntil([&] { return printedLabels().size() == 1; }));
  assert(printedLabels().front().find("TEST") != string::npos);
  assert(app.waitUntil([&] { return app.shows("Test label sent"); }));
}

// Racks

void testARackThatHoldsAPartIsNotDeleted() {
  AppFolder folder("rack-delete");
  folder.save({mergeTestItem("fuse", "One fuse", 5)});
  assert(folder.load().racks().size() == 1);
  AppDriver app(folder);
  app.press("2x");
  assert(app.shows("Only empty racks can be deleted"));
  app.press(KeyType::Enter);
  assert(folder.load().racks().size() == 1);
  assert(!folder.load().findById("fuse")->rackSlot.empty());
}

// The app stands still while a file window is open. What is typed then was not meant for the stock.
void testKeysTypedBehindAFileWindowAreDropped() {
  AppFolder folder("file-window");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  desktop().pick = folder.root() / "stock.csv";
  app.pressBehindFileWindow("x", "---");
  assert(filesystem::exists(folder.root() / "stock.csv"));
  assert(folder.count("led") == 5);
  app.press("-");
  assert(folder.count("led") == 4);
}

// Ctrl+Z takes back the last change of anybody. One from last week is not what the hand just did.
void testUndoingAnOldChangeAsksFirst() {
  AppFolder folder("old-undo");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  {
    AppDriver app(folder);
    app.press("+");
    app.press("+");
    assert(app.quit());
  }
  {
    SqliteConnection connection;
    assert(openDatabase(folder.database(), connection));
    assert(execSql(connection, "UPDATE inventatory_inventory_commits SET committed_at = committed_at - 7200"));
  }
  AppDriver app(folder);
  app.press("u");  // Not a key for undo, and nothing on the screen ever said that it was.
  assert(folder.count("led") == 7);
  app.press(KeyType::CtrlZ);
  assert(folder.count("led") == 7);
  assert(app.shows("Press Ctrl+Z again"));
  app.press(KeyType::CtrlZ);
  assert(folder.count("led") == 6);
  app.press(KeyType::CtrlZ);  // The one before it is another change, so it asks again.
  assert(folder.count("led") == 6);

  // A scan comes in before the answer. The answer was not about the scan.
  folder.scan("led", 3);
  assert(app.waitUntil([&] { return folder.count("led") == 9; }));
  app.press(KeyType::CtrlZ);
  assert(folder.count("led") == 9);
  assert(app.shows("Press Ctrl+Z again"));
  app.press(KeyType::CtrlZ);
  assert(folder.count("led") == 6);
}

void testALongBoxNameKeepsItsSlot() {
  AppFolder folder("long-box");
  auto resistor = mergeTestItem("res", "RES 10K OHM 1% 1/10W 0603", 5);
  folder.save({resistor});
  AppDriver app(folder);
  app.press("2c");
  app.press(KeyType::Enter);
  for (const char* field : {"Second drawer under the bench", "2", "3"}) {
    app.press(field);
    app.press(KeyType::Enter);
  }
  app.press(KeyType::Enter);
  app.press("]v");
  app.click("Second");
  app.press("v1");
  assert(app.shows("Storage Second"));
  assert(app.shows("-A1"));
}

void testAPickedUpPartGoesToAnotherRack() {
  AppFolder folder("rack-move");
  auto capacitor = mergeTestItem("cap", "CAP CER 100NF 50V X7R 0603", 5);
  capacitor.category = "Capacitors";
  folder.save({mergeTestItem("res", "RES 10K OHM 1% 1/10W 0603", 5), capacitor});
  AppDriver app(folder);
  const auto before = folder.load();
  assert(before.racks().size() == 2);
  app.press("2v]");
  app.press(KeyType::Down);
  app.press("v");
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
    app.press("+");
    {
      const FailingStatement refused("INTO inventatory_items");
      app.press(KeyType::CtrlZ);
      assert(refused.happened());
    }
    assert(app.shows("Nothing was changed"));
    assert(folder.count("led") == 6);
    assert(app.quit());
  }
  assert(folder.count("led") == 6);
  assert(!newestCommit(folder).corrective);
  AppDriver app(folder);
  app.press(KeyType::CtrlZ);
  assert(folder.count("led") == 5);
  app.press(KeyType::CtrlZ);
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
      app.press(KeyType::Enter);
      app.press("Old LED");
      app.press(KeyType::Enter);
      app.press("s");
      assert(!app.shows("Changes saved"));
      app.press(KeyType::Delete);
      app.press(KeyType::Enter);
      assert(!app.shows("deleted"));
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
  app.press("+");
  scanNewFuses(app, folder);
  app.press("+");
  assert(folder.count("regulator") == 7);
  assert(fusesIn(folder) == 50);
}

// Three more arrive while the user types how many there were.
void testAScanWhileACountIsTypedIsAdded() {
  AppFolder folder("count-scan-same");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  app.press("a");
  folder.scan("led", 3);
  assert(app.waitUntil([&] { return folder.count("led") == 8; }));
  app.press("7");
  app.press(KeyType::Enter);
  assert(folder.count("led") == 10);
}

// Five are counted, then somebody scans three more into the drawer before the stocktake is finished.
void testAScanAfterTheCountIsAdded() {
  AppFolder folder("stocktake-scan");
  folder.save({mergeTestItem("led", "Red LED", 6)});
  AppDriver app(folder);
  app.press("t");
  app.press(KeyType::Enter);
  app.press("5");
  app.press(KeyType::Enter);
  folder.scan("led", 3);
  assert(app.waitUntil([&] { return folder.count("led") == 9; }));
  app.press("s");
  assert(folder.count("led") == 8);
}

// The app asks whether to go back to the change before. A scan arrives, and the list below the question moves.
void testAScanEndsTheQuestionAboutARestore() {
  AppFolder folder("restore-question");
  folder.save({mergeTestItem("led", "Red LED", 1)});
  AppDriver app(folder);
  app.press("+++");
  app.press("5");
  app.press(KeyType::Down, 2);
  app.press("s");
  folder.scan("led", 10);
  assert(app.waitUntil([&] { return folder.count("led") == 14; }));
  app.press(KeyType::Enter);
  assert(folder.count("led") == 14);
}

// The list shows only parts that run low. A scan brings the counted part out of that list, and the
// selection has to go to another part.
void testATypedCountGoesToAPartThatLeftTheList() {
  AppFolder folder("count-list-left");
  folder.save({mergeTestItem("a", "A part", 1), mergeTestItem("b", "B part", 1)});
  AppDriver app(folder);
  app.press("/status:low");
  app.press(KeyType::Enter);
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

// The user has turned the stores off, and asks for the vendor of a part added by hand.
void testThePartFormDoesNotAskAStoreThatIsOff() {
  AppFolder folder("form-store-off");
  auto part = mergeTestItem("led", "Red LED", 5);
  part.sku = "LED-1";
  folder.save({part});
  folder.setUpStores(false);
  AppDriver app(folder);
  app.press("e");
  app.click("More details");
  app.click("Vendor");
  assert(app.shows("No vendor is set up"));
  for (int tick = 0; tick < 50; ++tick) app.tick();
  assert(webRequests() == 0);
}

}  // namespace

void inventatory_test::registerAppStockTests(TestList& tests) {
  tests.add("app", "ThePartFormDoesNotAskAStoreThatIsOff", testThePartFormDoesNotAskAStoreThatIsOff);
  tests.add("app", "StockCountIsSavedAtOnce", testStockCountIsSavedAtOnce);
  tests.add("app", "StockCountNeverGoesBelowZero", testStockCountNeverGoesBelowZero);
  tests.add("app", "StockCountSurvivesAFullDisk", testStockCountSurvivesAFullDisk);
  tests.add("app", "ReloadKeepsAnUnsavedCount", testReloadKeepsAnUnsavedCount);
  tests.add("app", "DeleteTakesTheArmedPart", testDeleteTakesTheArmedPart);
  tests.add("app", "AnyOtherKeyCancelsADelete", testAnyOtherKeyCancelsADelete);
  tests.add("app", "UndoTakesBackOneChangeAtATime", testUndoTakesBackOneChangeAtATime);
  tests.add("app", "UndoWaitsForAnUnsavedChange", testUndoWaitsForAnUnsavedChange);
  tests.add("app", "UndoTakesBackAReverse", testUndoTakesBackAReverse);
  tests.add("app", "UndoTakesBackARestoredSnapshot", testUndoTakesBackARestoredSnapshot);
  tests.add("app", "ReverseKeepsLaterChanges", testReverseKeepsLaterChanges);
  tests.add("app", "StocktakeNeedsEveryPart", testStocktakeNeedsEveryPart);
  tests.add("app", "StocktakeStaysOpenUntilItIsSaved", testStocktakeStaysOpenUntilItIsSaved);
  tests.add("app", "DiscardedStocktakeGoesBackToTheCountsBefore", testDiscardedStocktakeGoesBackToTheCountsBefore);
  tests.add("app", "AScanWhileAPartIsBeingEditedIsKept", testAScanWhileAPartIsBeingEditedIsKept);
  tests.add("app", "AScanWhileADeleteIsAskedDoesNotChangeWhatIsDeleted", testAScanWhileADeleteIsAskedDoesNotChangeWhatIsDeleted);
  tests.add("app", "AStocktakeThatCannotBeSavedCanBeDiscarded", testAStocktakeThatCannotBeSavedCanBeDiscarded);
  tests.add("app", "ARackThatHoldsAPartIsNotDeleted", testARackThatHoldsAPartIsNotDeleted);
  tests.add("app", "AnUndoThatCannotBeSavedIsNotDone", testAnUndoThatCannotBeSavedIsNotDone);
  tests.add("app", "NothingIsCalledSavedWhenItIsNot", testNothingIsCalledSavedWhenItIsNot);
  tests.add("app", "ANewPartAboveDoesNotTakeTheTypedCount", testANewPartAboveDoesNotTakeTheTypedCount);
  tests.add("app", "TheSelectionStaysOnItsPart", testTheSelectionStaysOnItsPart);
  tests.add("app", "AScanWhileACountIsTypedIsAdded", testAScanWhileACountIsTypedIsAdded);
  tests.add("app", "AScanAfterTheCountIsAdded", testAScanAfterTheCountIsAdded);
  tests.add("app", "AScanEndsTheQuestionAboutARestore", testAScanEndsTheQuestionAboutARestore);
  tests.add("app", "ATypedCountGoesToAPartThatLeftTheList", testATypedCountGoesToAPartThatLeftTheList);
  tests.add("app", "LeavingAStocktakeAsksFirst", testLeavingAStocktakeAsksFirst);
  tests.add("app", "AStocktakeGoesToThePartThatIsNotCounted", testAStocktakeGoesToThePartThatIsNotCounted);
  tests.add("app", "AnEmptyInventorySaysHowToStart", testAnEmptyInventorySaysHowToStart);
  tests.add("app", "ATestPrintPrints", testATestPrintPrints);
  tests.add("app", "APickedUpPartGoesToAnotherRack", testAPickedUpPartGoesToAnotherRack);
  tests.add("app", "ALongBoxNameKeepsItsSlot", testALongBoxNameKeepsItsSlot);
  tests.add("app", "KeysTypedBehindAFileWindowAreDropped", testKeysTypedBehindAFileWindowAreDropped);
  tests.add("app", "UndoingAnOldChangeAsksFirst", testUndoingAnOldChangeAsksFirst);
  tests.add("app", "TheAskedPartIsDeletedAlsoAfterItLeftTheList", testTheAskedPartIsDeletedAlsoAfterItLeftTheList);
}
