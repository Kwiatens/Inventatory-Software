// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Tells which program or store a CSV file comes from.

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace inventatory {

using std::string;
using std::vector;

enum class CsvFormat {
  Unknown,
  DigiKeyOrder,
  KicadBom,
  EasyEdaBom,
  // Designator and footprint columns, but no value column the BOM importer can read.
  BomMissingValue,
};

// Decides by the header row. Only when that is not enough does it look at the cells of the first 200 rows.
CsvFormat detectCsvFormat(const string& text);

// A terminal types a dropped file's path as keystrokes: plain, quoted, backslash-escaped or as a file:// URL,
// often with a trailing space or newline. Returns that path, or nothing when the text is not an absolute path.
std::optional<std::filesystem::path> parseDroppedPath(const string& text);

// True for "C:\..." and "\\server\...", where a backslash separates folders and escapes nothing.
bool isWindowsPath(const string& path);

// True while the keys typed so far can still turn out to be a dropped file's path. On Windows that includes a
// drive letter, which is also what a shortcut looks like.
bool mayBeDroppedPath(const string& typed, bool windows);

// The absolute path a user typed or pasted: quotes, file:// and a leading ~ are accepted, and a
// trailing separator is dropped. nullopt when the path is not absolute.
std::optional<std::filesystem::path> parseTypedPath(const string& text, const std::filesystem::path& home);

// True when the columns can belong to a supplier's order, whose parts go into stock. A list with designators
// is a BOM: nobody bought those parts yet. An order counts backorders, or names DigiKey's numbers beside the
// makers. A parts list with only the makers must not pass. Shared by the detector and the DigiKey reader.
bool canBeSupplierOrder(const vector<string>& headers);

// True when the header row is an Altium BOM. Shared by the detector and the BOM dispatch.
bool hasAltiumBomHeaders(const vector<string>& headers);

}  // namespace inventatory
