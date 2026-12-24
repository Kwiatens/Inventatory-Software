// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Racks, slots and other places.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include "core/inventory/Inventory.h"
#include "core/racks/StorageGridLayout.h"
#include "ui/shared/AppUiShared.h"
#include "ui/shared/UiFocus.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// One Storage field: rack slots, organizer slots, named places, AUTO and blank.
void testStorageGridFillsThenScrolls() {
  const auto request = [](int letters, int numbers, int width, int height, vector<pair<int, int>> focus, int scroll = 0) {
    StorageGridRequest value;
    value.letters = letters;
    value.numbers = numbers;
    value.width = width;
    value.height = height;
    value.focus = move(focus);
    value.scroll = scroll;
    return value;
  };
  // A 5x5 rack on a 100x30 terminal keeps its three-line, seven-column cells.
  auto fit = fitStorageGrid(request(5, 5, 39, 21, {{0, 0}}));
  assert(fit.cellHeight == 3);
  assert(fit.cellWidth == 7);
  assert(!fit.windowed());
  // 5 rows x 7 columns on a tall screen: the rows share the whole height, so no more than a divider's worth
  // of lines is left under the grid.
  fit = fitStorageGrid(request(7, 5, 120, 41, {{0, 0}}));
  assert(!fit.windowed());
  assert(fit.numberCount == 5);
  assert(fit.cellHeight == 7);
  assert(41 - fit.usedHeight() < fit.numberCount);
  // 7 rows on a 100x30 terminal do not fit at three lines each: they scroll between two bars around the cursor.
  fit = fitStorageGrid(request(5, 7, 39, 21, {{2, 6}}));
  assert(fit.scrollBars);
  assert(fit.numberCount == 5);
  assert(fit.rowsAbove() == 2);
  assert(fit.rowsBelow() == 0);
  assert(fit.usedHeight() <= 21);
  assert(fit.cellHeight == 3);
  // 10 letters do not fit at 100 columns: readable columns around the cursor, letters marked as hidden.
  fit = fitStorageGrid(request(10, 4, 39, 21, {{9, 0}}));
  assert(fit.letterCount == 4);
  assert(fit.letterStart == 6);
  assert(fit.hiddenLeft());
  assert(!fit.hiddenRight());
  // Every pick of a stop stays on the map when the rows fit.
  fit = fitStorageGrid(request(5, 7, 39, 31, {{0, 0}, {2, 3}, {4, 6}}));
  assert(fit.hiddenFocus.empty());
  assert(!fit.scrollBars);
  // Picks too far apart: the first stays in view and the others are reported, never silently dropped.
  fit = fitStorageGrid(request(10, 10, 39, 21, {{0, 0}, {0, 9}}));
  assert(fit.numberStart == 0);
  assert(fit.hiddenFocus.size() == 1);
  assert(fit.hiddenFocus.front().second == 9);
  // Scrolling by hand moves the window and stops at the last row.
  fit = fitStorageGrid(request(10, 10, 39, 21, {{0, 0}, {0, 9}}, 99));
  assert(fit.rowsBelow() == 0);
  assert(fit.hiddenFocus.size() == 1);
  assert(fit.hiddenFocus.front().second == 0);
  // An empty grid has nothing to draw.
  fit = fitStorageGrid(request(0, 5, 39, 21, {}));
  assert(fit.letterCount == 0);
  assert(fit.numberCount == 0);
}

void testStorageFieldResolvesSlotsPlacesAndOrganizers() {
  InventoryStore store;
  InventatoryRack rack;
  rack.id = "storage-rack";
  rack.code = "R1";
  rack.componentType = "Resistors";
  store.racks().push_back(rack);

  string error;
  assert(!createOrganizer(store, "R7", 3, 4, error));
  assert(error.find("racks") != string::npos);
  assert(!createOrganizer(store, "Red case", 0, 4, error));
  assert(!createOrganizer(store, "Red case", 3, 11, error));
  assert(!createOrganizer(store, "Red case", 11, 3, error));
  assert(createOrganizer(store, "Red case", 3, 8, error));
  assert(!createOrganizer(store, "red CASE", 2, 2, error));
  assert(error.find("already exists") != string::npos);
  const auto& organizer = store.racks().back();
  assert(isOrganizer(organizer));
  assert(!isOrganizer(store.racks().front()));
  assert(storageGridRows(organizer) == 3);
  assert(storageGridColumns(organizer) == 8);
  assert(storageHasSlot(organizer, "C8"));
  assert(!storageHasSlot(organizer, "D1"));
  assert(!storageHasSlot(store.racks().front(), "A6"));

  InventoryItem strings;
  strings.id = "storage-strings";
  strings.partName = "Guitar strings 10-46";
  strings.location = "Guitar shelf";
  store.items().push_back(strings);
  InventoryItem inbox;
  inbox.id = "storage-inbox";
  inbox.partName = "Scanned part";
  inbox.location = "Scan Inbox";
  store.items().push_back(inbox);

  InventoryItem part;
  part.id = "storage-part";
  part.partName = "M3 washers";
  StorageChoice choice;

  // A storage name alone takes the first free slot; a slot after a dash is checked.
  assert(resolveStorageInput(store, part, "red case", choice, error));
  assert(choice.kind == StorageChoice::Kind::Slot);
  assert(choice.display == "Red case-A1");
  assert(choice.pickedFreeSlot);
  applyStorageChoice(part, choice);
  store.items().push_back(part);
  assert(storageLocation(store.items().back(), store.racks()) == "Red case-A1");
  assert(part.rackAssignment == RackAssignmentMode::Manual);

  InventoryItem nuts;
  nuts.id = "storage-nuts";
  assert(resolveStorageInput(store, nuts, "Red case", choice, error));
  assert(choice.display == "Red case-A2");
  assert(!resolveStorageInput(store, nuts, "Red case-a1", choice, error));
  assert(error.find("already holds") != string::npos);
  assert(!resolveStorageInput(store, nuts, "Red case-D1", choice, error));
  assert(error.find("no slot D1") != string::npos);
  assert(resolveStorageInput(store, nuts, "Red case-c8", choice, error));
  assert(choice.display == "Red case-C8");
  assert(!choice.pickedFreeSlot);
  // The part being edited never blocks its own slot.
  assert(resolveStorageInput(store, store.items().back(), "Red case", choice, error));
  assert(choice.display == "Red case-A1");
  assert(!choice.pickedFreeSlot);
  assert(resolveStorageInput(store, nuts, "R1-B2", choice, error));
  assert(choice.display == "R1-B2");
  assert(!resolveStorageInput(store, nuts, "R9-A1", choice, error));
  assert(error.find("does not exist") != string::npos);
  // A space works like the dash, and a rack slot may be written together with its rack.
  assert(resolveStorageInput(store, nuts, "R1 B3", choice, error));
  assert(choice.display == "R1-B3");
  assert(resolveStorageInput(store, nuts, "r1b4", choice, error));
  assert(choice.display == "R1-B4");
  assert(resolveStorageInput(store, nuts, "Red case c7", choice, error));
  assert(choice.display == "Red case-C7");
  assert(!resolveStorageInput(store, nuts, "R10 A2", choice, error));
  assert(error == "Rack R10 does not exist");
  assert(!resolveStorageInput(store, nuts, "r10a2", choice, error));
  assert(error == "Rack R10 does not exist");
  string name;
  string slot;
  assert(splitTrailingSlot("Tray2 a2", name, slot));
  assert(name == "Tray2");
  assert(slot == "A2");
  assert(splitTrailingSlot("Blue box-C10", name, slot));
  assert(name == "Blue box");
  assert(slot == "C10");
  assert(!splitTrailingSlot("Drawer 2", name, slot));
  assert(!splitTrailingSlot("A2", name, slot));
  // A place whose last word is not a slot of an existing storage stays a place.
  assert(resolveStorageInput(store, nuts, "Drawer 2", choice, error));
  assert(choice.kind == StorageChoice::Kind::Place);

  // Any other text is a place; an existing one keeps its spelling.
  assert(resolveStorageInput(store, nuts, "guitar SHELF", choice, error));
  assert(choice.kind == StorageChoice::Kind::Place);
  assert(choice.place == "Guitar shelf");
  assert(!choice.newPlace);
  assert(resolveStorageInput(store, nuts, "  Drawer 2 ", choice, error));
  assert(choice.place == "Drawer 2");
  assert(choice.newPlace);
  applyStorageChoice(nuts, choice);
  assert(nuts.location == "Drawer 2");
  assert(nuts.rackId.empty());
  assert(nuts.rackAssignment == RackAssignmentMode::Unassigned);
  assert(storageLocation(nuts, store.racks()) == "Drawer 2");

  assert(resolveStorageInput(store, nuts, "auto", choice, error));
  applyStorageChoice(nuts, choice);
  assert(nuts.rackAssignment == RackAssignmentMode::Automatic);
  assert(nuts.location.empty());
  assert(resolveStorageInput(store, nuts, "", choice, error));
  applyStorageChoice(nuts, choice);
  assert(nuts.rackAssignment == RackAssignmentMode::Unassigned);
  assert(storageLocation(nuts, store.racks()).empty());

  // Inboxes are not places to offer; organizers come first.
  assert(storageLocation(store.items()[1], store.racks()).empty());
  const auto all = storageSuggestions(store, "", 10);
  assert(all == vector<string>{"Red case", "Guitar shelf", "R1"});
  assert(storageSuggestions(store, "shelf", 10) == vector<string>{"Guitar shelf"});
  const auto free = freeStorageSlots(store, "red case", nullptr, 3);
  assert(free == vector<string>{"A2", "A3", "A4"});

  // An organizer given a part type is filled before the numbered racks; one without stays manual.
  store.racks().back().componentType = "Resistors";
  InventoryItem resistor;
  resistor.id = "storage-resistor";
  resistor.partName = "10k";
  resistor.category = "Resistors";
  resistor.parameters = {{"Package", "0603"}};
  store.items().push_back(resistor);
  reconcileRackAssignment(store, store.items().back());
  assert(storageLocation(store.items().back(), store.racks()) == "Red case-A2");

  // Sizes are typed as on screen: rows (numbers) x columns (letters).
  int letters = 0;
  int numbers = 0;
  assert(parseOrganizerSize("4x6", letters, numbers));
  assert(letters == 6);
  assert(numbers == 4);
  assert(parseOrganizerSize(" 10 X 10 ", letters, numbers));
  assert(letters == 10);
  assert(numbers == 10);
  assert(!parseOrganizerSize("4x11", letters, numbers));
  assert(!parseOrganizerSize("11x4", letters, numbers));
  assert(!parseOrganizerSize("0x6", letters, numbers));
  assert(!parseOrganizerSize("4by6", letters, numbers));
  assert(!parseOrganizerSize("x6", letters, numbers));

  // Hand-added parts with no vendor are complete once named, and never "unsynced".
  InventoryItem manual;
  manual.partName = "Guitar strings";
  manual.syncStatus = "needs_metadata";
  assert(!manual.hasMissingMetadata());
  assert(!needsVendorSync(manual));
  manual.partName.clear();
  assert(manual.hasMissingMetadata());
}

void testRackAssignmentAndSlots() {
  InventoryStore rackStore;
  for (int index = 0; index < 26; ++index) {
    InventoryItem resistor;
    resistor.id = "rack-resistor-" + to_string(index);
    resistor.partName = to_string(index) + "k resistor";
    resistor.category = "Resistors";
    resistor.parameters = {{"Package", "0603"}};
    rackStore.items().push_back(resistor);
  }
  assert(reconcileRackAssignments(rackStore));
  assert(rackStore.racks().size() == 2);
  assert(rackStore.racks()[0].code == "R1");
  assert(rackLocation(rackStore.items()[0], rackStore.racks()) == "R1-A1");
  assert(rackLocation(rackStore.items()[24], rackStore.racks()) == "R1-E5");
  assert(rackLocation(rackStore.items()[25], rackStore.racks()) == "R2-A1");

  InventoryItem capacitor;
  capacitor.id = "rack-capacitor";
  capacitor.partName = "1uF capacitor";
  capacitor.category = "Capacitors";
  capacitor.parameters = {{"Package", "0805"}};
  rackStore.items().push_back(capacitor);
  reconcileRackAssignment(rackStore, rackStore.items().back());
  assert(rackStore.racks().size() == 3);
  assert(rackLocation(rackStore.items().back(), rackStore.racks()) == "R3-A1");
  assert(rackOccupiedSlotCount(rackStore, rackStore.racks()[0]) == 25);
  assert(rackOccupiedSlotCount(rackStore, rackStore.racks()[1]) == 1);
  assert(itemAtRackSlot(rackStore, rackStore.racks()[0].id, "A1") == &rackStore.items()[0]);
  assert(itemAtRackSlot(rackStore, rackStore.racks()[0].id, "E5") == &rackStore.items()[24]);
  assert(itemAtRackSlot(rackStore, rackStore.racks()[0].id, "B5") == &rackStore.items()[9]);
  assert(itemAtRackSlot(rackStore, rackStore.racks()[1].id, "E5") == nullptr);
  assert(rackSlotLabel(0, 0) == "A1");
  assert(rackSlotLabel(4, 4) == "E5");
  assert(rackSlotLabel(5, 0) == "F1");  // organizers go past E5
  assert(rackSlotLabel(9, 9) == "J10");
  assert(rackSlotLabel(10, 0).empty());
  assert(rackSlotLabel(0, 10).empty());

  string moveError;
  assert(!moveItemToRackSlot(rackStore, rackStore.items()[0], rackStore.racks()[0], "A2", moveError));
  assert(moveError.find("occupied") != string::npos);
  assert(moveItemToRackSlot(rackStore, rackStore.items()[0], rackStore.racks()[1], "E5", moveError));
  assert(rackStore.items()[0].rackAssignment == RackAssignmentMode::Manual);
  assert(rackLocation(rackStore.items()[0], rackStore.racks()) == "R2-E5");
  assert(itemAtRackSlot(rackStore, rackStore.racks()[1].id, "E5") == &rackStore.items()[0]);
  assert(rackOccupiedSlotCount(rackStore, rackStore.racks()[0]) == 24);
  assert(rackOccupiedSlotCount(rackStore, rackStore.racks()[1]) == 2);
  assert(unassignItemFromRack(rackStore.items()[0]));
  reconcileRackAssignment(rackStore, rackStore.items()[0]);
  assert(rackStore.items()[0].rackAssignment == RackAssignmentMode::Unassigned);
  assert(rackLocation(rackStore.items()[0], rackStore.racks()).empty());
  restoreAutomaticRackAssignment(rackStore, rackStore.items()[0]);
  assert(rackStore.items()[0].rackAssignment == RackAssignmentMode::Manual);
  assert(rackLocation(rackStore.items()[0], rackStore.racks()) == "R1-A1");
  rackStore.items()[0].category = "Capacitors";
  reconcileRackAssignment(rackStore, rackStore.items()[0]);
  assert(rackLocation(rackStore.items()[0], rackStore.racks()) == "R1-A1");

  InventoryItem module;
  module.id = "rack-module";
  module.partName = "ESP32-S3 Module";
  module.category = "MCUs";
  module.parameters = {{"Package", "Module"}};
  rackStore.items().push_back(module);
  reconcileRackAssignment(rackStore, rackStore.items().back());
  assert(rackStore.items().back().rackAssignment == RackAssignmentMode::Unassigned);
  assert(rackLocation(rackStore.items().back(), rackStore.racks()).empty());

  InventoryItem radialCapacitor;
  radialCapacitor.id = "rack-radial-capacitor";
  radialCapacitor.partName = "Aluminum electrolytic capacitor";
  radialCapacitor.category = "Capacitors";
  radialCapacitor.parameters = {{"Package / Case", "Radial, Can"}, {"Mounting Type", "Through Hole"}};
  rackStore.items().push_back(radialCapacitor);
  reconcileRackAssignment(rackStore, rackStore.items().back());
  assert(rackStore.items().back().rackAssignment == RackAssignmentMode::Unassigned);
  assert(rackLocation(rackStore.items().back(), rackStore.racks()).empty());

  InventoryItem powerMosfet;
  powerMosfet.id = "rack-power-mosfet";
  powerMosfet.partName = "Power MOSFET";
  powerMosfet.category = "MOSFETs";
  powerMosfet.parameters = {{"Package / Case", "TO-263-3, D2PAK"}};
  rackStore.items().push_back(powerMosfet);
  reconcileRackAssignment(rackStore, rackStore.items().back());
  assert(rackStore.items().back().rackAssignment == RackAssignmentMode::Manual);
  assert(rackStore.racks().size() == 4);
  assert(rackStore.racks()[3].componentType == "Transistors");
  assert(rackLocation(rackStore.items().back(), rackStore.racks()) == "R4-A1");

  InventoryItem compactMosfet;
  compactMosfet.id = "rack-compact-mosfet";
  compactMosfet.partName = "Small MOSFET";
  compactMosfet.category = "MOSFETs";
  compactMosfet.parameters = {{"Package / Case", "SOT-23"}};
  rackStore.items().push_back(compactMosfet);
  reconcileRackAssignment(rackStore, rackStore.items().back());
  assert(rackLocation(rackStore.items().back(), rackStore.racks()) == "R4-A2");

  {
    InventoryStore autoStore;
    InventoryItem buckIc;
    buckIc.id = "rack-buck-ic";
    buckIc.partName = "Buck converter";
    buckIc.category = "Integrated Circuits";
    buckIc.notes = "Integrated circuit with diode clamp.";
    buckIc.parameters = {{"Package / Case", "QFN-16"}, {"Function", "DC-DC converter"}};
    autoStore.items().push_back(buckIc);
    reconcileRackAssignment(autoStore, autoStore.items().back());
    assert(autoStore.racks().size() == 1);
    assert(autoStore.racks()[0].componentType == "Integrated Circuits");
    assert(rackLocation(autoStore.items().back(), autoStore.racks()) == "R1-A1");
  }

  {
    InventoryStore autoStore;
    InventoryItem fuse;
    fuse.id = "rack-fuse";
    fuse.partName = "Resettable fuse";
    fuse.category = "Fuses";
    fuse.parameters = {{"Package / Case", "1206"}};
    autoStore.items().push_back(fuse);
    reconcileRackAssignment(autoStore, autoStore.items().back());
    assert(autoStore.racks().size() == 1);
    assert(autoStore.racks()[0].componentType == "Fuses");
    assert(rackLocation(autoStore.items().back(), autoStore.racks()) == "R1-A1");
  }

  {
    InventoryStore autoStore;
    InventoryItem connector;
    connector.id = "rack-connector";
    connector.partName = "Board connector";
    connector.category = "Connectors";
    connector.parameters = {{"Package / Case", "Through Hole"}};
    autoStore.items().push_back(connector);
    reconcileRackAssignment(autoStore, autoStore.items().back());
    assert(autoStore.racks().size() == 1);
    assert(autoStore.racks()[0].componentType == "Connectors");
    assert(rackLocation(autoStore.items().back(), autoStore.racks()) == "R1-A1");
  }

  {
    InventoryStore normalizedStore;
    InventatoryRack normalizedRack;
    normalizedRack.id = "normalized-rack";
    normalizedRack.code = "R9";
    normalizedRack.componentType = "integrated-circuits";
    normalizedStore.racks().push_back(normalizedRack);
    InventoryItem normalizedIc;
    normalizedIc.id = "normalized-ic";
    normalizedIc.partName = "Buck regulator";
    normalizedIc.category = "Integrated Circuits";
    normalizedIc.parameters = {{"Package / Case", "QFN-16"}};
    normalizedStore.items().push_back(normalizedIc);
    reconcileRackAssignment(normalizedStore, normalizedStore.items().back());
    assert(normalizedStore.racks().size() == 1);
    assert(rackLocation(normalizedStore.items().back(), normalizedStore.racks()) == "R9-A1");
  }

  string error;
  auto& manuallyPlaced = rackStore.items()[26];
  const auto rackTwo = find_if(rackStore.racks().begin(), rackStore.racks().end(),
                               [](const InventatoryRack& rack) { return rack.code == "R2"; });
  assert(rackTwo != rackStore.racks().end());
  assert(moveItemToRackSlot(rackStore, manuallyPlaced, *rackTwo, "E5", error));
  assert(manuallyPlaced.rackAssignment == RackAssignmentMode::Manual);
  assert(rackLocation(manuallyPlaced, rackStore.racks()) == "R2-E5");
  manuallyPlaced.category = "Integrated Circuits";
  manuallyPlaced.parameters = {{"Package", "QFN-16"}};
  reconcileRackAssignment(rackStore, manuallyPlaced);
  assert(rackLocation(manuallyPlaced, rackStore.racks()) == "R2-E5");

  assert(!moveItemToRackSlot(rackStore, manuallyPlaced, *rackTwo, "A1", error));
  assert(error.find("occupied") != string::npos);
  assert(!moveItemToRackSlot(rackStore, manuallyPlaced, *rackTwo, "Z9", error));
  assert(error.find("does not contain slot Z9") != string::npos);
  assert(!moveItemToRackSlot(rackStore, manuallyPlaced, *rackTwo, "9Z", error));
  assert(error.find("letter and a number") != string::npos);

  assert(unassignItemFromRack(manuallyPlaced));
  reconcileRackAssignment(rackStore, manuallyPlaced);
  assert(manuallyPlaced.rackAssignment == RackAssignmentMode::Unassigned);
  assert(rackLocation(manuallyPlaced, rackStore.racks()).empty());
  assert(restoreAutomaticRackAssignment(rackStore, manuallyPlaced));
  assert(manuallyPlaced.rackAssignment == RackAssignmentMode::Manual);
  assert(!rackLocation(manuallyPlaced, rackStore.racks()).empty());
  const auto automaticLocation = rackLocation(manuallyPlaced, rackStore.racks());
  assert(matchesQuery(manuallyPlaced, "rack:" + automaticLocation, rackStore.racks()));
  assert(matchesQuery(manuallyPlaced, automaticLocation, rackStore.racks()));
  const auto coreFields = detailCoreFields(manuallyPlaced, automaticLocation);
  assert(!coreFields.empty());
  assert(coreFields.front().value == automaticLocation);

  const auto tempPath = testTempRoot() / "inventatory-rack-roundtrip.db";
  assert(rackStore.save(tempPath));
  InventoryStore loadedRackStore;
  assert(loadedRackStore.load(tempPath));
  assert(loadedRackStore.racks().size() == rackStore.racks().size());
  const auto* loadedCapacitor = loadedRackStore.findById("rack-capacitor");
  assert(loadedCapacitor != nullptr);
  assert(!rackLocation(*loadedCapacitor, loadedRackStore.racks()).empty());
  filesystem::remove(tempPath);
}

void testBulkRackAllocationStaysFast() {
  // A large batch must allocate quickly and still fill racks in order, one slot per part.
  InventoryStore bulkStore;
  constexpr int kBulkParts = 2000;
  for (int index = 0; index < kBulkParts; ++index) {
    InventoryItem resistor;
    resistor.id = "bulk-resistor-" + to_string(index);
    resistor.partName = to_string(index) + "k resistor";
    resistor.category = "Resistors";
    resistor.parameters = {{"Package", "0603"}};
    bulkStore.items().push_back(resistor);
  }
  const auto bulkStarted = chrono::steady_clock::now();
  assert(reconcileRackAssignments(bulkStore));
  const auto bulkElapsed = chrono::steady_clock::now() - bulkStarted;
  assert(bulkElapsed < chrono::seconds(10));
  assert(bulkStore.racks().size() == static_cast<size_t>(kBulkParts / 25));
  set<string> bulkSlots;
  for (int index = 0; index < kBulkParts; ++index) {
    const auto& placed = bulkStore.items()[static_cast<size_t>(index)];
    assert(placed.rackAssignment == RackAssignmentMode::Manual);
    assert(placed.rackId == bulkStore.racks()[static_cast<size_t>(index / 25)].id);
    assert(placed.rackSlot == rackSlotLabel((index % 25) / 5, index % 5));
    assert(bulkSlots.insert(placed.rackId + "/" + placed.rackSlot).second);
  }
  // A second pass changes nothing, and freeing a slot makes the next part reuse it.
  assert(!reconcileRackAssignments(bulkStore));
  const auto freedRack = bulkStore.items()[7].rackId;
  const auto freedSlot = bulkStore.items()[7].rackSlot;
  assert(unassignItemFromRack(bulkStore.items()[7]));
  InventoryItem late;
  late.id = "bulk-late";
  late.partName = "late resistor";
  late.category = "Resistors";
  late.parameters = {{"Package", "0603"}};
  bulkStore.items().push_back(late);
  assert(reconcileRackAssignments(bulkStore));
  assert(bulkStore.items().back().rackId == freedRack);
  assert(bulkStore.items().back().rackSlot == freedSlot);
}

void testScanPlaceholderStaysPendingForRacking() {
  // A placeholder with no category stays Automatic, so enrichment can rack it.
  // A deliberate Unassigned is left untouched.
  InventoryStore scanStore;
  InventatoryRack resistorRack;
  resistorRack.id = "rack-scan-resistors";
  resistorRack.code = "R1";
  resistorRack.componentType = "Resistors";
  scanStore.racks().push_back(resistorRack);

  const auto created = resolveScanCode(scanStore, digiKeyBagCode("311-10KHRCT-ND", "RC0603FR-0710KL"));
  assert(created.created);
  auto* placeholder = scanStore.findById(created.itemId);
  assert(placeholder != nullptr);
  reconcileRackAssignment(scanStore, *placeholder);
  assert(placeholder->rackAssignment == RackAssignmentMode::Automatic);
  assert(placeholder->rackId.empty());

  placeholder->category = "Resistors";
  placeholder->partName = "RES 10K OHM 1% 1/10W 0603";
  placeholder->parameters = {{"Package / Case", "0603 (1608 Metric)"}, {"Mounting Type", "Surface Mount"}};
  assert(reconcileRackAssignments(scanStore));
  assert(placeholder->rackAssignment == RackAssignmentMode::Manual);
  assert(rackLocation(*placeholder, scanStore.racks()) == "R1-A1");

  // The user opted out of racking for another placeholder: enrichment must not override it.
  const auto second = resolveScanCode(scanStore, digiKeyBagCode("311-22KHRCT-ND", "RC0603FR-0722KL"));
  auto* optedOut = scanStore.findById(second.itemId);
  assert(optedOut != nullptr);
  unassignItemFromRack(*optedOut);
  optedOut->category = "Resistors";
  optedOut->partName = "RES 22K OHM 1% 1/10W 0603";
  optedOut->parameters = {{"Package / Case", "0603 (1608 Metric)"}, {"Mounting Type", "Surface Mount"}};
  reconcileRackAssignments(scanStore);
  assert(optedOut->rackAssignment == RackAssignmentMode::Unassigned);
  assert(optedOut->rackId.empty());
}

// Another program, or a restore of an older state, put two automatic parts into one slot.
void testTwoAutomaticPartsInOneSlotAreSeparated() {
  InventoryStore store;
  for (const char* id : {"first", "second"}) {
    InventoryItem item;
    item.id = item.partName = id;
    item.category = "Resistors";
    item.parameters = {{"Package", "0603"}};
    store.items().push_back(item);
  }
  reconcileRackAssignments(store);
  store.items()[1].rackId = store.items()[0].rackId;
  store.items()[1].rackSlot = store.items()[0].rackSlot;
  store.items()[1].rackAssignment = RackAssignmentMode::Automatic;
  reconcileRackAssignment(store, store.items()[1]);
  assert(!store.items()[1].rackSlot.empty());
  assert(store.items()[1].rackSlot != store.items()[0].rackSlot);
}

}  // namespace

void inventatory_test::registerStorageLocationTests(TestList& tests) {
  tests.add("inventory", "RackAssignmentAndSlots", testRackAssignmentAndSlots);
  tests.add("inventory", "StorageFieldResolvesSlotsPlacesAndOrganizers", testStorageFieldResolvesSlotsPlacesAndOrganizers);
  tests.add("inventory", "StorageGridFillsThenScrolls", testStorageGridFillsThenScrolls);
  tests.add("inventory", "BulkRackAllocationStaysFast", testBulkRackAllocationStaysFast);
  tests.add("inventory", "ScanPlaceholderStaysPendingForRacking", testScanPlaceholderStaysPendingForRacking);
  tests.add("inventory", "TwoAutomaticPartsInOneSlotAreSeparated", testTwoAutomaticPartsInOneSlotAreSeparated);
}
