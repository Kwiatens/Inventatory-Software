// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

// Inventatory - one CSV import, from the opened file to the closing DigiKey sync question.
//
// Only the main loop reads or writes it. The next file and a cancelled or finished import reset it in
// AppImportActions.cpp. It names items of the open inventory and holds copies of it, so it also starts
// over when another inventory is loaded, in App::startPagesOver().
// The sync that is running is work, not review state: its future, cancel flag and generation stay in App.

#include "core/inventory/Inventory.h"
#include "import/digikey/DigiKeyCsvImport.h"

#include <cstddef>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

namespace inventatory {

struct ImportReview {
  // Reviewing the rows
  std::filesystem::path sourcePath;
  bool stageActive = false;
  std::vector<CsvImportCandidate> candidates;
  std::size_t selection = 0;
  std::time_t discardArmedUntil = 0;
  bool editingCandidate = false;  // the part form edits a row, not an item in stock
  std::size_t editIndex = 0;

  // Saving the accepted rows
  // Snapshot at review start; once commit starts it holds the pre-commit store, restored on cancel.
  InventoryStore originalStore;
  InventoryStore stagedStore;
  // Conflicts from merging the staged import over scanner changes made during review.
  std::vector<std::string> mergeNotices;
  bool commitPending = false;
  std::vector<std::string> acceptedItemIds;
  int createdCount = 0;
  int mergedCount = 0;
  int skippedCount = 0;

  // The DigiKey sync question and the last sync's result
  bool syncPrompt = false;
  bool syncHasRun = false;
  std::size_t syncTotal = 0;
  std::size_t syncCompleted = 0;
  int syncedCount = 0;
  int syncFailedCount = 0;
  std::vector<std::string> syncFailedItemIds;
};

}  // namespace inventatory
