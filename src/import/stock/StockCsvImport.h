// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Stock CSV import: any CSV of parts, read through a column mapping the user confirms. Covers spreadsheets, vendor
// order exports without their own reader, and Inventatory's own Export CSV.

#pragma once

#include "import/digikey/DigiKeyCsvImport.h"

#include <string>
#include <vector>

namespace inventatory {

using std::string;
using std::vector;

// What one CSV column fills in. Each field except Skip is taken by at most one column.
enum class StockCsvField {
  Skip,
  PartName,
  Quantity,
  Manufacturer,
  ManufacturerPart,
  Sku,
  Category,
  Value,
  Package,
  Location,
  DigiKeyPart,
  TmePart,
  MouserPart,
  Tags,
  Parameters,
  Notes,
  DatasheetUrl,
  ProductUrl,
  ReorderAt,
  InventatoryId,
};

// Every field in the order the mapping list offers them, Skip first.
const vector<StockCsvField>& stockCsvFields();
// Short label for the mapping list, such as "Part name" or "Not imported".
string stockCsvFieldLabel(StockCsvField field);

struct StockCsvColumns {
  vector<string> headers;
  // The first non-blank value under each header, for the mapping list.
  vector<string> samples;
  size_t dataRows = 0;
};

// Reads the header row and the samples. False with `error` when the text is no usable CSV.
bool readStockCsvColumns(const string& text, StockCsvColumns& columns, string& error);

// One field per header, guessed from the header names. Unknown headers stay Skip. `samples` (one per header, as
// readStockCsvColumns gives them) tells an older DigiKey "Part Number" column from a manufacturer part number.
vector<StockCsvField> guessStockCsvMapping(const vector<string>& headers, const vector<string>& samples = {});

// Sets `column` to `field` and clears any other column that held it. Skip never clears others.
void assignStockCsvField(vector<StockCsvField>& mapping, size_t column, StockCsvField field);

// Empty when the mapping can be imported; otherwise the reason, such as "Choose the Quantity column".
string stockCsvMappingProblem(const vector<StockCsvField>& mapping);

// Turns the rows into review candidates against the current store. Rows that cannot be read are skipped with a
// warning that names the row.
CsvImportResult parseStockCsvText(const string& text, const vector<StockCsvField>& mapping, const InventoryStore& store);

}  // namespace inventatory
