// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Going back to how the whole inventory was, at a checkpoint or after any change.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "app/AppDriver.h"
#include "app/ProjectFixtures.h"
#include "support/DiskFaults.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

void saveCheckpoint(AppDriver& app, const string& name) {
  app.action("Save a checkpoint");
  app.press(name);
  app.press(KeyType::Enter);
}

void openCheckpoint(AppDriver& app) {
  app.press("4");
  app.press("/Checkpoint");
  app.press(KeyType::Enter, 2);
}

void setCountOf(AppDriver& app, const string& value, int count) {
  app.press("1/" + value);
  app.press(KeyType::Enter);
  app.setCount(count);
}

void testGoesBackToACheckpoint() {
  AppFolder folder("checkpoint");
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9)});
  AppDriver app(folder);
  saveCheckpoint(app, "Before the move");
  assert(app.shows("Saved the checkpoint"));
  assert(app.shows("Before the move"));
  setCountOf(app, "10k", 5);
  app.press("/22k");
  app.press(KeyType::Enter);
  app.press(KeyType::Delete);
  app.press(KeyType::Enter);
  assert(!folder.count("r22").has_value());
  app.press("2n");
  app.press("Drawers");
  app.press(KeyType::Enter);
  const auto racks = folder.load().racks().size();

  openCheckpoint(app);
  app.press("b");
  assert(app.shows("Go back to \"Before the move\"?"));
  assert(app.shows("2 parts, 1 rack"));
  assert(app.shows("5 to 20"));
  assert(app.shows("comes back"));
  assert(app.shows("will be gone"));
  app.press(KeyType::Enter);
  assert(folder.count("r10") == 5);
  app.press("x");
  openCheckpoint(app);
  app.press("by");
  assert(folder.count("r10") == 20);
  assert(folder.count("r22") == 9);
  assert(folder.load().racks().size() == racks - 1);
  app.press("u");
  assert(folder.count("r10") == 5);
  assert(!folder.count("r22").has_value());
}

void testACheckpointNeedsAName() {
  AppFolder folder("checkpoint-name");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  saveCheckpoint(app, "  ");
  assert(app.shows("Type a name first"));
  app.press(KeyType::Escape);
  assert(!app.shows("Checkpoint"));
}

void testNothingHasChangedSinceTheCheckpoint() {
  AppFolder folder("checkpoint-same");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  saveCheckpoint(app, "Now");
  openCheckpoint(app);
  app.press("b");
  assert(app.shows("Everything is like that already"));
  assert(folder.count("r10") == 20);
}

void testGoesBackToHowEverythingWasThen() {
  AppFolder folder("checkpoint-then");
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9)});
  AppDriver app(folder);
  setCountOf(app, "10k", 5);
  setCountOf(app, "22k", 3);
  app.press("4/10k");
  app.press(KeyType::Enter);
  app.action("Go back to how everything was then");
  assert(app.shows("3 to 9"));
  app.press("y");
  assert(folder.count("r10") == 5);
  assert(folder.count("r22") == 9);
}

// The pieces of the delivery are gone from the stock, so the project waits for them again.
void testACheckpointOpensTheOrderAgain() {
  AppFolder folder("checkpoint-order");
  folder.save({stockPart("res", "Resistor 10k", 1, "RES-10K")});
  Project project;
  project.confirm(folder, "10K", "res");
  project.order("10K", "RES-10K", 100);
  project.save(folder);
  AppDriver app(folder);
  saveCheckpoint(app, "Before the bag");
  openStep(app, Step::Receive);
  app.press("fy");
  assert(folder.count("res") == 101);
  assert(!orderOnDisk(folder, "10K").has_value());
  openCheckpoint(app);
  app.press("by");
  assert(folder.count("res") == 1);
  assert(orderOnDisk(folder, "10K") == 100);
}

// The change before the checkpoint wasn't on the disk yet, so both are saved together.
void testACheckpointWithAChangeIsListed() {
  AppFolder folder("checkpoint-change");
  folder.save({resistor("r10", "10k", 20)});
  AppDriver app(folder);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    setCountOf(app, "10k", 5);
    assert(faults.happened());
  }
  saveCheckpoint(app, "With it");
  assert(folder.count("r10") == 5);
  app.press("4/With it");
  app.press(KeyType::Enter, 2);
  app.press("b");
  assert(app.shows("Everything is like that already"));
}

// The last count isn't saved, so going back to the checkpoint would drop it without a word.
void testGoingBackWaitsForWhatIsNotSaved() {
  AppFolder folder("checkpoint-unsaved");
  folder.save({resistor("r10", "10k", 20), resistor("r22", "22k", 9)});
  AppDriver app(folder);
  saveCheckpoint(app, "Start");
  setCountOf(app, "10k", 5);
  setCountOf(app, "22k", 3);
  openCheckpoint(app);
  app.press("b");
  assert(app.shows("3 to 9"));
  app.press("x");
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    setCountOf(app, "10k", 4);
    assert(faults.happened());
  }
  openCheckpoint(app);
  app.press("by");
  assert(!app.shows("Everything went back"));
  assert(folder.count("r22") == 3);
}

}  // namespace

void inventatory_test::registerAppCheckpointTests(TestList& tests) {
  tests.add("app", "GoesBackToACheckpoint", testGoesBackToACheckpoint);
  tests.add("app", "ACheckpointNeedsAName", testACheckpointNeedsAName);
  tests.add("app", "NothingHasChangedSinceTheCheckpoint", testNothingHasChangedSinceTheCheckpoint);
  tests.add("app", "GoesBackToHowEverythingWasThen", testGoesBackToHowEverythingWasThen);
  tests.add("app", "ACheckpointOpensTheOrderAgain", testACheckpointOpensTheOrderAgain);
  tests.add("app", "ACheckpointWithAChangeIsListed", testACheckpointWithAChangeIsListed);
  tests.add("app", "GoingBackWaitsForWhatIsNotSaved", testGoingBackWaitsForWhatIsNotSaved);
}
