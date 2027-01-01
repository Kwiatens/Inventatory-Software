// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

// One CSV import, from the opened file to the closing DigiKey sync question.
//
// Only the main loop reads or writes it. The next file and a cancelled or finished import reset it in
// AppImportActions.cpp. It names items of the open inventory and holds copies of it, so it also starts
// over when another inventory is loaded, in App::startPagesOver().
// The sync that is running is work, not review state: its future, cancel flag and generation stay in App.

#include "app/persistence/InventorySaver.h"
#include "core/inventory/Inventory.h"
#include "import/digikey/DigiKeyCsvImport.h"

#include <cstddef>
#include <ctime>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace inventatory {

struct ImportReview {
  // Reviewing the rows
  std::filesystem::path sourcePath;
  std::string reference;  // for the history, see importReference()
  // Asked before the review: this order was imported already, on this day.
  bool repeatPrompt = false;
  std::string earlierImport;
  // What that import did not bring: pieces that were on backorder then, and rows that were skipped.
  std::vector<CsvImportCandidate> notImportedThen;
  int piecesNotImportedThen = 0;
  std::vector<std::string> onBackorder;  // left out, nothing of them has arrived
  std::vector<std::string> unreadRows;   // why each row that could not be read is not here
  bool supplierOrder = false;  // a supplier's order file, not a list of your own
  bool stageActive = false;
  std::vector<CsvImportCandidate> candidates;
  std::size_t selection = 0;
  int changes = 0;  // rows that the user has changed or left out in the review
  std::time_t discardArmedUntil = 0;

  // Saving the accepted rows
  InventoryStore originalStore;  // the inventory when the review started
  InventoryStore stagedStore;
  // Conflicts from merging the staged import over scanner changes made during review.
  std::vector<std::string> mergeNotices;
  std::optional<InventoryBefore> before;  // what a cancel goes back to after a failed save
  bool commitPending = false;
  std::vector<std::string> acceptedItemIds;
  std::string commitId;  // the change that added them
  int createdCount = 0;
  int mergedCount = 0;
  int skippedCount = 0;
  std::vector<std::string> newRackIds;  // racks that the added parts are the first in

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
