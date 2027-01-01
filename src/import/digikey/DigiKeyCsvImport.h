// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "core/inventory/Inventory.h"

#include <filesystem>
#include <string>
#include <vector>

namespace inventatory {

namespace filesystem = std::filesystem;
using std::filesystem::path;
using std::string;
using std::vector;

struct CsvImportCandidate {
  InventoryItem item;
  size_t sourceRow = 0;
  bool hasConflict = false;
  string existingItemId;
  string existingPartName;
  string matchedField;
  int existingQuantity = 0;
  int backordered = 0;  // ordered as well, but not in the bag. The review can count them in.
  vector<string> warnings;
};

struct CsvImportResult {
  bool ok = false;
  string error;
  vector<string> warnings;
  vector<CsvImportCandidate> candidates;
  // Parts of which nothing has arrived yet. They are not among the candidates.
  // The same for the same order, also when the file is downloaded again after the backorder has arrived.
  string fingerprint;
};

// "Resistors" for "RES 10K OHM 1% 1/10W 0603". Empty when the description doesn't say.
string inferCategoryFromDescription(const string& description);

CsvImportResult parseDigiKeyCsvText(const string& text, const vector<InventoryItem>& existingItems);

void mergeImportedMetadata(InventoryItem& target, const InventoryItem& source);

}  // namespace inventatory
