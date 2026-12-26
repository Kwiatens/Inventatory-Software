// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "core/inventory/Inventory.h"

#include <array>
#include <ctime>
#include <string>
#include <vector>

namespace inventatory::history_page_detail {

enum class HistorySourceFilter {
  All,
  Manual,
  Corrective,
  DigiKey,
  Tme,
  Mouser,
  Checkpoint,
  Import,
  Project,
};

struct HistoryRecord {
  std::string entityType;
  std::string entityId;
  std::string label;
  std::vector<InventoryFieldChange> changes;
};

struct HistoryCommitGroup {
  std::string label;
  std::vector<size_t> indices;
};

struct HistoryFieldDiff {
  std::string field;
  std::string previous;
  std::string next;
};

std::array<int, 2> historyPaneWidths(int contentWidth);
std::string historySourceFilterLabel(HistorySourceFilter filter);
std::string historyCommitType(const InventoryCommit& commit);
std::string historyCommitDisplayMessage(const InventoryCommit& commit);
// Says what the commit did, also for one from before messages did.
std::string historyCommitWords(const InventoryCommitDetail& detail);
std::string historyCommitImpactSummary(const InventoryCommit& commit);
std::vector<size_t> filteredHistoryIndices(const std::vector<InventoryCommit>& commits, const std::string& query,
                                           HistorySourceFilter filter);
std::vector<HistoryCommitGroup> groupedHistoryCommits(const std::vector<InventoryCommit>& commits,
                                                      const std::string& query, HistorySourceFilter filter,
                                                      std::time_t now);
std::vector<HistoryFieldDiff> historyFieldDiffs(const HistoryRecord& record);
std::vector<HistoryRecord> groupedHistoryRecords(const InventoryCommitDetail& detail);

}  // namespace inventatory::history_page_detail
