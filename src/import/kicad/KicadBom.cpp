// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// KiCad grouped BOM parsing.

#include "import/kicad/KicadBom.h"

#include "core/inventory/Inventory.h"
#include "import/bom/BomRows.h"
#include "import/csv/CsvReader.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <unordered_map>

namespace inventatory {

using namespace std;

namespace {

struct BomColumns {
  int designator = -1;
  int footprint = -1;
  int designation = -1;
  int quantity = -1;
  int supplier = -1;
};

BomColumns mapBomColumns(const vector<string>& headers) {
  BomColumns columns;
  columns.designator = findColumn(headers, {"Designator", "Designators", "Reference", "References", "Ref", "Refs"});
  columns.footprint = findColumn(headers, {"Footprint", "Package", "Footprint Name"});
  columns.designation = findColumn(headers, {"Designation", "Value", "Comment"});
  columns.quantity = findColumn(headers, {"Quantity", "Qty", "Quantity Per PCB"});
  columns.supplier = findColumn(headers, {"Supplier and ref", "Supplier", "Supplier and ref."});
  return columns;
}

// Reference prefixes that never map to a purchasable part.
bool nonOrderablePrefix(const string& designator) {
  static const initializer_list<const char*> kPrefixes = {"tp", "h", "mh", "fid", "nt", "logo", "mk"};
  const auto lowered = toLower(trim(designator));
  if (lowered.empty()) {
    return false;
  }

  for (const auto* prefix : kPrefixes) {
    const string token(prefix);
    if (lowered.rfind(token, 0) != 0 || lowered.size() == token.size()) {
      continue;
    }
    // Only treat it as a reference prefix when digits follow, so "H1" is a
    // mounting hole while "HDR" stays a real part.
    const auto suffix = lowered.substr(token.size());
    if (all_of(suffix.begin(), suffix.end(), [](unsigned char ch) { return isdigit(ch) != 0; })) {
      return true;
    }
  }
  return false;
}

}  // namespace

bool isNonOrderableDesignator(const string& designator, const string& footprint) {
  const auto ref = trim(designator);
  const auto loweredRef = toLower(ref);
  if (ref.empty() || loweredRef.rfind("ref**", 0) == 0 || ref == "*") {
    return true;
  }
  if (nonOrderablePrefix(ref)) {
    return true;
  }

  const auto loweredFootprint = toLower(footprint);
  static const initializer_list<const char*> kFootprints = {"testpoint", "mountinghole", "fiducial", "logo",
                                                            "netie", "solderjumper"};
  return any_of(kFootprints.begin(), kFootprints.end(), [&](const char* needle) {
    string compact;
    compact.reserve(loweredFootprint.size());
    for (unsigned char ch : loweredFootprint) {
      if (isalnum(ch)) {
        compact.push_back(static_cast<char>(ch));
      }
    }
    return compact.find(needle) != string::npos;
  });
}

KicadBomFile parseKicadBomText(const string& text, const string& projectName) {
  KicadBomFile bom;
  bom.projectName = projectName;
  vector<vector<string>> rows;
  vector<size_t> rowLines;
  if (!readBomRows(text, false, rows, rowLines, bom)) return bom;

  auto columns = mapBomColumns(rows.front());
  if (columns.designator < 0 || columns.designation < 0) {
    // Another language or renamed columns: find them from the cells instead.
    BomLayout layout;
    if (!inferBomLayout(rows, layout)) {
      bom.error = "Could not find the reference and value columns in this BOM";
      return bom;
    }
    columns.designator = layout.designator;
    columns.designation = layout.value;
    columns.footprint = layout.footprint;
    columns.quantity = layout.quantity;
  }

  unordered_map<string, size_t> designatorRows;
  for (size_t rowIndex = 1; rowIndex < rows.size(); ++rowIndex) {
    const auto& row = rows[rowIndex];
    const auto sourceRow = rowLines[rowIndex];

    BomLine line;
    line.sourceRow = sourceRow;
    if (!splitBomDesignators(csvCell(row, columns.designator), line.designators)) {
      bom.warnings.push_back("Row " + to_string(sourceRow) + ": too many designators");
      continue;
    }
    line.footprint = csvCell(row, columns.footprint);
    line.designation = csvCell(row, columns.designation);
    line.supplierRef = csvCell(row, columns.supplier);
    // KiCad usually writes an explicit Quantity, but ungrouped exports omit it.
    const auto quantityText = csvCell(row, columns.quantity);
    const auto parsedQuantity = parseBomCount(quantityText);
    if (columns.quantity >= 0 && !trim(quantityText).empty() && !parsedQuantity) {
      bom.warnings.push_back("Row " + to_string(sourceRow) + ": " + line.designation +
                             " has an invalid explicit quantity");
      continue;
    }
    line.quantityPerBoard = parsedQuantity.value_or(static_cast<int>(line.designators.size()));

    if (line.designators.empty()) {
      continue;
    }

    const bool excluded = all_of(line.designators.begin(), line.designators.end(), [&](const string& ref) {
      return isNonOrderableDesignator(ref, line.footprint);
    });
    if (excluded) {
      const auto& label = line.designation.empty() ? join(line.designators, ',') : line.designation;
      bom.warnings.push_back("Row " + to_string(sourceRow) + ": " + label + " is not orderable");
      continue;
    }

    // A part with no value cannot be matched, so it is listed in the warnings and the rest still imports.
    if (line.designation.empty()) {
      bom.warnings.push_back("Row " + to_string(sourceRow) + ": no value for " + join(line.designators, ','));
      continue;
    }

    if (line.quantityPerBoard <= 0) {
      bom.warnings.push_back("Row " + to_string(sourceRow) + ": " + line.designation + " has no quantity");
      continue;
    }

    // Same rules as the Altium and EasyEDA importers: a quantity that disagrees with the designators is
    // flagged, and a designator on two rows refuses the file.
    if (!applyBomQuantity(quantityText, "Row " + to_string(sourceRow) + ": ", line, bom)) return bom;
    if (!claimBomDesignators(line, designatorRows, bom)) return bom;
    bom.lines.push_back(move(line));
  }
  finishBom(bom);
  return bom;
}

string projectNameFromPath(const filesystem::path& path) {
  auto stem = path.stem().u8string();
  replace(stem.begin(), stem.end(), '_', ' ');
  replace(stem.begin(), stem.end(), '-', ' ');
  const auto trimmed = trim(stem);
  return trimmed.empty() ? string("Untitled project") : trimmed;
}

KicadBomFile loadKicadBomFile(const filesystem::path& path) {
  string decoded;
  KicadBomFile bom;
  if (!readCsvFile(path, "BOM", decoded, bom.error)) return bom;
  return parseKicadBomText(decoded, projectNameFromPath(path));
}

}  // namespace inventatory
