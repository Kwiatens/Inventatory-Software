// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Merging parts, identifiers and scanned codes.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include "app/common/SupplierRefresh.h"
#include "app/workspace/WorkspaceContext.h"
#include "core/inventory/Inventory.h"
#include "core/inventory/InventoryInternals.h"
#include "core/inventory/InventoryMerge.h"
#include "core/inventory/VendorProvider.h"
#include "core/scanner/InventatoryScanProtocol.h"
#include "core/text/AsciiText.h"
#include "core/text/HexText.h"
#include "core/transfer/InventoryTransferPrivate.h"
#include "ui/pages/history/HistoryPagePrivate.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// Gives every field a value derived from `tag`, so a field that mergeEditedItem drops shows up.
void fillMergeTestItem(InventoryItem& item, const string& tag, int number) {
  item.partName = tag + " name";
  item.manufacturer = tag + " maker";
  item.category = tag + " category";
  item.quantity = 100 + number;
  item.reorderThreshold = 200 + number;
  item.location = tag + " location";
  item.tags = {tag + "-tag-a", tag + "-tag-b"};
  item.parameters = {{tag + "-param", tag + "-value"}};
  item.notes = tag + " notes";
  item.digikeyPartNumber = tag + "-dk";
  item.datasheetUrl = "https://example.test/" + tag + "/datasheet";
  item.productUrl = "https://example.test/" + tag + "/product";
  item.syncStatus = tag + "-sync";
  item.sku = tag + "-sku";
  item.lastUpdated = 1710000000 + number;
  item.inventatoryId = "Inventatory:RES-0" + to_string(1000 + number);
  item.createdAt = 1700000000 + number;
  item.machineCode = to_string(7000 + number);
  item.rackId = tag + "-rack";
  item.rackSlot = number % 2 == 0 ? "A1" : "B2";
  item.rackAssignment = number % 2 == 0 ? RackAssignmentMode::Manual : RackAssignmentMode::Unassigned;
  item.labelOverride = tag + " label";
  item.vendorMetadata.provider = tag + "-provider";
  item.vendorMetadata.providerProductNumber = tag + "-product-number";
  item.vendorMetadata.manufacturerPartNumber = tag + "-mpn";
  item.vendorMetadata.categoryId = tag + "-category-id";
  item.vendorMetadata.categoryPath = {tag + "-path-a", tag + "-path-b"};
  item.vendorMetadata.title = tag + " title";
  item.vendorMetadata.detailedDescription = tag + " description";
  item.vendorMetadata.parameters = {{tag + "-vparam", tag + "-vvalue"}};
  item.vendorMetadata.productUrl = "https://example.test/" + tag + "/vendor";
  item.vendorMetadata.locale = tag + "-locale";
}

bool anyNoticeContains(const vector<string>& notices, const string& needle) {
  return any_of(notices.begin(), notices.end(),
                [&needle](const string& notice) { return notice.find(needle) != string::npos; });
}

void testInventoryMerge() {
  // Edit form: the scanner changed quantity while the form was open.
  {
    const auto base = mergeTestItem("merge-a", "Resistor", 10);
    auto edited = base;
    edited.partName = "Resistor 10k";
    edited.notes = "checked";
    edited.lastUpdated = base.lastUpdated + 50;
    auto current = base;
    current.quantity = 14;
    current.lastUpdated = base.lastUpdated + 100;
    vector<string> notices;
    const auto merged = mergeEditedItem(base, edited, current, QuantityMerge::PreferEdited, &notices);
    assert(merged.id == "merge-a");
    assert(merged.partName == "Resistor 10k");
    assert(merged.notes == "checked");
    assert(merged.quantity == 14);  // the scanner's change survives a stale copy
    assert(merged.lastUpdated == base.lastUpdated + 100);
    assert(notices.empty());
  }
  // A manual rack slot chosen in the form that another part took meanwhile is released, not shared.
  {
    InventoryStore store;
    InventatoryRack rack;
    rack.id = "merge-rack";
    rack.code = "R1";
    rack.componentType = "Resistors";
    rack.rows = 2;
    rack.columns = 3;
    store.racks().push_back(rack);
    const auto base = mergeTestItem("merge-slot-a", "Resistor", 10);
    auto edited = base;
    edited.rackId = rack.id;
    edited.rackSlot = "A3";
    edited.rackAssignment = RackAssignmentMode::Manual;
    auto taker = mergeTestItem("merge-slot-b", "Scanned part", 1);
    taker.rackId = rack.id;
    taker.rackSlot = "a3";
    taker.rackAssignment = RackAssignmentMode::Manual;
    store.items().push_back(base);
    store.items().push_back(taker);
    vector<string> notices;
    auto merged = mergeEditedItem(base, edited, base, QuantityMerge::PreferEdited, &notices);
    assert(merged.rackSlot == "A3");  // the merge alone cannot see the other parts
    assert(releaseConflictingRackPlacement(store, merged, &notices));
    assert(merged.rackId.empty());
    assert(merged.rackSlot.empty());
    assert(merged.rackAssignment == RackAssignmentMode::Automatic);
    assert(anyNoticeContains(notices, "A3"));

    // A free slot, and a rack that no longer exists.
    notices.clear();
    auto free = edited;
    free.rackSlot = "B1";
    assert(!releaseConflictingRackPlacement(store, free, &notices));
    assert(free.rackSlot == "B1");
    assert(notices.empty());
    auto orphan = edited;
    orphan.rackId = "gone";
    assert(releaseConflictingRackPlacement(store, orphan, &notices));
    assert(orphan.rackId.empty());
    // An item never conflicts with its own slot.
    auto holder = taker;
    assert(!releaseConflictingRackPlacement(store, holder, nullptr));
  }
  // A typed quantity wins, and the replaced scanner value is reported.
  {
    const auto base = mergeTestItem("merge-b", "Capacitor", 10);
    auto edited = base;
    edited.quantity = 3;
    auto current = base;
    current.quantity = 14;
    vector<string> notices;
    const auto merged = mergeEditedItem(base, edited, current, QuantityMerge::PreferEdited, &notices);
    assert(merged.quantity == 3);
    assert(notices.size() == 1);
    assert(anyNoticeContains(notices, "Capacitor"));
    assert(anyNoticeContains(notices, "quantity"));
    assert(anyNoticeContains(notices, "14"));
  }
  // Both sides reached the same value: nothing to report.
  {
    const auto base = mergeTestItem("merge-c", "Inductor", 10);
    auto edited = base;
    edited.quantity = 12;
    auto current = base;
    current.quantity = 12;
    vector<string> notices;
    assert(mergeEditedItem(base, edited, current, QuantityMerge::PreferEdited, &notices).quantity == 12);
    assert(notices.empty());
  }
  // Every field is carried: an edit reproduces on an untouched item, and an untouched edit keeps
  // every live change.
  {
    auto base = mergeTestItem("merge-d", "unused", 0);
    fillMergeTestItem(base, "base", 1);
    auto edited = base;
    fillMergeTestItem(edited, "user", 2);
    auto current = base;
    fillMergeTestItem(current, "scan", 3);

    vector<string> notices;
    auto onUntouched = mergeEditedItem(base, edited, base, QuantityMerge::PreferEdited, &notices);
    assert(notices.empty());
    assert(serializeItem(onUntouched) == serializeItem(edited));

    auto untouchedEdit = mergeEditedItem(base, base, current, QuantityMerge::PreferEdited, &notices);
    assert(notices.empty());
    assert(serializeItem(untouchedEdit) == serializeItem(current));

    auto conflicting = mergeEditedItem(base, edited, current, QuantityMerge::PreferEdited, &notices);
    assert(!notices.empty());
    // lastUpdated is the newer of the two and never a conflict.
    auto expected = edited;
    expected.lastUpdated = max(edited.lastUpdated, current.lastUpdated);
    assert(serializeItem(conflicting) == serializeItem(expected));
  }
  // Import: the staged quantity is a delta that composes with the scanner's changes.
  {
    const auto base = mergeTestItem("merge-e", "Diode", 5);
    auto staged = base;
    staged.quantity = 5 + 3;
    auto current = base;
    current.quantity = 5 + 4;
    vector<string> notices;
    assert(mergeEditedItem(base, staged, current, QuantityMerge::ApplyDelta, &notices).quantity == 12);
    assert(notices.empty());
    staged.quantity = numeric_limits<int>::max();
    current.quantity = numeric_limits<int>::max() - 1;
    assert(mergeEditedItem(base, staged, current, QuantityMerge::ApplyDelta, &notices).quantity ==
           numeric_limits<int>::max());
    staged.quantity = 0;
    current.quantity = 2;
    assert(mergeEditedItem(base, staged, current, QuantityMerge::ApplyDelta, &notices).quantity == 0);
  }

  // A staged change the live stock cannot absorb is clamped and reported.
  {
    const auto base = mergeTestItem("merge-clamp", "Clamped part", 10);
    auto staged = base;
    staged.quantity = 5;  // staged delta -5
    auto current = base;
    current.quantity = 2;  // stock changed elsewhere: 2 - 5 is below zero
    vector<string> notices;
    assert(mergeEditedItem(base, staged, current, QuantityMerge::ApplyDelta, &notices).quantity == 0);
    assert(notices.size() == 1);
    assert(anyNoticeContains(notices, "Clamped part"));
    assert(anyNoticeContains(notices, "quantity change of -5"));
    assert(anyNoticeContains(notices, "below zero"));
    assert(anyNoticeContains(notices, "set to 0"));

    // The clamp at the top of the range is reported as well.
    auto grown = base;
    grown.quantity = 13;  // staged delta +3
    auto full = base;
    full.quantity = numeric_limits<int>::max();
    vector<string> overflow;
    assert(mergeEditedItem(base, grown, full, QuantityMerge::ApplyDelta, &overflow).quantity ==
           numeric_limits<int>::max());
    assert(overflow.size() == 1);
    assert(anyNoticeContains(overflow, "quantity change of +3"));
    assert(anyNoticeContains(overflow, "above the maximum"));

    // Normal deltas, up and down, stay in range and report nothing.
    vector<string> quiet;
    auto liveTwelve = base;
    liveTwelve.quantity = 12;
    assert(mergeEditedItem(base, grown, liveTwelve, QuantityMerge::ApplyDelta, &quiet).quantity == 15);
    auto stagedSeven = base;
    stagedSeven.quantity = 7;  // staged delta -3
    assert(mergeEditedItem(base, stagedSeven, liveTwelve, QuantityMerge::ApplyDelta, &quiet).quantity == 9);
    assert(mergeEditedItem(base, stagedSeven, base, QuantityMerge::ApplyDelta, &quiet).quantity == 7);
    assert(quiet.empty());
  }

  // Scanner changes survive the staged import commit.
  {
    InventoryStore base;
    base.items().push_back(mergeTestItem("store-x", "Stocked X", 5));
    base.items().push_back(mergeTestItem("store-z", "Stocked Z", 8));
    InventatoryRack rack;
    rack.id = "store-rack";
    rack.code = "R1";
    rack.componentType = "Resistors";
    base.racks().push_back(rack);

    auto staged = base;
    staged.items()[0].quantity += 3;  // import merged 3 into X
    staged.items()[1].notes = "enriched by import";
    staged.items().push_back(mergeTestItem("store-y", "Imported Y", 20));

    auto current = base;
    current.items()[0].quantity += 4;  // scanner received 4 of X
    current.items().push_back(mergeTestItem("store-s", "Scanner created S", 1));

    vector<string> notices;
    const auto merged = mergeInventoryChanges(base, staged, current, QuantityMerge::ApplyDelta, &notices);
    assert(notices.empty());
    assert(merged.items().size() == 4);
    assert(merged.findById("store-x") != nullptr);
    assert(merged.findById("store-x")->quantity == 12);
    assert(merged.findById("store-z")->notes == "enriched by import");
    assert(merged.findById("store-y") != nullptr);
    assert(merged.findById("store-y")->quantity == 20);
    assert(merged.findById("store-s") != nullptr);
    assert(merged.findById("store-s")->quantity == 1);
    // Live items keep their order; staged additions are appended.
    assert(merged.items()[0].id == "store-x");
    assert(merged.items()[1].id == "store-z");
    assert(merged.items()[2].id == "store-s");
    assert(merged.items()[3].id == "store-y");
    assert(merged.racks().size() == 1);

    // Nothing staged: the live store is returned untouched.
    vector<string> none;
    const auto unchanged = mergeInventoryChanges(base, base, current, QuantityMerge::ApplyDelta, &none);
    assert(none.empty());
    assert(inventoryCommitDiff(current, unchanged).empty());
    assert(unchanged.items().size() == current.items().size());
  }

  // Items that disappeared or collide are reported instead of being resurrected or duplicated.
  {
    InventoryStore base;
    base.items().push_back(mergeTestItem("gone", "Removed meanwhile", 5));
    base.items().push_back(mergeTestItem("kept", "Kept part", 5));
    base.items().push_back(mergeTestItem("drop", "Dropped by import", 5));
    auto staged = base;
    staged.items()[0].notes = "edited while it was removed";
    staged.items()[2].quantity = 99;
    staged.items().erase(staged.items().begin() + 2);  // staged removal of a part the scanner changed
    staged.items().push_back(mergeTestItem("twin", "Same id staged", 1));
    auto current = base;
    current.items().erase(current.items().begin());
    current.items()[1].quantity = 6;  // "drop" changed after the snapshot
    current.items().push_back(mergeTestItem("twin", "Same id live", 7));
    vector<string> notices;
    const auto merged = mergeInventoryChanges(base, staged, current, QuantityMerge::ApplyDelta, &notices);
    assert(merged.findById("gone") == nullptr);
    assert(anyNoticeContains(notices, "Removed meanwhile"));
    assert(merged.findById("drop") != nullptr);
    assert(merged.findById("drop")->quantity == 6);
    assert(anyNoticeContains(notices, "Dropped by import"));
    size_t twins = 0;
    for (const auto& item : merged.items()) twins += item.id == "twin" ? 1 : 0;
    assert(twins == 1);
    assert(merged.findById("twin")->quantity == 7);
    assert(anyNoticeContains(notices, "Same id staged: a part with the same id already exists"));
    // A staged removal of an unchanged live part applies.
    InventoryStore plainBase;
    plainBase.items().push_back(mergeTestItem("rm", "Plain removal", 5));
    InventoryStore plainStaged;
    vector<string> plainNotices;
    assert(mergeInventoryChanges(plainBase, plainStaged, plainBase, QuantityMerge::ApplyDelta, &plainNotices)
               .items()
               .empty());
    assert(plainNotices.empty());
  }

  // Racks created on both sides: a code collision keeps the live rack and re-places staged parts.
  {
    InventoryStore base;
    base.items().push_back(mergeTestItem("rack-item", "Placed by import", 1));
    InventatoryRack existing;
    existing.id = "rack-1";
    existing.code = "R1";
    existing.componentType = "Resistors";
    base.racks().push_back(existing);

    auto staged = base;
    InventatoryRack stagedRack;
    stagedRack.id = "rack-staged";
    stagedRack.code = "R2";
    stagedRack.componentType = "Resistors";
    staged.racks().push_back(stagedRack);
    InventatoryRack stagedOther;
    stagedOther.id = "rack-staged-other";
    stagedOther.code = "R3";
    stagedOther.componentType = "Capacitors";
    staged.racks().push_back(stagedOther);
    InventoryItem placed = mergeTestItem("import-new", "Imported on R2", 4);
    placed.rackId = "rack-staged";
    placed.rackSlot = "A1";
    placed.rackAssignment = RackAssignmentMode::Manual;
    staged.items().push_back(placed);
    InventoryItem placedOther = mergeTestItem("import-other", "Imported on R3", 4);
    placedOther.rackId = "rack-staged-other";
    placedOther.rackSlot = "A1";
    placedOther.rackAssignment = RackAssignmentMode::Manual;
    staged.items().push_back(placedOther);

    auto current = base;
    InventatoryRack scannerRack;
    scannerRack.id = "rack-scanner";
    scannerRack.code = "r2";  // same code as the staged rack, different id
    scannerRack.componentType = "Resistors";
    current.racks().push_back(scannerRack);

    vector<string> notices;
    const auto merged = mergeInventoryChanges(base, staged, current, QuantityMerge::ApplyDelta, &notices);
    size_t rackCount = 0;
    for (const auto& rack : merged.racks()) rackCount += toLower(rack.code) == "r2" ? 1 : 0;
    assert(rackCount == 1);
    assert(merged.racks().size() == 3);  // R1, scanner R2, staged R3
    assert(anyNoticeContains(notices, "R2"));
    assert(merged.findById("import-new")->rackId.empty());
    assert(merged.findById("import-new")->rackAssignment == RackAssignmentMode::Automatic);
    assert(merged.findById("import-other")->rackId == "rack-staged-other");
    assert(merged.findById("import-other")->rackSlot == "A1");
  }

  // A staged part placed in a slot the scanner filled meanwhile is placed again, not stacked on it.
  {
    InventoryStore base;
    InventatoryRack rack;
    rack.id = "slot-rack";
    rack.code = "R1";
    rack.componentType = "Resistors";
    base.racks().push_back(rack);
    auto staged = base;
    InventoryItem imported = mergeTestItem("slot-import", "Imported in A1", 2);
    imported.rackId = "slot-rack";
    imported.rackSlot = "A1";
    imported.rackAssignment = RackAssignmentMode::Manual;
    staged.items().push_back(imported);
    auto current = base;
    InventoryItem scanned = mergeTestItem("slot-scanned", "Scanned into A1", 1);
    scanned.rackId = "slot-rack";
    scanned.rackSlot = "a1";
    scanned.rackAssignment = RackAssignmentMode::Manual;
    current.items().push_back(scanned);
    const auto merged = mergeInventoryChanges(base, staged, current, QuantityMerge::ApplyDelta);
    assert(merged.findById("slot-scanned")->rackSlot == "a1");
    assert(merged.findById("slot-import")->rackId.empty());
    assert(merged.findById("slot-import")->rackAssignment == RackAssignmentMode::Automatic);
    // Without a collision the staged placement is kept.
    const auto uncontested = mergeInventoryChanges(base, staged, base, QuantityMerge::ApplyDelta);
    assert(uncontested.findById("slot-import")->rackId == "slot-rack");
    assert(uncontested.findById("slot-import")->rackSlot == "A1");
  }

  // End to end: a scanner commit during the import review, then the import is saved.
  {
    const auto path = testTempRoot() / "inventatory-merge-scanner-import-test.db";
    error_code cleanupError;
    filesystem::remove(path, cleanupError);

    InventoryStore persisted;
    persisted.items().push_back(mergeTestItem("e2e-x", "Scanned X", 5));
    persisted.items().push_back(mergeTestItem("e2e-z", "Plain Z", 8));
    ensureInventoryIdentifiers(persisted.items());
    assert(persisted.save(path));
    assert(ensureInventoryCommitHistory(path, persisted));

    const auto base = persisted;  // snapshot taken when the import review starts
    auto staged = base;
    staged.items()[0].quantity += 3;
    staged.items().push_back(mergeTestItem("e2e-y", "Imported Y", 20));

    // The scanner receives 4 of X and creates a new part while the review is open.
    DeviceSyncRequest request;
    request.protocolVersion = 1;
    request.requestId = "e2e-sync";
    request.deviceId = "device-a";
    request.events = {{"e2e-event-1", "inventory.receive", persisted.items()[0].machineCode, 4, ""},
                      {"e2e-event-2", "inventory.receive", digiKeyBagCode("445-15749-1-ND", "MLZ2012M3R3HT000"), 2, ""}};
    DeviceSyncResponse response;
    string error;
    assert(acceptDeviceSyncEvents(path, request, response, error));
    auto live = persisted;
    for (const auto& event : loadPendingDeviceSyncEvents(path, 8)) {
      auto candidate = live;
      const auto resolution = resolveScanCode(candidate, event.code);
      assert(resolution.matched);
      auto* item = candidate.findById(resolution.itemId);
      assert(item != nullptr);
      item->quantity += event.value;
      DeviceSyncResult result;
      result.resultId = event.eventId + "-result";
      result.eventId = event.eventId;
      result.deviceId = event.deviceId;
      result.status = "completed";
      result.itemName = item->partName;
      result.requestedDelta = event.value;
      result.appliedDelta = event.value;
      result.quantity = item->quantity;
      assert(completeDeviceSyncEvent(candidate, path, result, &live));
      live = std::move(candidate);
    }
    assert(live.items().size() == 3);

    // Replay the staged delta over the live store, then save.
    vector<string> notices;
    auto merged = mergeInventoryChanges(base, staged, live, QuantityMerge::ApplyDelta, &notices);
    assert(notices.empty());
    assert(merged.findById("e2e-x")->quantity == 5 + 4 + 3);
    assert(merged.findById("e2e-y") != nullptr);
    assert(merged.items().size() == 4);
    ensureInventoryIdentifiers(merged.items());
    InventoryCommitDraft draft;
    draft.source = "import";
    draft.reference = "e2e.csv";
    assert(merged.saveWithCommit(path, live, draft));

    vector<InventoryCommit> commits;
    assert(loadInventoryCommits(path, commits));  // validates the whole history
    assert(commits.size() == 4);                  // initial, two scanner events, import
    assert(commits.front().source == "import");
    assert(commits.front().changedItemCount == 2);
    InventoryStore reloaded;
    assert(reloaded.load(path));
    assert(reloaded.findById("e2e-x")->quantity == 12);
    assert(reloaded.findById("e2e-y") != nullptr);
    assert(reloaded.items().size() == 4);
    filesystem::remove(path, cleanupError);
  }
}

void testScanCodeResolution() {
  auto items = makeSampleInventory();
  items[0].machineCode = "0002";
  items[1].machineCode = "0003";
  InventoryStore store;
  store.items() = items;

  // Only a vendor bag's main code adds or finds parts; a plain part number is refused.
  const char* refusedMessage = "This code is not from a supported vendor bag. Add the part manually";
  const auto plainNumber = resolveScanCode(store, "311-10.0KHRCT-ND");
  assert(!plainNumber.matched);
  assert(!plainNumber.created);
  assert(plainNumber.message == refusedMessage);

  // A Mouser bag's large Data Matrix, copied from a real bag, names a customer part number (here the
  // manufacturer's) and the manufacturer, but no Mouser number. Its linear code is a bare Mouser number, which
  // is still refused like any plain part number.
  const string gs(1, '\x1d');
  const string rs(1, '\x1e');
  const string eot(1, '\x04');
  const string mouserBag = "[)>" + rs + "06" + gs + "K35194" + gs + "14K003" + gs + "P74279226101" + gs + "Q3" + gs +
                           "11K088863023" + gs + "4LTW" + gs + "1VWurth" + rs + eot;
  const auto mouserLinear = resolveScanCode(store, "710-74279226101");
  assert(!mouserLinear.matched);
  assert(!mouserLinear.created);
  assert(mouserLinear.message == refusedMessage);

  const auto itemsBeforeMouser = store.items().size();
  const auto mouserCreated = resolveScanCode(store, mouserBag);
  assert(mouserCreated.matched);
  assert(mouserCreated.created);
  assert(store.items().size() == itemsBeforeMouser + 1);
  const auto* mouserItem = store.findById(mouserCreated.itemId);
  assert(mouserItem != nullptr);
  assert(mouserItem->partName == "Scanned Mouser Item");
  assert(mouserItem->manufacturer == "Wurth");
  assert(mouserItem->sku == "74279226101");
  assert(mouserItem->vendorMetadata.provider == "mouser");
  assert(mouserItem->vendorMetadata.manufacturerPartNumber == "74279226101");
  assert(mouserItem->vendorMetadata.providerProductNumber.empty());
  assert(mouserItem->syncStatus == "needs_metadata");
  // The same bag again finds that part, however the number is punctuated.
  const auto mouserAgain = resolveScanCode(store, mouserBag);
  assert(mouserAgain.matched);
  assert(!mouserAgain.created);
  assert(mouserAgain.itemId == mouserCreated.itemId);
  assert(store.items().size() == itemsBeforeMouser + 1);

  const auto machineResolution = resolveScanCode(store, "0002");
  assert(machineResolution.matched);
  assert(!machineResolution.created);
  assert(machineResolution.itemId == "res-0603-10k");

  const auto rejected = resolveScanCode(store, "Inventatory:R-0002");
  assert(!rejected.matched);
  assert(rejected.message == "Unknown Inventatory ID");

  const auto unknownMachine = resolveScanCode(store, "9999");
  assert(!unknownMachine.matched);
  assert(unknownMachine.message == "Unknown machine code");

  // A bag of a part the store holds matches that part, by its DigiKey number.
  const auto matchedBag = resolveScanCode(store, digiKeyBagCode("311-10.0KHRCT-ND", "RC0603FR-0710KL"));
  assert(matchedBag.matched);
  assert(!matchedBag.created);
  assert(matchedBag.itemId == "res-0603-10k");

  // A bag of a part not in the store creates one part.
  const auto created = resolveScanCode(store, digiKeyBagCode("311-22KHRCT-ND", "RC0603FR-0722KL"));
  assert(created.matched);
  assert(created.created);
  assert(store.findById(created.itemId) != nullptr);
  const auto sizeAfterCreate = store.items().size();

  // Codes from no supported vendor never create a part, however they look.
  for (const char* generic : {"new-digikey-code", "te", "SMD", "datasheet", "products",
                              "HTTPS://www.digikey.com/en/products/detail/te-connectivity/12345/"}) {
    const auto refused = resolveScanCode(store, generic);
    assert(!refused.matched);
    assert(!refused.created);
    assert(refused.message == refusedMessage);
  }
  assert(store.items().size() == sizeAfterCreate);
}

void testInventoryIdentifierAssignment() {
  vector<InventoryItem> items;
  InventoryItem resistor;
  resistor.id = "resistor-1";
  resistor.partName = "1k resistor";
  resistor.category = "Resistors";
  resistor.quantity = 10;
  resistor.lastUpdated = 1710000000;
  items.push_back(resistor);

  InventoryItem capacitor;
  capacitor.id = "capacitor-1";
  capacitor.partName = "10uF capacitor";
  capacitor.category = "Capacitors";
  capacitor.inventatoryId = "Inventatory:C-00127";
  capacitor.machineCode = "0002";
  capacitor.lastUpdated = 1710001000;
  items.push_back(capacitor);

  InventoryItem diode;
  diode.id = "diode-1";
  diode.partName = "Schottky diode";
  diode.category = "Diodes";
  diode.lastUpdated = 1710002000;
  items.push_back(diode);

  ensureInventoryIdentifiers(items);
  assert(isInventatoryId(items[0].inventatoryId));
  assert(items[0].inventatoryId.find("Inventatory:R-") == 0);
  assert(items[0].createdAt != 0);
  assert(items[1].inventatoryId == "Inventatory:C-00127");
  assert(items[0].machineCode == "0001");
  assert(items[1].machineCode == "0002");
  assert(items[2].machineCode == "0003");
  assert(buildVisibleInventatoryId(items[1]) == "C-0002");
}

void testDuplicateMachineCodesAreReassigned() {
  vector<InventoryItem> items;
  InventoryItem first;
  first.id = "dup-1";
  first.category = "Diodes";
  first.machineCode = "0002";
  first.lastUpdated = 1710003000;
  items.push_back(first);

  InventoryItem second;
  second.id = "dup-2";
  second.category = "Diodes";
  second.machineCode = "0002";
  second.lastUpdated = 1710004000;
  items.push_back(second);

  ensureInventoryIdentifiers(items);
  // The first holder keeps its code, so its printed label stays valid; only the duplicate changes.
  assert(items[0].machineCode == "0002");
  assert(items[1].machineCode != "0002");
  assert(!items[1].machineCode.empty());
  const auto settled = items;
  ensureInventoryIdentifiers(items);
  assert(items[0].machineCode == settled[0].machineCode);
  assert(items[1].machineCode == settled[1].machineCode);
}

void testDuplicateInventatoryIdsGetFreshIds() {
  // A duplicate Inventatory ID must not block saving; the later part gets a fresh ID.
  vector<InventoryItem> items;
  for (const char* id : {"dup-id-1", "dup-id-2", "dup-id-3"}) {
    InventoryItem item;
    item.id = id;
    item.category = "Resistors";
    item.inventatoryId = "Inventatory:R-00005";
    item.lastUpdated = 1710005000;
    items.push_back(item);
  }
  items[2].inventatoryId = "inventatory:r-00005";  // same ID, different case
  ensureInventoryIdentifiers(items);
  assert(items[0].inventatoryId == "Inventatory:R-00005");
  assert(items[1].inventatoryId != items[0].inventatoryId);
  assert(items[2].inventatoryId != items[0].inventatoryId);
  assert(items[1].inventatoryId != items[2].inventatoryId);
  assert(isInventatoryId(items[1].inventatoryId));
  assert(isInventatoryId(items[2].inventatoryId));
  assert(validateInventoryIdentifiers(items, {}));
}

void testTextKeysAndHex() {
  // Part numbers and names are compared by letters and digits. Anything outside ASCII is dropped.
  assert(normalizeKey(" RC0603FR-0710KL ") == "rc0603fr0710kl");
  assert(normalizeKey(u8"10kΩ ±1%") == "10k1");
  assert(normalizeKey("- / -").empty());
  assert(normalizedWords("IC BUF 5.5V SC70-5") == vector<string>{"ic", "buf", "5", "5v", "sc70", "5"});
  assert(normalizedWords(" ,;").empty());

  assert(hexText(string("\x00\x7F\xFF", 3)) == "007fff");
  assert(hexDigit('9') == 9);
  assert(hexDigit('a') == 10);
  assert(hexDigit('F') == 15);
  assert(hexDigit('g') == -1);
  assert(isSha256Text(string(64, 'A')));
  assert(!isSha256Text(string(63, 'a')));
  assert(!isSha256Text(string(63, 'a') + "g"));

  // The checksum written into backups: the published SHA-256 values for "abc" and for no bytes at all.
  const auto path = testTempRoot() / "inventatory-sha256.bin";
  string hash;
  string error;
  { ofstream(path, ios::binary) << "abc"; }
  assert(inventory_transfer_detail::sha256File(path, hash, error));
  assert(hash == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  { ofstream(path, ios::binary | ios::trunc); }
  assert(inventory_transfer_detail::sha256File(path, hash, error));
  assert(hash == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  // One byte more than the read buffer, so the file is read in two pieces.
  { ofstream(path, ios::binary | ios::trunc) << string(64U * 1024U + 1U, 'a'); }
  assert(inventory_transfer_detail::sha256File(path, hash, error));
  assert(hash == "008ffc88d3c96a9f307524eb361e47c5222a887fc45fa0c1fb8d429c5c23b430");
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  assert(!inventory_transfer_detail::sha256File(path, hash, error));
  assert(!error.empty());
}

// A vendor key names its vendor regardless of case or spaces; unknown keys name none.
void testVendorDisplayNames() {
  assert(vendorDisplayName(kVendorProviderDigiKey) == "DigiKey");
  assert(vendorDisplayName(kVendorProviderTme) == "TME");
  assert(vendorDisplayName(kVendorProviderMouser) == "Mouser");
  assert(vendorDisplayName("digikey") == "DigiKey");
  assert(vendorDisplayName("tme") == "TME");
  assert(vendorDisplayName("mouser") == "Mouser");
  assert(vendorDisplayName(" TME ") == "TME");
  assert(vendorDisplayName("DigiKey") == "DigiKey");
  assert(vendorDisplayName("").empty());
  assert(vendorDisplayName("   ").empty());
  assert(vendorDisplayName("lcsc").empty());

  // The History filter keeps its vendor labels.
  using history_page_detail::HistorySourceFilter;
  assert(history_page_detail::historySourceFilterLabel(HistorySourceFilter::DigiKey) == "DigiKey");
  assert(history_page_detail::historySourceFilterLabel(HistorySourceFilter::Tme) == "TME");
  assert(history_page_detail::historySourceFilterLabel(HistorySourceFilter::Mouser) == "Mouser");
}

void testSupplierRefreshRun() {
  struct FakeClient {
    int calls = 0;
  };
  struct FakeResult {
    string itemId;
    WorkspaceGeneration workspaceGeneration = 0;
    string value;
  };
  SupplierRefresh<FakeClient, string, FakeResult> run;
  assert(!run.running());
  assert(!run.takeResult());

  // Without a client nothing starts and the queue is kept.
  run.queue.emplace_back("item-1", "a");
  assert(!run.startNext([](FakeClient&, const string&, FakeResult&) {}));
  assert(run.running());
  assert(run.queue.size() == 1);

  // A lookup runs on the worker with the run's workspace and returns its item id.
  run.client = make_unique<FakeClient>();
  run.generation = 7;
  run.queue.emplace_back("item-2", "b");
  assert(run.startNext([](FakeClient& client, const string& request, FakeResult& result) {
    ++client.calls;
    result.value = request + "!";
  }));
  assert(run.running());
  assert(run.queue.size() == 1);
  run.future.wait();
  const auto result = run.takeResult();
  assert(result);
  assert(result->itemId == "item-1");
  assert(result->workspaceGeneration == 7);
  assert(result->value == "a!");
  assert(run.client->calls == 1);
  assert(!run.takeResult());

  // stop() waits for a running lookup, then clears the whole run.
  assert(run.startNext(
      [](FakeClient&, const string&, FakeResult&) { this_thread::sleep_for(chrono::milliseconds(20)); }));
  run.total = 4;
  run.completed = 1;
  run.succeeded = 1;
  run.notFound = 1;
  run.ambiguous = 2;
  run.errors = 3;
  run.changed = true;
  run.lastError = "lookup failed";
  assert(catalogueRefreshCounts(run) == "1 updated, 1 not found, 2 ambiguous, 3 errors");
  run.stop();
  assert(!run.running());
  assert(!run.future.valid());
  assert(run.client == nullptr);
  assert(run.queue.empty());
  assert(run.total == 0);
  assert(run.completed == 0);
  assert(run.succeeded == 0);
  assert(run.notFound == 0);
  assert(run.ambiguous == 0);
  assert(run.errors == 0);
  assert(!run.changed);
  assert(run.generation == 0);
  assert(run.lastError.empty());
}

// Two parts of one shop differ only at the end of their links.
void testAScannedLinkMatchesOnlyThePartWithExactlyThatLink() {
  InventoryStore store;
  store.items() = {mergeTestItem("longer", "Longer", 1), mergeTestItem("exact", "Exact", 1)};
  store.items()[0].productUrl = "https://shop.example/part/12345";
  store.items()[1].productUrl = "https://shop.example/part/123";
  const auto* found = store.findByCode("https://shop.example/part/123/");
  assert(found != nullptr);
  assert(found->id == "exact");
  assert(store.findByCode("https://shop.example/part/") == nullptr);
}

// The label 0001 is on a drawer. A part that comes before it in the list gets another code.
void testANewCodeIsNeverOneThatIsOnALabel() {
  vector<InventoryItem> items = {mergeTestItem("new", "New", 1), mergeTestItem("labelled", "Labelled", 1)};
  items[1].machineCode = "0001";
  ensureInventoryIdentifiers(items);
  assert(items[1].machineCode == "0001");
  assert(items[0].machineCode == "0002");
}

// The same resistor was bought at DigiKey before. The bag from Mouser is a part of its own: price, link
// and order number are different.
void testAMouserBagIsNotAddedToAPartFromAnotherStore() {
  InventoryStore store;
  auto fromDigiKey = mergeTestItem("digikey", "Resistor", 5);
  fromDigiKey.sku = "RC0603FR-0710KL";
  fromDigiKey.vendorMetadata.provider = "digikey";
  fromDigiKey.vendorMetadata.manufacturerPartNumber = "RC0603FR-0710KL";
  store.items() = {fromDigiKey};
  const string rs(1, '\x1e'), gs(1, '\x1d'), eot(1, '\x04');
  const auto bag = "[)>" + rs + "06" + gs + "K1" + gs + "14K1" + gs + "PRC0603FR-0710KL" + gs + "Q3" + gs + "11K1" + gs +
                   "4LTW" + gs + "1VYageo" + rs + eot;
  const auto found = resolveScanCode(store, bag);
  assert(found.created);
  assert(found.itemId != "digikey");
}

}  // namespace

void inventatory_test::registerInventoryTests(TestList& tests) {
  tests.add("inventory", "InventoryMerge", testInventoryMerge);
  tests.add("inventory", "ScanCodeResolution", testScanCodeResolution);
  tests.add("inventory", "InventoryIdentifierAssignment", testInventoryIdentifierAssignment);
  tests.add("inventory", "DuplicateMachineCodesAreReassigned", testDuplicateMachineCodesAreReassigned);
  tests.add("inventory", "DuplicateInventatoryIdsGetFreshIds", testDuplicateInventatoryIdsGetFreshIds);
  tests.add("inventory", "VendorDisplayNames", testVendorDisplayNames);
  tests.add("inventory", "SupplierRefreshRun", testSupplierRefreshRun);
  tests.add("inventory", "TextKeysAndHex", testTextKeysAndHex);
  tests.add("inventory", "AScannedLinkMatchesOnlyThePartWithExactlyThatLink", testAScannedLinkMatchesOnlyThePartWithExactlyThatLink);
  tests.add("inventory", "ANewCodeIsNeverOneThatIsOnALabel", testANewCodeIsNeverOneThatIsOnALabel);
  tests.add("inventory", "AMouserBagIsNotAddedToAPartFromAnotherStore", testAMouserBagIsNotAddedToAPartFromAnotherStore);
}
