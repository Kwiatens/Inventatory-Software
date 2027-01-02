// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "import/csv/CsvFormat.h"

#include "import/bom/BomRows.h"
#include "import/csv/CsvReader.h"
#include "core/inventory/Inventory.h"

#include <algorithm>
#include <cctype>

namespace inventatory {

using namespace std;

namespace {

bool hasKicadHeaders(const vector<string>& headers) {
  const bool designator = findColumn(headers,
                                     {"Designator", "Designators", "Reference", "References", "Ref", "Refs"}) >= 0;
  const bool value = findColumn(headers, {"Designation", "Value", "Comment"}) >= 0;
  const bool footprint = findColumn(headers, {"Footprint", "Package", "Footprint Name"}) >= 0;
  return designator && value && footprint;
}

// EasyEDA exports name the value column "Name", and always carry Designator and Footprint.
bool hasEasyEdaHeaders(const vector<string>& headers) {
  return findColumn(headers, {"Designator"}) >= 0 && findColumn(headers, {"Footprint"}) >= 0 &&
         findColumn(headers, {"Name"}) >= 0;
}

// EasyEDA Pro: KiCad-style value columns plus Supplier or Manufacturer Part. Checked before KiCad.
bool hasEasyEdaProHeaders(const vector<string>& headers) {
  return findColumn(headers, {"Designator"}) >= 0 && findColumn(headers, {"Footprint"}) >= 0 &&
         findColumn(headers, {"Name", "Value", "Comment"}) >= 0 &&
         findColumn(headers, {"Supplier Part", "Manufacturer Part"}) >= 0;
}

// BOM-shaped header with no usable value column; reported as a BOM problem.
bool hasBomHeadersWithoutValue(const vector<string>& headers) {
  const bool designator = findColumn(headers,
                                     {"Designator", "Designators", "Reference", "References", "Ref", "Refs"}) >= 0;
  const bool footprint = findColumn(headers, {"Footprint", "Package", "Footprint Name"}) >= 0;
  return designator && footprint && !hasEasyEdaHeaders(headers);
}

bool hasDigiKeyPartColumn(const vector<string>& headers) {
  return findColumn(headers, {"Digi-Key Part Number", "DigiKey Part Number", "DigiKey Part", "Nr kat. DigiKey",
                              "Digi-Key Part #"}) >= 0;
}

bool hasDigiKeyHeaders(const vector<string>& headers) {
  const bool manufacturerPart = findColumn(headers, {"Manufacturer Part Number", "Mfr Part Number",
                                                     "Manufacturer Part #", "Nr producenta"}) >= 0;
  const bool description = findColumn(headers, {"Description", "Opis", "Product Description"}) >= 0;
  const bool quantity = findColumn(headers, {"Quantity", "Qty", "Ilość", "Ilosc"}) >= 0;
  return hasDigiKeyPartColumn(headers) && manufacturerPart && description && quantity && canBeSupplierOrder(headers);
}

}  // namespace

bool canBeSupplierOrder(const vector<string>& headers) {
  const bool designator = findColumn(headers,
                                     {"Reference", "References", "Reference(s)", "Ref", "Refs", "Ref Des", "RefDes",
                                      "Part Reference", "Part References", "Parts", "Oznaczenie", "Oznaczenia"}) >= 0 ||
                          any_of(headers.begin(), headers.end(), [](const string& header) {
                            return toLower(header).find("designator") != string::npos;
                          });
  const bool manufacturer = findColumn(headers, {"Manufacturer", "Producent", "Mfr"}) >= 0;
  const bool backorder = findColumn(headers, {"Backorder", "Backorder Quantity", "Niezrealizowana pozycja zamówienia",
                                              "Niezrealizowana pozycja zamowienia"}) >= 0;
  return !designator && (backorder || (manufacturer && hasDigiKeyPartColumn(headers)));
}

// Altium BOM headers overlap KiCad's, so a file is Altium only with a header KiCad does not
// write (LibRef or DesignItemId, or Description beside a supplier or manufacturer part). Anything
// in doubt is KiCad. Keep the aliases in step with AltiumBom.cpp; "Qty" and "Supplier Part" are
// left out on purpose.
bool hasAltiumBomHeaders(const vector<string>& headers) {
  if (findColumn(headers, {"Designator"}) < 0 || findColumn(headers, {"Comment", "Description"}) < 0) {
    return false;
  }
  if (findColumn(headers, {"Ref", "Reference", "Qty", "Cmp name"}) >= 0) {
    return false;
  }
  // Altium components often carry a Value parameter, so Value alone does not mean KiCad.
  if (findColumn(headers, {"LibRef", "DesignItemId"}) >= 0) {
    return true;
  }
  // Part-number parameters KiCad does not write; keep in step with AltiumBom.cpp.
  if (findColumn(headers, {"MPN", "Mfr Part Number", "Mfg Part Number", "LCSC Part #", "LCSC Part Number"}) >= 0) {
    return true;
  }
  if (findColumn(headers, {"Value"}) >= 0) {
    return false;
  }
  return findColumn(headers, {"Description"}) >= 0 &&
         findColumn(headers, {"Supplier 1", "Supplier Name 1", "Supplier", "Supplier Part Number 1",
                              "Supplier Part Number", "Manufacturer Part Number 1", "Manufacturer Part Number"}) >= 0;
}

optional<filesystem::path> parseDroppedPath(const string& text) {
  string value = text;
  const auto isSpace = [](unsigned char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
  while (!value.empty() && isSpace(static_cast<unsigned char>(value.back()))) value.pop_back();
  size_t start = 0;
  while (start < value.size() && isSpace(static_cast<unsigned char>(value[start]))) ++start;
  value.erase(0, start);
  if (value.size() >= 2 && (value.front() == '\'' || value.front() == '"') && value.back() == value.front()) {
    value = value.substr(1, value.size() - 2);
  }
  const bool url = value.rfind("file://", 0) == 0;
  if (url) value.erase(0, 7);
  // "file:///C:/parts.csv"
  if (url && value.size() > 1 && value.front() == '/' && isWindowsPath(value.substr(1))) value.erase(0, 1);
  const bool windows = isWindowsPath(value);
  string path;
  for (size_t index = 0; index < value.size(); ++index) {
    const char ch = value[index];
    if (url && ch == '%' && index + 2 < value.size() && isxdigit(static_cast<unsigned char>(value[index + 1])) &&
        isxdigit(static_cast<unsigned char>(value[index + 2]))) {
      path.push_back(static_cast<char>(stoi(value.substr(index + 1, 2), nullptr, 16)));
      index += 2;
    } else if (!url && !windows && ch == '\\' && index + 1 < value.size()) {
      path.push_back(value[++index]);
    } else {
      path.push_back(ch);
    }
  }
  if (path.size() < 2 || (path.front() != '/' && !windows)) return nullopt;
  return filesystem::u8path(path);
}

bool isWindowsPath(const string& path) {
  const bool drive = path.size() > 2 && isalpha(static_cast<unsigned char>(path[0])) != 0 && path[1] == ':' &&
                     (path[2] == '\\' || path[2] == '/');
  return drive || (path.size() > 2 && path.rfind("\\\\", 0) == 0);
}

bool mayBeDroppedPath(const string& typed, bool windows) {
  if (typed.empty()) return false;
  const char first = typed.front();
  if (first == '/' || first == '\'' || first == '"') return true;
  if (!windows) return false;
  if (first == '\\') return true;
  return isalpha(static_cast<unsigned char>(first)) != 0 && (typed.size() == 1 || typed[1] == ':');
}

optional<filesystem::path> parseTypedPath(const string& text, const filesystem::path& home) {
  auto value = trim(text);
  optional<filesystem::path> path;
  if (!home.empty() && (value == "~" || value.rfind("~/", 0) == 0 || value.rfind("~\\", 0) == 0)) {
    path = value.size() <= 2 ? home : home / filesystem::u8path(value.substr(2));
  } else {
#ifdef _WIN32
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') value = value.substr(1, value.size() - 2);
    path = filesystem::u8path(value);
#else
    path = value == "/" ? filesystem::path(value) : parseDroppedPath(value);
#endif
  }
  if (!path || !path->is_absolute()) return nullopt;
  auto normal = path->lexically_normal();
  if (!normal.has_filename() && normal != normal.root_path()) normal = normal.parent_path();
  return normal;
}

CsvFormat detectCsvFormat(const string& text) {
  const auto cleaned = stripByteOrderMark(text);
  string error;
  const auto rows = parseCsv(cleaned, sniffDelimiter(cleaned), error, 1);
  if (!error.empty() || rows.empty()) {
    return CsvFormat::Unknown;
  }

  // KiCad is checked after EasyEDA: its Value and Quantity columns overlap DigiKey's, but only
  // a BOM has Designator plus Footprint.
  if (hasEasyEdaProHeaders(rows.front())) {
    return CsvFormat::EasyEdaBom;
  }
  if (hasKicadHeaders(rows.front())) {
    return CsvFormat::KicadBom;
  }
  if (hasEasyEdaHeaders(rows.front())) {
    return CsvFormat::EasyEdaBom;
  }
  // Altium 365 exports have no Footprint column, so the checks above miss them.
  if (hasAltiumBomHeaders(rows.front())) {
    return CsvFormat::KicadBom;
  }
  if (hasDigiKeyHeaders(rows.front())) {
    return CsvFormat::DigiKeyOrder;
  }
  // Other languages or renamed columns: a table whose cells look like a BOM is one.
  const auto sample = parseCsv(cleaned, sniffDelimiter(cleaned), error, 200);
  BomLayout layout;
  if (error.empty() && inferBomLayout(sample, layout)) {
    return CsvFormat::KicadBom;
  }
  if (hasBomHeadersWithoutValue(rows.front())) {
    return CsvFormat::BomMissingValue;
  }
  return CsvFormat::Unknown;
}

}  // namespace inventatory
