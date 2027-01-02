// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Searching and filtering the stock.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include "core/inventory/Inventory.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// Every DigiKey link has "result" in it, so "res" found all parts and not just the resistors.
void testSearchLeavesLinksOut() {
  auto diode = mergeTestItem("diode", "Diode 1N4148W", 5);
  diode.category = "Diodes";
  diode.productUrl = "https://www.digikey.com/en/products/result?keywords=1N4148W-FDICT-ND";
  diode.datasheetUrl = "https://www.diodes.com/assets/Datasheets/ds30086.pdf";
  assert(matchesQuery(diode, "diode", 3));
  assert(!matchesQuery(diode, "res", 3));
  assert(!matchesQuery(diode, "assets", 3));
}

void testItemFilterQueries() {
  auto items = makeSampleInventory();
  assert(!items.empty());

  const auto filtered = filterItems(items, "cat:resistors qty>100");
  assert(filtered.size() == 1);
  assert(items[filtered[0]].id == "res-0603-10k");

  // Malformed quantity filters must not match, and must not throw from std::stoi.
  assert(filterItems(items, "qty>not-a-number").empty());
  assert(filterItems(items, "qty>=999999999999999999999").empty());
  // Trailing text or exponent notation is not silently truncated to a number.
  assert(filterItems(items, "qty>5abc").empty());
  assert(filterItems(items, "qty<5abc").empty());
  assert(filterItems(items, "qty=1e3").empty());
  assert(filterItems(items, "qty>").empty());
  // Out-of-range operands saturate, so the comparison direction stays right.
  assert(filterItems(items, "qty<999999999999999999999").size() == items.size());
  assert(filterItems(items, "qty>-999999999999999999999").size() == items.size());
  assert(filterItems(items, "qty>=0").size() == items.size());
  {
    InventoryStore before;
    InventoryStore after;
    InventoryItem negative;
    negative.id = "legacy-negative";
    negative.partName = "Legacy";
    negative.quantity = -5;
    before.items().push_back(negative);
    negative.quantity = numeric_limits<int>::max();
    after.items().push_back(negative);
    const auto movements = inventoryMovementDiff(before, after, "manual", "", 1);
    assert(movements.size() == 1);
    assert(movements.front().quantityBefore == -5);
    assert(movements.front().quantityAfter == numeric_limits<int>::max());
    assert(movements.front().delta == numeric_limits<int>::max());  // saturated, no signed overflow
  }

  const auto tagFiltered = filterItems(items, "tag:module param:Flash=16MB");
  assert(tagFiltered.size() == 1);
  assert(items[tagFiltered[0]].id == "esp32-s3-module");
}

// rack: names a whole rack code: r1 must not find the R10 locations, and the value ignores case.
void testRackQueryMatchesWholeRackCode() {
  vector<InventatoryRack> racks;
  for (const char* code : {"R1", "R2", "R10"}) {
    InventatoryRack rack;
    rack.id = string("rack-") + code;
    rack.code = code;
    rack.componentType = "Resistors";
    rack.rows = 4;
    rack.columns = 6;
    racks.push_back(rack);
  }
  const auto placed = [](const char* id, const char* rackId, const char* slot) {
    InventoryItem item;
    item.id = id;
    item.partName = "Resistor";
    item.quantity = 1;
    item.rackId = rackId;
    item.rackSlot = slot;
    return item;
  };
  const vector<InventoryItem> items = {placed("r1-a1", "rack-R1", "A1"), placed("r1-a2", "rack-R1", "A2"),
                                       placed("r2-a1", "rack-R2", "A1"), placed("r10-a1", "rack-R10", "A1")};
  const auto idsFor = [&](const char* query) {
    vector<string> ids;
    for (size_t index : filterItems(items, query, racks, 5)) ids.push_back(items[index].id);
    return ids;
  };

  assert(idsFor("rack:r1") == vector<string>{"r1-a1", "r1-a2"});
  assert(idsFor("rack:R1") == vector<string>{"r1-a1", "r1-a2"});
  assert(idsFor("rack:r10") == vector<string>{"r10-a1"});
  assert(idsFor("rack:r2") == vector<string>{"r2-a1"});
  assert(idsFor("rack:r1-a1") == vector<string>{"r1-a1"});
  assert(idsFor("rack:r1-a") == vector<string>{"r1-a1", "r1-a2"});
  assert(idsFor("rack:R1-A2") == vector<string>{"r1-a2"});
  assert(idsFor("rack:r3").empty());
}

// At the bench a capacitor is "100n" and an inductor "4u7". Nobody types the farad.
void testAValueIsFoundWithoutItsUnit() {
  const auto part = [](const char* id, const char* name, const char* category) {
    InventoryItem item;
    item.id = id;
    item.partName = name;
    item.category = category;
    item.quantity = 1;
    return item;
  };
  const vector<InventoryItem> items = {part("cap", "CAP CER 0.1UF 50V X7R 0603", "Capacitors"),
                                       part("cap47", "CAP CER 4.7UF 10V X5R 0805", "Capacitors"),
                                       part("ind", "FIXED IND 4.7UH 1.2A", "Inductors"),
                                       part("res", "RES 100 OHM 1% 0603", "Resistors"),
                                       part("pnp", "TRANS PNP 40V 2N2907", "Transistors"),
                                       part("cap134", "CAP CER 1.34NF 50V 0603", "Capacitors"),
                                       part("diode", "DIODE GERMANIUM 1N34A", "Diodes")};
  const auto idsFor = [&](const char* query) {
    vector<string> ids;
    for (size_t index : filterItems(items, query, 5)) ids.push_back(items[index].id);
    return ids;
  };
  for (const char* query : {"100n", "100N", "0.1u", "0.1\xC2\xB5", "0.1\xCE\xBC"}) {
    setTestNote(query);
    assert(idsFor(query) == vector<string>{"cap"});
  }
  assert((idsFor("4u7") == vector<string>{"cap47", "ind"}));
  assert((idsFor("4.7u") == vector<string>{"cap47", "ind"}));
  assert(idsFor("2n29") == vector<string>{"pnp"});
  assert(idsFor("1N34") == vector<string>{"diode"});
}

// A bare free-text token that names a rack follows the same rule as rack:. "r1" finds R1-A1 but not
// R10-A1, a dashed token still finds its location, and a part name such as "10k" still matches.
void testBareFreeTextRackTokenMatchesWholeRackCode() {
  vector<InventatoryRack> racks;
  for (const char* code : {"R1", "R2", "R10"}) {
    InventatoryRack rack;
    rack.id = string("rack-") + code;
    rack.code = code;
    rack.componentType = "Resistors";
    rack.rows = 4;
    rack.columns = 6;
    racks.push_back(rack);
  }
  const auto placed = [](const char* id, const char* partName, const char* rackId, const char* slot) {
    InventoryItem item;
    item.id = id;
    item.partName = partName;
    item.quantity = 1;
    item.rackId = rackId;
    item.rackSlot = slot;
    return item;
  };
  const vector<InventoryItem> items = {placed("r1-a1", "Resistor", "rack-R1", "A1"),
                                       placed("r10-a1", "Resistor", "rack-R10", "A1"),
                                       placed("r2-a1", "Resistor 10k", "rack-R2", "A1")};
  const auto idsFor = [&](const char* query) {
    vector<string> ids;
    for (size_t index : filterItems(items, query, racks, 5)) ids.push_back(items[index].id);
    return ids;
  };

  assert(idsFor("r1") == vector<string>{"r1-a1"});
  assert(idsFor("r10") == vector<string>{"r10-a1"});
  assert(idsFor("R1-A1") == vector<string>{"r1-a1"});
  assert(idsFor("r1-a") == vector<string>{"r1-a1"});
  assert(idsFor("10k") == vector<string>{"r2-a1"});
}

// param: values on a physical parameter compare by value. "1uF" must not find "11uF", and a bare
// number must not find a longer number, while non-numeric needles keep the substring match.
void testParameterQueryMatchesValuesNotSubstrings() {
  const auto withParameter = [](const char* id, const char* name, const char* value) {
    InventoryItem item;
    item.id = id;
    item.partName = "Part";
    item.quantity = 1;
    item.parameters = {{name, value}};
    return item;
  };
  const auto idsFor = [](const vector<InventoryItem>& items, const char* query) {
    vector<string> ids;
    for (size_t index : filterItems(items, query)) ids.push_back(items[index].id);
    return ids;
  };

  const vector<InventoryItem> capacitors = {
      withParameter("cap-11uf", "Capacitance", "11uF"),
      withParameter("cap-11-spaced", "Capacitance", "11 uF"),
      withParameter("cap-1uf", "Capacitance", "1 uF"),
      withParameter("cap-1000nf", "Capacitance", "1000 nF"),
  };
  assert(idsFor(capacitors, "param:Capacitance=1uF") == vector<string>{"cap-1uf", "cap-1000nf"});

  const vector<InventoryItem> resistors = {
      withParameter("res-100ohm", "Resistance", "100 Ohm"),
      withParameter("res-10ohm", "Resistance", "10 Ohm"),
      withParameter("res-10k", "Resistance", "10k"),
      withParameter("res-plain", "Resistance", "10"),
  };
  assert(idsFor(resistors, "param:Resistance=10") == vector<string>{"res-10ohm", "res-plain"});

  const vector<InventoryItem> packages = {
      withParameter("pkg-0603", "Package", "0603 (1608 Metric)"),
      withParameter("pkg-0402", "Package", "0402 (1005 Metric)"),
  };
  assert(idsFor(packages, "param:Package=0603") == vector<string>{"pkg-0603"});
}

void testANumberFindsTheValueWithoutItsPrefix() {
  const auto part = [](const char* id, const char* category, const char* name, const char* value) {
    InventoryItem item;
    item.id = id;
    item.partName = id;
    item.category = category;
    item.quantity = 1;
    item.parameters = {{name, value}};
    return item;
  };
  const vector<InventoryItem> items = {part("r4k7", "Resistors", "Resistance", "4.7 kOhms"),
                                       part("rkm", "Resistors", "Value", "4K7"),
                                       part("c4n7", "Capacitors", "Capacitance", "4.7nF"),
                                       part("r47", "Resistors", "Resistance", "47 Ohm"),
                                       part("comma", "Resistors", "Value", "4,7k")};
  const auto idsFor = [&](const char* query) {
    vector<string> ids;
    for (size_t index : filterItems(items, query)) ids.push_back(items[index].id);
    return ids;
  };

  assert(idsFor("4700") == (vector<string>{"r4k7", "rkm", "c4n7", "comma"}));
  assert(idsFor("4,7k") == (vector<string>{"r4k7", "rkm", "comma"}));
  assert(idsFor("4.7k") == (vector<string>{"r4k7", "rkm", "comma"}));
  // A package code is no value, and no other number is found in 47 ohm.
  assert(idsFor("0470").empty());
  assert(idsFor("470").empty());
}

void testLowStockClassification() {
  InventoryItem outOfStock;
  outOfStock.id = "out";
  outOfStock.quantity = 0;
  InventoryItem atThreshold;
  atThreshold.id = "at";
  atThreshold.quantity = 3;
  InventoryItem aboveThreshold;
  aboveThreshold.id = "above";
  aboveThreshold.quantity = 4;
  const vector<InventoryItem> items = {outOfStock, atThreshold, aboveThreshold};

  assert(!isLowStock(outOfStock, 3));
  assert(isLowStock(atThreshold, 3));
  assert(!isLowStock(aboveThreshold, 3));
  assert(matchesQuery(atThreshold, "status:low", 3));
  assert(!matchesQuery(outOfStock, "status:low", 3));
  assert(filterItems(items, "status:low", 3).size() == 1);

  const auto summary = summarize(items, 3);
  assert(summary.lowStockCount == 1);

  InventoryItem customThreshold;
  customThreshold.id = "custom-threshold";
  customThreshold.quantity = 6;
  customThreshold.reorderThreshold = 10;
  assert(effectiveReorderThreshold(customThreshold, 3) == 10);
  assert(isLowStock(customThreshold, 3));
  customThreshold.quantity = 11;
  assert(!isLowStock(customThreshold, 3));
  customThreshold.reorderThreshold = 0;
  customThreshold.quantity = 3;
  assert(effectiveReorderThreshold(customThreshold, 3) == 3);
  assert(isLowStock(customThreshold, 3));
}

}  // namespace

void inventatory_test::registerInventorySearchTests(TestList& tests) {
  tests.add("inventory", "ItemFilterQueries", testItemFilterQueries);
  tests.add("inventory", "RackQueryMatchesWholeRackCode", testRackQueryMatchesWholeRackCode);
  tests.add("inventory", "BareFreeTextRackTokenMatchesWholeRackCode", testBareFreeTextRackTokenMatchesWholeRackCode);
  tests.add("inventory", "ParameterQueryMatchesValuesNotSubstrings", testParameterQueryMatchesValuesNotSubstrings);
  tests.add("inventory", "SearchLeavesLinksOut", testSearchLeavesLinksOut);
  tests.add("inventory", "AValueIsFoundWithoutItsUnit", testAValueIsFoundWithoutItsUnit);
  tests.add("inventory", "ANumberFindsTheValueWithoutItsPrefix", testANumberFindsTheValueWithoutItsPrefix);
  tests.add("inventory", "LowStockClassification", testLowStockClassification);
}
