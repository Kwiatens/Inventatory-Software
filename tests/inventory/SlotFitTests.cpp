// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// How many pieces fit into a slot, and the extra slots that a large count gets.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/TestRegistry.h"

#include "core/inventory/Inventory.h"
#include "core/inventory/InventoryMerge.h"
#include "core/racks/SlotFit.h"

#include <filesystem>
#include <string>
#include <vector>

using namespace inventatory;
using namespace std;

namespace {

InventoryItem resistor(const string& id, int quantity, vector<Parameter> parameters) {
  InventoryItem item;
  item.id = id;
  item.partName = "Resistor " + id;
  item.category = "Resistors";
  item.quantity = quantity;
  item.parameters = move(parameters);
  return item;
}

InventoryItem chip0603(const string& id, int quantity) {
  return resistor(id, quantity, {{"Package / Case", "0603 (1608 Metric)"}, {"Mounting Type", "Surface Mount"}});
}

InventatoryRack printedRack() {
  InventatoryRack rack;
  rack.code = "R1";
  return rack;
}

void testSizeComesFromTheStoreOrTheCaseName() {
  const auto stated = partSize(resistor("stated", 1,
                                        {{"Size / Dimension", "0.063\" L x 0.031\" W (1.60mm x 0.80mm)"},
                                         {"Height - Seated (Max)", "0.022\" (0.55mm)"}}));
  assert(stated && stated->length == 1.6 && stated->width == 0.8 && stated->height == 0.55);
  for (const char* name : {"8-SOIC", "SOIC-8", "8-SOIC (0.154\", 3.90mm Width)"}) {
    const auto size = partSize(resistor("ic", 1, {{"Supplier Device Package", name}}));
    assert(size && size->length == 4.9);
  }
  const auto sot = partSize(resistor("sot", 1, {{"Package / Case", "TO-236-3, SC-59, SOT-23-3"}}));
  assert(sot && sot->length == 2.9);
  assert(!partSize(resistor("none", 1, {{"Package / Case", "Module"}})));
  // With legs the store's height is only the part above the board, so it isn't used.
  assert(!partSize(resistor("tht", 1,
                            {{"Mounting Type", "Through Hole"},
                             {"Size / Dimension", "0.094\" Dia x 0.248\" L (2.40mm x 6.30mm)"},
                             {"Height", "2.40mm"}})));
}

void testAPartFitsWhenItGetsThroughTheOpening() {
  assert(fitsInSlot(chip0603("a", 1), printedRack()));
  assert(!fitsInSlot(resistor("long", 1, {{"Package", "DIP-28"}}), printedRack()));
  assert(!fitsInSlot(resistor("wide", 1, {{"Package", "TO-247-3"}}), printedRack()));
  assert(fitsInSlot(resistor("unknown", 1, {}), printedRack()));

  InventatoryRack organizer;
  organizer.code = "Red case";
  assert(fitsInSlot(resistor("long", 1, {{"Package", "DIP-28"}}), organizer));  // no size typed
  organizer.slotWidth = 40;
  organizer.slotDepth = 10;
  organizer.slotHeight = 10;
  assert(fitsInSlot(resistor("long", 1, {{"Package", "DIP-28"}}), organizer));
  organizer.slotWidth = 30;
  assert(!fitsInSlot(resistor("long", 1, {{"Package", "DIP-28"}}), organizer));
}

void testTheEstimateAndTheUsersOwnLimit() {
  auto item = chip0603("a", 1);
  const int estimate = piecesPerSlot(item, printedRack());
  assert(estimate > 2000 && estimate < 3500);
  item.perSlot = 100;
  assert(piecesPerSlot(item, printedRack()) == 100);
  assert(piecesPerSlot(resistor("unknown", 1, {}), printedRack()) == 0);
}

vector<string> slotsOf(const InventoryStore& store, const InventoryItem& item) {
  vector<string> slots;
  if (!item.rackId.empty()) slots.push_back(rackLocation(item, store.racks()));
  for (const auto& held : item.moreSlots) {
    auto one = item;
    one.rackId = held.rackId;
    one.rackSlot = held.slot;
    slots.push_back(rackLocation(one, store.racks()));
  }
  return slots;
}

void testALargeCountTakesMoreSlotsAndGivesThemBack() {
  InventoryStore store;
  store.items() = {chip0603("a", 100), chip0603("b", 10)};
  for (auto& item : store.items()) item.parameters.push_back({"Resistance", "10k"});
  reconcileRackAssignments(store);
  auto& first = store.items()[0];
  assert(slotsOf(store, first) == vector<string>{"R1-A1"});

  first.perSlot = 40;
  assert(reconcileRackAssignments(store));
  // The other part keeps its slot, and the extra ones come after it.
  assert((slotsOf(store, first) == vector<string>{"R1-A1", "R1-A3", "R1-A4"}));
  assert(slotsOf(store, store.items()[1]) == vector<string>{"R1-A2"});
  assert(itemAtRackSlot(store, first.rackId, "a4") == &first);
  assert(rackOccupiedSlotCount(store, store.racks()[0]) == 4);
  assert(!reconcileRackAssignments(store));  // nothing moves on the next pass

  first.quantity = 80;  // the last slot is the first one to be empty
  assert(reconcileRackAssignments(store));
  assert((slotsOf(store, first) == vector<string>{"R1-A1", "R1-A3"}));
  first.quantity = 0;
  reconcileRackAssignments(store);
  assert(slotsOf(store, first) == vector<string>{"R1-A1"});

  first.quantity = 100000;  // it is hardly kept loose, and doesn't take over the rack
  reconcileRackAssignments(store);
  assert(slotsOf(store, first).size() == 5);
  unassignItemFromRack(first);
  assert(first.moreSlots.empty());
}

void testAnExtraSlotNeverTakesAnothersPlace() {
  InventoryStore store;
  store.items() = {chip0603("a", 50), chip0603("b", 10)};
  reconcileRackAssignments(store);
  auto& first = store.items()[0];
  auto& second = store.items()[1];
  first.perSlot = 40;
  first.moreSlots = {{second.rackId, second.rackSlot}};  // as a merge of two changes could leave it
  reconcileRackAssignments(store);
  assert(slotsOf(store, second) == vector<string>{"R1-A2"});
  assert((slotsOf(store, first) == vector<string>{"R1-A1", "R1-A3"}));

  // Typed as the place of another part, a later slot counts as taken too.
  StorageChoice choice;
  string refusal;
  assert(!resolveStorageInput(store, second, "R1 A3", choice, refusal));

  // A part moved onto its own second slot doesn't hold that slot twice.
  string error;
  assert(moveItemToRackSlot(store, first, store.racks()[0], "A3", error));
  reconcileRackAssignments(store);
  assert((slotsOf(store, first) == vector<string>{"R1-A3", "R1-A1"}) ||
         (slotsOf(store, first) == vector<string>{"R1-A3", "R1-A4"}));
}

void testAnOldFileGetsNoTubesUntilPiecesAreAdded() {
  InventoryStore store;
  store.items() = {chip0603("a", 100)};
  reconcileRackAssignments(store);
  auto& part = store.items()[0];
  part.quantity = 6000;  // as a file from before tubes has it: everything in one slot
  const InventoryStore asStored = store;
  assert(!reconcileRackAssignments(store, &asStored));
  assert(part.moreSlots.empty());
  part.quantity = 6001;
  assert(reconcileRackAssignments(store, &asStored));
  assert(part.moreSlots.size() == 2);

  // A first slot moved to an organizer leaves the other tubes where they are.
  InventatoryRack organizer = printedRack();
  organizer.id = "case";
  organizer.code = "Red case";
  store.racks().push_back(organizer);
  const InventoryStore withTubes = store;
  const auto tubes = part.moreSlots;
  string error;
  assert(moveItemToRackSlot(store, part, store.racks().back(), "A1", error));
  reconcileRackAssignments(store, &withTubes);
  assert(part.moreSlots == tubes);
}

void testAnImportStaysOutOfALaterSlot() {
  InventoryStore base;
  base.items() = {chip0603("a", 10)};
  reconcileRackAssignments(base);
  auto staged = base;
  auto added = chip0603("b", 10);
  added.rackId = base.items()[0].rackId;
  added.rackSlot = "A2";
  added.rackAssignment = RackAssignmentMode::Manual;
  staged.items().push_back(added);
  // While the import was reviewed, the first part got a second tube in that slot.
  auto current = base;
  current.items()[0].moreSlots = {{added.rackId, "A2"}};
  vector<string> notices;
  const auto merged = mergeInventoryChanges(base, staged, current, QuantityMerge::ApplyDelta, &notices);
  assert(merged.items().size() == 2);
  assert(merged.items()[1].rackSlot.empty() && merged.items()[0].moreSlots.size() == 1);
}

void testAThroughHolePartGetsASlotOnlyWhenItIsKnownToFit() {
  InventoryStore store;
  store.items() = {
      resistor("small", 5, {{"Package", "TO-92"}, {"Mounting Type", "Through Hole"}}),
      resistor("unknown", 5, {{"Mounting Type", "Through Hole"}}),
  };
  InventoryItem chip;
  chip.id = "big-chip";
  chip.partName = "Microcontroller";
  chip.category = "Integrated Circuits";
  chip.parameters = {{"Package / Case", "28-DIP (0.300\", 7.62mm)"}, {"Supplier Device Package", "28-PDIP"}};
  store.items().push_back(chip);
  reconcileRackAssignments(store);
  assert(!store.items()[0].rackId.empty());
  assert(store.items()[1].rackId.empty());
  assert(store.items()[2].rackId.empty() && store.items()[2].rackAssignment == RackAssignmentMode::Unassigned);
}

void testExtraSlotsAreSavedAndOldRecordsStayTheSame() {
  const auto path = inventatory_test::testTempRoot() / "slot-fit.db";
  InventoryStore store;
  store.items() = {chip0603("a", 100)};
  store.items()[0].perSlot = 40;
  reconcileRackAssignments(store);
  store.racks()[0].slotWidth = 12;
  ensureInventoryIdentifiers(store.items());  // loading would add what is missing
  assert(store.save(path));
  InventoryStore loaded;
  assert(loaded.load(path));
  assert(loaded.items()[0].perSlot == 40 && loaded.items()[0].moreSlots == store.items()[0].moreSlots);
  assert(loaded.racks()[0].slotWidth == 12);
  assert(sameItemFields(loaded.items()[0], store.items()[0]) && sameRackRecord(loaded.racks()[0], store.racks()[0]));

  InventoryItem parsed;
  assert(deserializeItemStrict(serializeItem(store.items()[0]), parsed));
  assert(sameItemFields(parsed, store.items()[0]));
  auto plain = chip0603("plain", 1);
  const auto record = serializeItem(plain);
  plain.perSlot = 5;
  assert(serializeItem(plain) != record && serializeItem(plain).rfind(record, 0) == 0);
}

}  // namespace

void inventatory_test::registerSlotFitTests(TestList& tests) {
  tests.add("inventory", "SizeComesFromTheStoreOrTheCaseName", testSizeComesFromTheStoreOrTheCaseName);
  tests.add("inventory", "APartFitsWhenItGetsThroughTheOpening", testAPartFitsWhenItGetsThroughTheOpening);
  tests.add("inventory", "TheEstimateAndTheUsersOwnLimit", testTheEstimateAndTheUsersOwnLimit);
  tests.add("inventory", "ALargeCountTakesMoreSlotsAndGivesThemBack", testALargeCountTakesMoreSlotsAndGivesThemBack);
  tests.add("inventory", "AnExtraSlotNeverTakesAnothersPlace", testAnExtraSlotNeverTakesAnothersPlace);
  tests.add("inventory", "AnOldFileGetsNoTubesUntilPiecesAreAdded", testAnOldFileGetsNoTubesUntilPiecesAreAdded);
  tests.add("inventory", "AnImportStaysOutOfALaterSlot", testAnImportStaysOutOfALaterSlot);
  tests.add("inventory", "AThroughHolePartGetsASlotOnlyWhenItIsKnownToFit",
            testAThroughHolePartGetsASlotOnlyWhenItIsKnownToFit);
  tests.add("inventory", "ExtraSlotsAreSavedAndOldRecordsStayTheSame", testExtraSlotsAreSavedAndOldRecordsStayTheSame);
}
