// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Stock CSV import through a user-confirmed column mapping.

#include "import/stock/StockCsvImport.h"

#include "core/bom/BomMatch.h"
#include "core/text/AsciiText.h"
#include "core/vendor/VendorPurchase.h"
#include "import/csv/CsvReader.h"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <limits>
#include <optional>
#include <set>
#include <unordered_map>

namespace inventatory {

using namespace std;

namespace {

struct FieldAliases {
  StockCsvField field;
  vector<const char*> aliases;  // a vector, since an initializer_list member would dangle
};

// Header names that suggest a field. The first column that matches takes it. Inventatory's own export headers come
// first in each list, so its file maps completely without changes.
const vector<FieldAliases>& fieldAliases() {
  static const vector<FieldAliases> aliases = {
      {StockCsvField::InventatoryId, {"ID", "Inventatory ID"}},
      {StockCsvField::PartName,
       {"Part name", "Name", "Part", "Description", "Product Description", "Desc", "Component", "Item", "Opis",
        "Nazwa"}},
      {StockCsvField::Quantity,
       {"Quantity", "Qty", "Qty.", "Order Qty", "Order Qty.", "Ordered Qty", "Quantity Ordered", "Shipped Qty",
        "Stock", "On hand", "Count", "Amount", "Ilosc", "Ilość"}},
      {StockCsvField::Manufacturer, {"Manufacturer", "Mfr", "Mfr.", "Maker", "Brand", "Producent"}},
      // "Mfr. #:" (Mouser) reads as "mfr number", so it never falls to the Manufacturer name above.
      // "Manufacture Part Number" is LCSC's spelling.
      {StockCsvField::ManufacturerPart,
       {"Manufacturer part number", "Manufacturer Part", "Mfr Part Number", "Mfr. #", "Mfr. No:", "Mfr No", "MPN",
        "Mfg Part Number", "Manufacture Part Number", "Part Number", "Nr producenta"}},
      {StockCsvField::Sku, {"SKU"}},
      {StockCsvField::Category, {"Category", "Type", "Kategoria"}},
      {StockCsvField::Value, {"Value", "Wartosc", "Wartość"}},
      {StockCsvField::Package, {"Package", "Package / Case", "Case", "Footprint", "Obudowa"}},
      {StockCsvField::Location, {"Location", "Storage", "Place", "Bin", "Slot", "Rack", "Lokalizacja"}},
      {StockCsvField::DigiKeyPart,
       {"DigiKey part", "Digi-Key Part Number", "DigiKey Part Number", "Digi-Key Part #", "Nr kat. DigiKey"}},
      {StockCsvField::TmePart, {"TME part", "TME symbol", "Symbol", "TME Part Number"}},
      {StockCsvField::MouserPart, {"Mouser part", "Mouser No:", "Mouser No", "Mouser #", "Mouser Part Number"}},
      {StockCsvField::Tags, {"Tags", "Tag"}},
      {StockCsvField::Parameters, {"Parameters"}},
      {StockCsvField::Notes, {"Notes", "Note", "Comment", "Comments", "Uwagi", "Description", "Product Description", "Desc", "Opis"}},
      {StockCsvField::DatasheetUrl, {"Datasheet URL", "Datasheet"}},
      {StockCsvField::ProductUrl, {"Product URL", "URL", "Link", "Product link"}},
      {StockCsvField::ReorderAt, {"Reorder at", "Reorder level", "Min stock", "Minimum stock"}},
  };
  return aliases;
}

// A header compared without case, spaces or punctuation, with "#" read as "number": "Mfr. #:" is "mfrnumber" and
// "DigiKey Part #" is "digikeypartnumber". Plain normalizing would turn "Mfr. #:" into the manufacturer's "mfr".
string headerKey(const string& header) {
  string spelled;
  for (const char ch : header) {
    if (ch == '#') {
      spelled += " number ";
    } else {
      spelled.push_back(ch);
    }
  }
  return normalizeKey(spelled);
}

bool headerIsAlias(const string& header, const char* alias) { return headerKey(header) == headerKey(alias); }

bool headerIsKnown(const string& header) {
  for (const auto& entry : fieldAliases()) {
    for (const auto* alias : entry.aliases) {
      if (headerIsAlias(header, alias)) return true;
    }
  }
  return false;
}

// Some exports open with title lines ("SHOPPING CART", a date) before the column names. The header is the row among
// the first ones with the most known column names; the first row wins ties and is used when no row has any.
size_t headerRowOf(const vector<vector<string>>& rows) {
  constexpr size_t kRowsSearched = 30;
  size_t best = 0;
  size_t bestKnown = 0;
  for (size_t index = 0; index < rows.size() && index < kRowsSearched; ++index) {
    const auto known = static_cast<size_t>(count_if(rows[index].begin(), rows[index].end(), headerIsKnown));
    if (known > bestKnown) {
      best = index;
      bestKnown = known;
    }
  }
  return best;
}

bool hasText(const vector<string>& row) {
  return any_of(row.begin(), row.end(), [](const string& value) { return !trim(value).empty(); });
}

bool endsWithDigiKeySuffix(const string& value) {
  const auto text = toLower(trim(value));
  return text.size() > 3 && text.compare(text.size() - 3, 3, "-nd") == 0;
}

int columnOf(const vector<StockCsvField>& mapping, StockCsvField field) {
  const auto it = find(mapping.begin(), mapping.end(), field);
  return it == mapping.end() ? -1 : static_cast<int>(it - mapping.begin());
}

// Whole pieces: "120", "1,000", "1 000", "25 pcs". Decimal and negative values are refused.
optional<int> parseStockQuantity(const string& value) {
  auto text = toLower(trim(value));
  for (const char* suffix : {"pcs", "pc", "szt", "ea"}) {
    const string ending(suffix);
    if (text.size() > ending.size() && text.compare(text.size() - ending.size(), ending.size(), ending) == 0) {
      text = trim(text.substr(0, text.size() - ending.size()));
      if (!text.empty() && text.back() == '.') text.pop_back();
      break;
    }
  }
  if (text.empty()) return nullopt;

  // Group separators are accepted only between groups of three digits, so "1,5" is refused rather than read as 15.
  string digits;
  size_t groupLength = 0;
  bool sawSeparator = false;
  for (size_t index = 0; index < text.size(); ++index) {
    const unsigned char ch = static_cast<unsigned char>(text[index]);
    if (isdigit(ch) != 0) {
      digits.push_back(static_cast<char>(ch));
      ++groupLength;
      continue;
    }
    if (ch != ',' && ch != ' ') return nullopt;
    if (groupLength == 0 || (sawSeparator && groupLength != 3) || (!sawSeparator && groupLength > 3)) return nullopt;
    sawSeparator = true;
    groupLength = 0;
  }
  if (digits.empty() || (sawSeparator && groupLength != 3)) return nullopt;

  int result = 0;
  for (const char ch : digits) {
    const int digit = ch - '0';
    if (result > (numeric_limits<int>::max() - digit) / 10) return nullopt;
    result = result * 10 + digit;
  }
  return result;
}

vector<string> splitTags(const string& value) {
  vector<string> tags;
  string current;
  const auto flush = [&] {
    const auto tag = trim(current);
    current.clear();
    if (tag.empty()) return;
    const bool exists = any_of(tags.begin(), tags.end(), [&](const string& known) { return toLower(known) == toLower(tag); });
    if (!exists) tags.push_back(tag);
  };
  for (const char ch : value) {
    if (ch == ';' || ch == ',') {
      flush();
    } else {
      current.push_back(ch);
    }
  }
  flush();
  return tags;
}

string importedIdFrom(const string& source) {
  string cleaned;
  for (const unsigned char ch : source) {
    if (isalnum(ch) != 0) {
      cleaned.push_back(static_cast<char>(tolower(ch)));
    } else if (!cleaned.empty() && cleaned.back() != '-') {
      cleaned.push_back('-');
    }
    if (cleaned.size() >= 40) break;
  }
  while (!cleaned.empty() && cleaned.back() == '-') cleaned.pop_back();
  if (cleaned.empty()) cleaned = "csv-import";
  return cleaned + "-" + makeId().substr(0, 8);
}

void addVendorRecord(InventoryItem& item, const string& provider, const string& number) {
  if (number.empty()) return;
  if (item.vendorMetadata.provider.empty()) {
    item.vendorMetadata.provider = provider;
    item.vendorMetadata.providerProductNumber = number;
    return;
  }
  VendorProductMetadata source;
  source.provider = provider;
  source.providerProductNumber = number;
  item.vendorSources.push_back(move(source));
}

struct ExistingIndex {
  unordered_map<string, const InventoryItem*> byId;
  unordered_map<string, const InventoryItem*> byDigiKey;
  unordered_map<string, const InventoryItem*> byTme;
  unordered_map<string, const InventoryItem*> byMouser;
  unordered_map<string, const InventoryItem*> byPartNumber;
};

ExistingIndex indexItems(const vector<InventoryItem>& items) {
  ExistingIndex index;
  const auto add = [](unordered_map<string, const InventoryItem*>& map, const string& key, const InventoryItem& item) {
    const auto normalized = toLower(trim(key));
    if (!normalized.empty()) map.emplace(normalized, &item);
  };
  for (const auto& item : items) {
    add(index.byId, item.id, item);
    add(index.byDigiKey, item.digikeyPartNumber, item);
    add(index.byTme, tmeProductSymbol(item), item);
    add(index.byMouser, mouserPartNumberOf(item), item);
    add(index.byPartNumber, item.sku, item);
    add(index.byPartNumber, item.vendorMetadata.manufacturerPartNumber, item);
  }
  return index;
}

void findExistingPart(CsvImportCandidate& candidate, const string& fileId, const string& manufacturerPart,
                      const ExistingIndex& index) {
  const auto lookup = [&](const unordered_map<string, const InventoryItem*>& map, const string& key,
                          const char* field) {
    const auto normalized = toLower(trim(key));
    if (normalized.empty()) return false;
    const auto it = map.find(normalized);
    if (it == map.end()) return false;
    candidate.hasConflict = true;
    candidate.existingItemId = it->second->id;
    candidate.existingPartName = it->second->partName;
    candidate.existingQuantity = it->second->quantity;
    candidate.matchedField = field;
    return true;
  };
  const auto& item = candidate.item;
  if (lookup(index.byId, fileId, "Inventatory ID")) return;
  if (lookup(index.byDigiKey, item.digikeyPartNumber, "DigiKey part")) return;
  if (lookup(index.byTme, tmeProductSymbol(item), "TME part")) return;
  if (lookup(index.byMouser, mouserPartNumberOf(item), "Mouser part")) return;
  if (lookup(index.byPartNumber, manufacturerPart, "Manufacturer part")) return;
  lookup(index.byPartNumber, item.sku, "SKU");
}

// Key that makes two rows of one file the same part; empty when the row names no identifier.
string duplicateKey(const string& fileId, const InventoryItem& item, const string& manufacturerPart) {
  if (!trim(fileId).empty()) return "id:" + toLower(trim(fileId));
  if (!trim(item.digikeyPartNumber).empty()) return "dk:" + toLower(trim(item.digikeyPartNumber));
  if (const auto tme = tmeProductSymbol(item); !tme.empty()) return "tme:" + toLower(tme);
  if (const auto mouser = mouserPartNumberOf(item); !mouser.empty()) return "mouser:" + toLower(mouser);
  if (!trim(manufacturerPart).empty()) return "mpn:" + toLower(trim(manufacturerPart));
  return {};
}

}  // namespace

const vector<StockCsvField>& stockCsvFields() {
  static const vector<StockCsvField> fields = {
      StockCsvField::Skip,        StockCsvField::PartName,     StockCsvField::Quantity,
      StockCsvField::Manufacturer, StockCsvField::ManufacturerPart, StockCsvField::Sku,
      StockCsvField::Category,    StockCsvField::Value,        StockCsvField::Package,
      StockCsvField::Location,    StockCsvField::DigiKeyPart,
      StockCsvField::TmePart,     StockCsvField::MouserPart,   StockCsvField::Tags,
      StockCsvField::Parameters,  StockCsvField::Notes,        StockCsvField::DatasheetUrl,
      StockCsvField::ProductUrl,  StockCsvField::ReorderAt,    StockCsvField::InventatoryId,
  };
  return fields;
}

string stockCsvFieldLabel(StockCsvField field) {
  switch (field) {
    case StockCsvField::Skip: return "Not imported";
    case StockCsvField::PartName: return "Part name";
    case StockCsvField::Quantity: return "Quantity";
    case StockCsvField::Manufacturer: return "Manufacturer";
    case StockCsvField::ManufacturerPart: return "Manufacturer part";
    case StockCsvField::Sku: return "SKU";
    case StockCsvField::Category: return "Category";
    case StockCsvField::Value: return "Value";
    case StockCsvField::Package: return "Package";
    case StockCsvField::Location: return "Location";
    case StockCsvField::DigiKeyPart: return "DigiKey part";
    case StockCsvField::TmePart: return "TME part";
    case StockCsvField::MouserPart: return "Mouser part";
    case StockCsvField::Tags: return "Tags";
    case StockCsvField::Parameters: return "Parameters";
    case StockCsvField::Notes: return "Notes";
    case StockCsvField::DatasheetUrl: return "Datasheet URL";
    case StockCsvField::ProductUrl: return "Product URL";
    case StockCsvField::ReorderAt: return "Reorder at";
    case StockCsvField::InventatoryId: return "Inventatory ID";
  }
  return "Not imported";
}

bool readStockCsvColumns(const string& text, StockCsvColumns& columns, string& error) {
  columns = {};
  error.clear();
  if (text.size() > kMaximumCsvInputBytes) {
    error = "CSV import exceeds the 25 MiB safety limit";
    return false;
  }
  const auto cleaned = stripByteOrderMark(text);
  const auto rows = parseCsv(cleaned, sniffDelimiter(cleaned), error);
  if (!error.empty()) return false;
  const auto headerRow = headerRowOf(rows);
  if (rows.size() < headerRow + 2 || rows[headerRow].empty()) {
    error = "CSV does not contain a header and product rows";
    return false;
  }
  columns.headers = rows[headerRow];
  for (auto& header : columns.headers) header = trim(header);
  columns.samples.assign(columns.headers.size(), string());
  // Rows are counted by the columns the importer knows, so totals and notes under other columns are left out.
  vector<size_t> knownColumns;
  for (size_t column = 0; column < columns.headers.size(); ++column) {
    if (headerIsKnown(columns.headers[column])) knownColumns.push_back(column);
  }
  for (size_t rowIndex = headerRow + 1; rowIndex < rows.size(); ++rowIndex) {
    const auto& row = rows[rowIndex];
    const bool counted = knownColumns.empty() ? hasText(row) : any_of(knownColumns.begin(), knownColumns.end(),
                                                                      [&](size_t column) {
                                                                        return !csvCell(row, static_cast<int>(column)).empty();
                                                                      });
    if (counted) ++columns.dataRows;
    for (size_t column = 0; column < columns.headers.size(); ++column) {
      if (columns.samples[column].empty()) columns.samples[column] = csvCell(row, static_cast<int>(column));
    }
  }
  if (columns.dataRows == 0) {
    error = "CSV does not contain a header and product rows";
    return false;
  }
  return true;
}

vector<StockCsvField> guessStockCsvMapping(const vector<string>& headers, const vector<string>& samples) {
  vector<StockCsvField> mapping(headers.size(), StockCsvField::Skip);
  for (const auto& entry : fieldAliases()) {
    // Alias order wins over column order, so "Part name" beats an earlier "Description" column.
    for (const auto* alias : entry.aliases) {
      int found = -1;
      for (size_t column = 0; column < headers.size(); ++column) {
        if (mapping[column] == StockCsvField::Skip && headerIsAlias(headers[column], alias)) {
          found = static_cast<int>(column);
          break;
        }
      }
      if (found >= 0) {
        mapping[static_cast<size_t>(found)] = entry.field;
        break;
      }
    }
  }
  // Older DigiKey orders call their own number "Part Number". DigiKey numbers end in "-ND".
  const auto manufacturerPart = columnOf(mapping, StockCsvField::ManufacturerPart);
  if (manufacturerPart >= 0 && columnOf(mapping, StockCsvField::DigiKeyPart) < 0 &&
      static_cast<size_t>(manufacturerPart) < samples.size() &&
      endsWithDigiKeySuffix(samples[static_cast<size_t>(manufacturerPart)])) {
    mapping[static_cast<size_t>(manufacturerPart)] = StockCsvField::DigiKeyPart;
  }
  return mapping;
}

void assignStockCsvField(vector<StockCsvField>& mapping, size_t column, StockCsvField field) {
  if (column >= mapping.size()) return;
  if (field != StockCsvField::Skip) {
    for (auto& other : mapping) {
      if (other == field) other = StockCsvField::Skip;
    }
  }
  mapping[column] = field;
}

string stockCsvMappingProblem(const vector<StockCsvField>& mapping) {
  if (columnOf(mapping, StockCsvField::Quantity) < 0) return "Choose the Quantity column";
  const bool named = any_of(mapping.begin(), mapping.end(), [](StockCsvField field) {
    return field == StockCsvField::PartName || field == StockCsvField::ManufacturerPart ||
           field == StockCsvField::Sku || field == StockCsvField::DigiKeyPart || field == StockCsvField::TmePart ||
           field == StockCsvField::MouserPart || field == StockCsvField::Value;
  });
  if (!named) return "Choose a Part name or part number column";
  return {};
}

CsvImportResult parseStockCsvText(const string& text, const vector<StockCsvField>& mapping, const InventoryStore& store) {
  CsvImportResult result;
  if (text.size() > kMaximumCsvInputBytes) {
    result.error = "CSV import exceeds the 25 MiB safety limit";
    return result;
  }
  if (const auto problem = stockCsvMappingProblem(mapping); !problem.empty()) {
    result.error = problem;
    return result;
  }
  string parseError;
  const auto cleaned = stripByteOrderMark(text);
  const auto rows = parseCsv(cleaned, sniffDelimiter(cleaned), parseError);
  if (!parseError.empty()) {
    result.error = parseError;
    return result;
  }
  const auto headerRow = headerRowOf(rows);
  if (rows.size() < headerRow + 2) {
    result.error = "CSV does not contain a header and product rows";
    return result;
  }
  if (rows[headerRow].size() != mapping.size()) {
    result.error = "The CSV columns changed since they were matched";
    return result;
  }

  const auto cell = [&](const vector<string>& row, StockCsvField field) { return csvCell(row, columnOf(mapping, field)); };
  const auto index = indexItems(store.items());
  set<string> claimedSlots;  // "rackId/slot" taken by an earlier row of this file
  const auto now = time(nullptr);

  vector<CsvImportCandidate> candidates;
  unordered_map<string, size_t> byKey;
  for (size_t rowIndex = headerRow + 1; rowIndex < rows.size(); ++rowIndex) {
    const auto& row = rows[rowIndex];
    const auto sourceRow = rowIndex + 1;
    if (!hasText(row)) continue;

    const auto manufacturerPart = cell(row, StockCsvField::ManufacturerPart);
    const auto sku = cell(row, StockCsvField::Sku);
    const auto digikeyPart = cell(row, StockCsvField::DigiKeyPart);
    const auto tmePart = cell(row, StockCsvField::TmePart);
    const auto mouserPart = cell(row, StockCsvField::MouserPart);
    const auto fileId = cell(row, StockCsvField::InventatoryId);
    const auto quantityText = cell(row, StockCsvField::Quantity);
    const auto name = cell(row, StockCsvField::PartName);
    const auto value = cell(row, StockCsvField::Value);
    // KiCad writes "Resistor_SMD:R_0603_1608Metric".
    const auto packageText = cell(row, StockCsvField::Package);
    const auto package = packageText.find(':') == string::npos ? packageText : packageFromFootprint(packageText);

    // Totals and notes ("Subtotal", "Merchandise:", terms lines) name no part and give no quantity. They are not
    // parts, so they are passed over without a warning.
    const bool namesPart = !name.empty() || !manufacturerPart.empty() || !sku.empty() || !digikeyPart.empty() ||
                           !tmePart.empty() || !mouserPart.empty() || !value.empty();
    if (!namesPart && quantityText.empty()) continue;

    const auto quantity = parseStockQuantity(quantityText);
    if (!quantity) {
      result.warnings.push_back("Skipped row " + to_string(sourceRow) + ": the quantity is not a whole number");
      continue;
    }

    CsvImportCandidate candidate;
    candidate.sourceRow = sourceRow;
    auto& item = candidate.item;

    item.partName = name;
    if (item.partName.empty() && !value.empty()) item.partName = trim(value + " " + package);
    for (const auto* fallback : {&manufacturerPart, &sku, &digikeyPart, &tmePart, &mouserPart}) {
      if (!item.partName.empty()) break;
      item.partName = *fallback;
    }
    if (item.partName.empty()) {
      result.warnings.push_back("Skipped row " + to_string(sourceRow) + ": no part name or part number");
      continue;
    }

    item.quantity = *quantity;
    item.manufacturer = cell(row, StockCsvField::Manufacturer);
    item.category = cell(row, StockCsvField::Category);
    item.notes = cell(row, StockCsvField::Notes);
    if (item.category.empty()) item.category = inferCategoryFromDescription(item.partName);
    if (item.category == "Unsorted") item.category = inferCategoryFromDescription(item.notes);
    // A manufacturer part number also identifies the part, the way a DigiKey order import stores it.
    item.sku = sku.empty() ? manufacturerPart : sku;
    item.vendorMetadata.manufacturerPartNumber = manufacturerPart;
    item.digikeyPartNumber = digikeyPart;
    addVendorRecord(item, "digikey", digikeyPart);
    addVendorRecord(item, "tme", tmePart);
    addVendorRecord(item, "mouser", mouserPart);
    item.tags = splitTags(cell(row, StockCsvField::Tags));
    if (columnOf(mapping, StockCsvField::Parameters) >= 0) {
      item.parameters = deserializeParametersFromStorage(cell(row, StockCsvField::Parameters));
    }
    for (const auto& [parameter, text] : {pair<const char*, string>{"Value", value}, {"Package", package}}) {
      const bool known = any_of(item.parameters.begin(), item.parameters.end(), [name = string(parameter)](const Parameter& each) { return each.name == name; });
      if (!text.empty() && !known) item.parameters.push_back({parameter, text});
    }
    item.datasheetUrl = cell(row, StockCsvField::DatasheetUrl);
    item.productUrl = cell(row, StockCsvField::ProductUrl);
    if (item.productUrl.empty() && !digikeyPart.empty()) item.productUrl = digiKeySearchUrl(digikeyPart);
    if (const auto reorder = cell(row, StockCsvField::ReorderAt); !reorder.empty()) {
      if (const auto threshold = parseStockQuantity(reorder)) {
        item.reorderThreshold = *threshold;
      } else {
        candidate.warnings.push_back("Reorder at is not a whole number, so the global level is used");
      }
    }
    item.syncStatus = hasVendorRecord(item) ? "needs_metadata" : kManualSyncStatus;
    item.lastUpdated = now;
    item.createdAt = now;
    // The file's own ID is kept when it is free, so an exported inventory comes back with the same IDs.
    item.id = !trim(fileId).empty() && store.findById(trim(fileId)) == nullptr ? trim(fileId)
                                                                                : importedIdFrom(item.partName);

    // Location: a rack slot such as R1-A1 places the part there; any other text is a place name.
    item.location = "Import Inbox";
    if (const auto location = cell(row, StockCsvField::Location); !location.empty()) {
      StorageChoice choice;
      string locationError;
      if (resolveStorageInput(store, item, location, choice, locationError)) {
        const auto slotKey = choice.rackId + "/" + choice.slot;
        if (choice.kind == StorageChoice::Kind::Slot && claimedSlots.count(slotKey) != 0) {
          candidate.warnings.push_back(choice.display + " is used by an earlier row, so a free slot is chosen");
        } else {
          if (choice.kind == StorageChoice::Kind::Slot) claimedSlots.insert(slotKey);
          applyStorageChoice(item, choice);
        }
      } else {
        candidate.warnings.push_back(locationError + ", so a free slot is chosen");
      }
    }

    findExistingPart(candidate, fileId, manufacturerPart, index);

    const auto key = duplicateKey(fileId, item, manufacturerPart);
    if (const auto existing = key.empty() ? byKey.end() : byKey.find(key); existing != byKey.end()) {
      auto& merged = candidates[existing->second];
      merged.item.quantity = merged.item.quantity > numeric_limits<int>::max() - item.quantity
                                 ? numeric_limits<int>::max()
                                 : merged.item.quantity + item.quantity;
      merged.warnings.push_back("Merged duplicate part from row " + to_string(sourceRow));
      continue;
    }
    if (!key.empty()) byKey.emplace(key, candidates.size());
    candidates.push_back(move(candidate));
  }

  if (candidates.empty()) {
    result.error = "No row could be imported with these columns";
    return result;
  }
  result.candidates = move(candidates);
  result.ok = true;
  return result;
}

}  // namespace inventatory
