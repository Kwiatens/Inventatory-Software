// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Reading somebody's own parts list, or an order of a store without a reader of its own.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/TestRegistry.h"

#include "core/transfer/InventoryTransfer.h"
#include "import/csv/CsvFormat.h"
#include "import/csv/CsvReader.h"
#include "import/stock/StockCsvImport.h"

#include <filesystem>

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

InventoryStore stockCsvTestStore() {
  InventoryStore store;
  InventatoryRack rack;
  rack.id = "sc-rack";
  rack.code = "R1";
  rack.componentType = "Resistors";
  store.racks().push_back(rack);
  return store;
}

StockCsvField stockCsvFieldOf(const vector<StockCsvField>& mapping, const vector<string>& headers,
                              const string& header) {
  for (size_t index = 0; index < headers.size(); ++index) {
    if (headers[index] == header) return mapping[index];
  }
  return StockCsvField::Skip;
}
void testStockCsvGuessesVendorOrderColumns() {
  const vector<string> mouser = {"Mouser No:", "Mfr. No:", "Manufacturer", "Customer No", "Description", "Order Qty."};
  const auto mapping = guessStockCsvMapping(mouser);
  assert(stockCsvFieldOf(mapping, mouser, "Mouser No:") == StockCsvField::MouserPart);
  assert(stockCsvFieldOf(mapping, mouser, "Mfr. No:") == StockCsvField::ManufacturerPart);
  assert(stockCsvFieldOf(mapping, mouser, "Manufacturer") == StockCsvField::Manufacturer);
  assert(stockCsvFieldOf(mapping, mouser, "Customer No") == StockCsvField::Skip);
  assert(stockCsvFieldOf(mapping, mouser, "Description") == StockCsvField::PartName);
  assert(stockCsvFieldOf(mapping, mouser, "Order Qty.") == StockCsvField::Quantity);
  assert(stockCsvMappingProblem(mapping).empty());

  // "Part name" wins the name over an earlier Description column, which then goes to the notes.
  const vector<string> sheet = {"Description", "Part name", "Qty"};
  const auto sheetMapping = guessStockCsvMapping(sheet);
  assert(sheetMapping[1] == StockCsvField::PartName);
  assert(sheetMapping[0] == StockCsvField::Notes);

  // A CSV that is no order and no BOM goes to column matching, not to the DigiKey reader.
  assert(detectCsvFormat("Name,Qty\n10k resistor,5\n") == CsvFormat::Unknown);
}

void testStockCsvMappingRules() {
  vector<StockCsvField> mapping = {StockCsvField::PartName, StockCsvField::Skip, StockCsvField::Skip};
  assert(stockCsvMappingProblem(mapping) == "Choose the Quantity column");
  mapping[1] = StockCsvField::Quantity;
  assert(stockCsvMappingProblem(mapping).empty());
  mapping[0] = StockCsvField::Notes;
  assert(stockCsvMappingProblem(mapping) == "Choose a Part name or part number column");
  assert(stockCsvFields().size() == 21);
}

void testStockCsvReadsRowsAndQuantities() {
  const string csv =
      "Name,Qty,MPN,Location,Tags\n"
      "10k 0603 resistor,\"1,000\",RC0603FR-0710KL,R1-A1,smd;0603\n"
      "100nF 0603 capacitor,25 pcs,CL10B104KB8NNNC,Drawer 4,\n"
      "Bad row,\"1,5\",X1,,\n"
      "Half row,-3,X2,,\n"
      ",4,,,\n"
      "Second 10k reel,500,rc0603fr-0710kl,,\n";
  StockCsvColumns columns;
  string error;
  assert(readStockCsvColumns(csv, columns, error));
  assert(columns.headers.size() == 5);
  assert(columns.samples[0] == "10k 0603 resistor");
  assert(columns.dataRows == 6);

  const auto store = stockCsvTestStore();
  const auto result = parseStockCsvText(csv, guessStockCsvMapping(columns.headers), store);
  assert(result.ok);
  assert(result.candidates.size() == 2);
  assert(result.warnings.size() == 3);  // "1,5", -3 and the row without a name or number
  assert(result.warnings[0] == "Skipped row 4: the count isn't a whole number");

  const auto& resistor = result.candidates[0];
  assert(resistor.item.quantity == 1500);  // the second reel has the same part number, so it is merged
  assert(resistor.warnings.size() == 1);
  assert(resistor.item.sku == "RC0603FR-0710KL");
  assert(resistor.item.category == "Resistors");
  assert(resistor.item.rackId == "sc-rack");
  assert(resistor.item.rackSlot == "A1");
  assert(resistor.item.rackAssignment == RackAssignmentMode::Manual);
  assert(resistor.item.tags == (vector<string>{"smd", "0603"}));
  assert(resistor.item.syncStatus == kManualSyncStatus);

  const auto& capacitor = result.candidates[1];
  assert(capacitor.item.quantity == 25);
  assert(capacitor.item.location == "Drawer 4");
  assert(capacitor.item.rackAssignment == RackAssignmentMode::Unassigned);
  assert(capacitor.item.category == "Capacitors");
}

void testStockCsvVendorNumbersAndMatches() {
  auto store = stockCsvTestStore();
  InventoryItem existing;
  existing.id = "sc-existing";
  existing.partName = "LM358";
  existing.quantity = 7;
  existing.vendorMetadata.provider = "tme";
  existing.vendorMetadata.providerProductNumber = "LM358DT";
  store.items().push_back(existing);

  const string csv =
      "TME symbol,Mouser No:,Qty,Location\n"
      "LM358DT,,10,R1-A2\n"
      ",595-NE555P,3,R1-A2\n"
      ",511-L7805,2,R9-A1\n";
  StockCsvColumns columns;
  string error;
  assert(readStockCsvColumns(csv, columns, error));
  const auto result = parseStockCsvText(csv, guessStockCsvMapping(columns.headers), store);
  assert(result.ok);
  assert(result.candidates.size() == 3);

  const auto& tme = result.candidates[0];
  assert(tme.hasConflict);
  assert(tme.existingItemId == "sc-existing");
  assert(tme.matchedField == "TME part");
  assert(tme.item.partName == "LM358DT");

  const auto& mouser = result.candidates[1];
  assert(!mouser.hasConflict);
  assert(mouserPartNumberOf(mouser.item) == "595-NE555P");
  assert(mouser.item.syncStatus == "needs_metadata");
  // R1-A2 went to the earlier row, so this one waits for a free slot.
  assert(mouser.item.rackAssignment == RackAssignmentMode::Automatic);
  assert(mouser.warnings.size() == 1);
  assert(result.candidates[2].warnings.front().find("doesn't exist") != string::npos);
}

void testStockCsvSameRowsAddUpWhatIsOnTheWay() {
  const string csv = "MPN,Qty,On the way\nRC0603FR-074K7L,5,20\nRC0603FR-074K7L,5,30\n";
  StockCsvColumns columns;
  string error;
  assert(readStockCsvColumns(csv, columns, error));
  const auto result = parseStockCsvText(csv, guessStockCsvMapping(columns.headers), stockCsvTestStore());
  assert(result.ok && result.candidates.size() == 1);
  const auto& row = result.candidates.front();
  assert(row.item.quantity == 10 && row.item.onTheWay == 50 && row.backordered == 50);
}

void testStockCsvRoundTripsExport() {
  auto store = stockCsvTestStore();
  InventoryItem part;
  part.id = "sc-roundtrip";
  part.partName = "4.7k 0603 chip resistor";
  part.manufacturer = "Yageo";
  part.category = "Resistors";
  part.quantity = 80;
  part.reorderThreshold = 20;
  part.tags = {"smd"};
  part.parameters = {{"Resistance", "4.7 kOhms"}, {"Package / Case", "0603"}};
  part.notes = "Reel from 2026";
  part.digikeyPartNumber = "311-4.70KHRCT-ND";
  part.vendorMetadata.provider = "digikey";
  part.vendorMetadata.providerProductNumber = "311-4.70KHRCT-ND";
  part.vendorMetadata.manufacturerPartNumber = "RC0603FR-074K7L";
  part.sku = "RC0603FR-074K7L";
  part.rackId = "sc-rack";
  part.rackSlot = "B2";
  part.rackAssignment = RackAssignmentMode::Manual;
  part.moreSlots = {{"sc-rack", "B3"}};
  part.onTheWay = 30;
  store.items().push_back(part);

  const auto path = testTempRoot() / "inventatory-stock-csv-roundtrip.csv";
  string error;
  assert(exportInventoryCsv(store, path, error));
  string text;
  assert(readCsvFile(path, text, error));
  filesystem::remove(path);
  assert(detectCsvFormat(text) == CsvFormat::Unknown);

  StockCsvColumns columns;
  assert(readStockCsvColumns(text, columns, error));
  const auto mapping = guessStockCsvMapping(columns.headers);
  assert(stockCsvFieldOf(mapping, columns.headers, "ID") == StockCsvField::InventatoryId);
  assert(stockCsvFieldOf(mapping, columns.headers, "Location") == StockCsvField::Location);
  assert(stockCsvFieldOf(mapping, columns.headers, "Manufacturer part number") == StockCsvField::ManufacturerPart);

  // Into the same inventory: the row is the same part, found by its ID.
  const auto again = parseStockCsvText(text, mapping, store);
  assert(again.ok && again.candidates.size() == 1);
  assert(again.candidates[0].hasConflict);
  assert(again.candidates[0].matchedField == "Inventatory ID");

  // Into an empty inventory with the same rack: the part comes back as it was.
  const auto fresh = parseStockCsvText(text, mapping, stockCsvTestStore());
  assert(fresh.ok && fresh.candidates.size() == 1);
  const auto& item = fresh.candidates[0].item;
  assert(!fresh.candidates[0].hasConflict);
  assert(item.id == "sc-roundtrip");
  assert(item.partName == part.partName);
  assert(item.manufacturer == "Yageo");
  assert(item.quantity == 80);
  assert(item.tags == part.tags);
  assert(item.parameters.size() == 2);
  assert(item.notes == part.notes);
  assert(item.digikeyPartNumber == part.digikeyPartNumber);
  assert(item.vendorMetadata.manufacturerPartNumber == "RC0603FR-074K7L");
  assert(item.sku == "RC0603FR-074K7L");
  assert(item.rackSlot == "B2");
  assert(item.rackId == "sc-rack");
  assert(item.onTheWay == 30 && fresh.candidates[0].backordered == 30);
}

// The header rows below copy real vendor exports; the part rows are made up.
// What people type into a spreadsheet by hand.
void testStockCsvReadsValueAndPackage() {
  const string csv =
      "Value,Qty,Footprint,Description\n"
      "10k,120,Resistor_SMD:R_0603_1608Metric,Resistor 1%\n"
      "100nF,80,0402,Capacitor 16V\n";
  StockCsvColumns columns;
  string error;
  assert(readStockCsvColumns(csv, columns, error));
  const auto store = stockCsvTestStore();
  const auto mapping = guessStockCsvMapping(columns.headers);
  assert(stockCsvMappingProblem(mapping).empty());
  const auto result = parseStockCsvText(csv, mapping, store);
  assert(result.candidates.size() == 2);
  const auto& resistor = result.candidates[0].item;
  assert(resistor.category == "Resistors");
  assert(resistor.quantity == 120);
  assert(resistor.parameters.size() == 2);
  assert(resistor.parameters[0].name == "Value" && resistor.parameters[0].value == "10k");
  assert(resistor.parameters[1].name == "Package" && resistor.parameters[1].value == "0603");
  assert(result.candidates[1].item.category == "Capacitors");
}

void testStockCsvReadsRealVendorLayouts() {
  // Mouser order history: "Mfr. #:" is the part number, not the manufacturer, and "Desc.:" names the part.
  const string mouserOrder =
      "Sales Order #:,Web Order #:,PO Number:,Line No.,Order Date:,Order Status:,Mouser #:,Mfr. #:,Desc.:,"
      "Customer #,Order Qty.,Ext. (USD),Price (USD),Status,Date,Invoice #\n"
      "100,200,200,1,31-Jan-24,Complete,71-CRCW0603-10K-E3,CRCW060310K0FKEA,"
      "Thick Film Resistors - SMD 1/10W 10K 1%,R1,100,$0.80,$0.008,100 Shipped,31-Jan-24,300\n";
  StockCsvColumns columns;
  string error;
  assert(readStockCsvColumns(mouserOrder, columns, error));
  auto mapping = guessStockCsvMapping(columns.headers, columns.samples);
  assert(stockCsvFieldOf(mapping, columns.headers, "Mouser #:") == StockCsvField::MouserPart);
  assert(stockCsvFieldOf(mapping, columns.headers, "Mfr. #:") == StockCsvField::ManufacturerPart);
  assert(stockCsvFieldOf(mapping, columns.headers, "Desc.:") == StockCsvField::PartName);
  assert(stockCsvFieldOf(mapping, columns.headers, "Order Qty.") == StockCsvField::Quantity);
  assert(stockCsvFieldOf(mapping, columns.headers, "Customer #") == StockCsvField::Skip);
  assert(stockCsvFieldOf(mapping, columns.headers, "Sales Order #:") == StockCsvField::Skip);
  const auto store = stockCsvTestStore();
  auto result = parseStockCsvText(mouserOrder, mapping, store);
  assert(result.ok && result.candidates.size() == 1 && result.warnings.empty());
  assert(result.candidates[0].item.partName == "Thick Film Resistors - SMD 1/10W 10K 1%");
  assert(result.candidates[0].item.category == "Resistors");
  assert(result.candidates[0].item.vendorMetadata.manufacturerPartNumber == "CRCW060310K0FKEA");

  // Mouser shopping cart: title lines before the header, totals and terms after the parts.
  const string mouserCart =
      ",,,,,,,,,,\n"
      "SHOPPING CART,,,,,,,,,,\n"
      "This is not an invoice,,,,,,,,,,\n"
      "18-Mar-21 11:27:07,,,,,,,,,,\n"
      ",Mouser #,Mfr. #,Manufacturer,Customer #,Description,RoHS,Lifecycle,Order Qty.,Price (USD),Ext.: (USD)\n"
      "1,511-LD1117S33CTR,LD1117S33CTR,STMicroelectronics,,LDO Voltage Regulators 3.3V 0.8A,RoHS Compliant,,10,"
      "$0.50,$5.00\n"
      "2,512-1N4148WS,1N4148WS,onsemi,,Diodes - General Purpose 100V 150mA,RoHS Compliant,,50,$0.02,$1.00\n"
      ",,,,,,,,,,\n"
      "By submitting your order you agree to these terms and conditions.,,,,,,,,,Merchandise:,$6.00\n";
  assert(readStockCsvColumns(mouserCart, columns, error));
  assert(columns.headers.size() == 11 && columns.headers[1] == "Mouser #");
  assert(columns.dataRows == 2);  // the parts, not the blank, totals and terms lines
  mapping = guessStockCsvMapping(columns.headers, columns.samples);
  assert(stockCsvFieldOf(mapping, columns.headers, "Mfr. #") == StockCsvField::ManufacturerPart);
  assert(stockCsvFieldOf(mapping, columns.headers, "Manufacturer") == StockCsvField::Manufacturer);
  result = parseStockCsvText(mouserCart, mapping, store);
  assert(result.ok && result.candidates.size() == 2);
  assert(result.warnings.empty());  // the totals and terms lines are not parts
  assert(result.candidates[1].item.quantity == 50);
  assert(result.candidates[1].sourceRow == 7);

  // A DigiKey order from 2024 on has no Manufacturer column; it still goes to the DigiKey reader, and the
  // Subtotal line is not a part.
  const string digikeyOrder =
      "\xEF\xBB\xBFIndex,DigiKey Part #,Manufacturer Part Number,Description,Customer Reference,Quantity,Backorder,"
      "Unit Price,Extended Price\n"
      "1,311-10.0KHRCT-ND,RC0603FR-0710KL,RES 10K OHM 1% 1/10W 0603,,25,0,$0.10000,$2.50\n"
      ",,,,,,,Subtotal,$2.50\n";
  assert(detectCsvFormat(digikeyOrder) == CsvFormat::DigiKeyOrder);
  const auto digikey = parseDigiKeyCsvText(digikeyOrder, {});
  assert(digikey.ok && digikey.candidates.size() == 1);
  assert(digikey.warnings.empty());
  assert(digikey.candidates[0].item.quantity == 25);
  assert(digikey.candidates[0].item.digikeyPartNumber == "311-10.0KHRCT-ND");

  // An older DigiKey cart calls the DigiKey number "Part Number"; its "-ND" ending tells it apart.
  const string digikeyCart =
      "Index,Quantity,Part Number,Description,Customer Reference,Available Quantity,Backorder Quantity,"
      "Unit Price USD,Extended Price USD,\n"
      "1,2,CP-43514-ND,CONN JACK 4COND 3.5MM R/A,,2,0,1.06000,2.12,\n";
  assert(readStockCsvColumns(digikeyCart, columns, error));
  mapping = guessStockCsvMapping(columns.headers, columns.samples);
  assert(stockCsvFieldOf(mapping, columns.headers, "Part Number") == StockCsvField::DigiKeyPart);
  result = parseStockCsvText(digikeyCart, mapping, store);
  assert(result.ok && result.candidates.size() == 1);
  assert(result.candidates[0].item.digikeyPartNumber == "CP-43514-ND");

  // LCSC spells it "Manufacture Part Number".
  const vector<string> lcsc = {
      "LCSC Part Number", "Manufacture Part Number", "Manufacturer", "Customer NO.", "Package", "Description", "RoHS",
      "Order Qty."};
  mapping = guessStockCsvMapping(lcsc);
  assert(stockCsvFieldOf(mapping, lcsc, "Manufacture Part Number") == StockCsvField::ManufacturerPart);
  assert(stockCsvFieldOf(mapping, lcsc, "Manufacturer") == StockCsvField::Manufacturer);
}

}  // namespace

void inventatory_test::registerStockCsvTests(TestList& tests) {
  tests.add("import", "StockCsvGuessesVendorOrderColumns", testStockCsvGuessesVendorOrderColumns);
  tests.add("import", "StockCsvMappingRules", testStockCsvMappingRules);
  tests.add("import", "StockCsvReadsRowsAndQuantities", testStockCsvReadsRowsAndQuantities);
  tests.add("import", "StockCsvVendorNumbersAndMatches", testStockCsvVendorNumbersAndMatches);
  tests.add("import", "StockCsvRoundTripsExport", testStockCsvRoundTripsExport);
  tests.add("import", "StockCsvSameRowsAddUpWhatIsOnTheWay", testStockCsvSameRowsAddUpWhatIsOnTheWay);
  tests.add("import", "StockCsvReadsValueAndPackage", testStockCsvReadsValueAndPackage);
  tests.add("import", "StockCsvReadsRealVendorLayouts", testStockCsvReadsRealVendorLayouts);
}
