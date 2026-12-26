// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "app/common/AppActionSupport.h"

#include "import/bom/BomImport.h"
#include "import/csv/CsvFormat.h"
#include "core/storage/InventorySqlite.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/security/CredentialStore.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <ctime>
#include <memory>
#include <numeric>
#include <system_error>

namespace inventatory {

using namespace std;
using namespace app_actions;

string App::bomComparisonCategory(const BomLine& line, const BomMatch& match,
                                  const vector<InventoryItem>& items) {
  const auto itemId = match.chosenItemId();
  const auto item = find_if(items.begin(), items.end(), [&](const InventoryItem& candidate) {
    return candidate.id == itemId;
  });
  if (item != items.end() && !trim(item->category).empty()) {
    return displayCategory(item->category);
  }

  ValueKind kind = ValueKind::None;
  parseElectricalValue(line.designation, kind);
  switch (kind) {
    case ValueKind::Capacitance: return "Capacitors";
    case ValueKind::Resistance: return "Resistors";
    case ValueKind::Inductance: return "Inductors";
    case ValueKind::Frequency: return "Crystals";
    case ValueKind::None: break;
  }

  const auto designator = line.designators.empty() ? string() : toLower(trim(line.designators.front()));
  if (!designator.empty()) {
    switch (designator.front()) {
      case 'c': return "Capacitors";
      case 'd': return "Diodes";
      case 'j':
      case 'p': return "Connectors";
      case 'l': return "Inductors";
      case 'q': return "Transistors";
      case 'r': return "Resistors";
      case 'u': return "Integrated Circuits";
      case 'y': return "Crystals";
      default: break;
    }
  }
  return "Other";
}

void App::sortBomAnalysisForProject(BomAnalysis& analysis, const vector<InventoryItem>& items,
                                    const map<string, string>& enrichment) {
  vector<size_t> order(analysis.matches.size());
  iota(order.begin(), order.end(), 0);
  stable_sort(order.begin(), order.end(), [&](size_t lhs, size_t rhs) {
    const auto& leftMatch = analysis.matches[lhs];
    const auto& rightMatch = analysis.matches[rhs];
    // Order: in stock, then awaiting confirmation, then missing. The page puts a heading where this changes.
    const auto rank = [&](const BomMatch& match) {
      const auto state = bomLineState(match, bomLineKey(analysis.lines[match.lineIndex]), enrichment);
      return state == BomLineState::InStock ? 0 : state == BomLineState::ToConfirm ? 1 : 2;
    };
    if (rank(leftMatch) != rank(rightMatch)) return rank(leftMatch) < rank(rightMatch);

    const auto leftCategory = bomComparisonCategory(analysis.lines[leftMatch.lineIndex], leftMatch, items);
    const auto rightCategory = bomComparisonCategory(analysis.lines[rightMatch.lineIndex], rightMatch, items);
    const auto leftCategoryKey = toLower(leftCategory);
    const auto rightCategoryKey = toLower(rightCategory);
    if (leftCategoryKey != rightCategoryKey) return leftCategoryKey < rightCategoryKey;

    const auto leftPart = toLower(analysis.lines[leftMatch.lineIndex].designation);
    const auto rightPart = toLower(analysis.lines[rightMatch.lineIndex].designation);
    if (leftPart != rightPart) return leftPart < rightPart;
    return lhs < rhs;
  });

  vector<BomLine> lines;
  vector<BomMatch> matches;
  lines.reserve(order.size());
  matches.reserve(order.size());
  for (size_t newIndex = 0; newIndex < order.size(); ++newIndex) {
    auto match = analysis.matches[order[newIndex]];
    lines.push_back(analysis.lines[match.lineIndex]);
    match.lineIndex = newIndex;
    matches.push_back(move(match));
  }
  analysis.lines = move(lines);
  analysis.matches = move(matches);
}

BomProject* App::activeBomProject() {
  if (projects_.activeProjectId.empty()) {
    return nullptr;
  }
  const auto it = find_if(bomProjects_.begin(), bomProjects_.end(),
                          [&](const BomProject& project) { return project.id == projects_.activeProjectId; });
  return it == bomProjects_.end() ? nullptr : &*it;
}

const BomProject* App::activeBomProject() const {
  return const_cast<App*>(this)->activeBomProject();
}

bool App::saveBomProject(const string& id) {
  unsavedBomProjects_.insert(id);
  return saveUnsavedBomProjects();
}

bool App::saveUnsavedBomProjects() {
  if (unsavedBomProjects_.empty()) return true;
  if (inventoryRecoveryRequired_) {
    persistenceError_ = inventoryRecoveryDetail_.empty()
                            ? "Inventory recovery is required before BOM projects can be saved."
                            : inventoryRecoveryDetail_ + ". BOM projects were not changed.";
    return false;
  }
  // The stock goes first: a received order must not be gone from the disk while its parts are only in memory.
  if (inventorySaver_.waiting()) return false;
  if (!inventatory::saveBomProjects(inventoryPath_, bomProjects_, unsavedBomProjects_)) {
    persistenceError_ = "Could not save BOM projects; changes remain in memory.";
    setMessage(persistenceError_ + " Press R to retry.", 6);
    return false;
  }
  unsavedBomProjects_.clear();
  return true;
}

void App::beginBomProject(const string& bomText, const string& name, const filesystem::path& sourcePath) {
  // Parse into a local so a failed re-import keeps the open project's analysis valid.
  auto parsed = parseBomText(bomText, name);
  if (!parsed.ok) {
    setMessage("BOM import failed: " + parsed.error, 6);
    return;
  }
  projects_.file = std::move(parsed);

  BomProject project;
  project.id = "bom-" + makeId().substr(0, 12);
  project.name = name;
  project.sourcePath = sourcePath.u8string();
  project.boards = 1;
  project.createdAt = time(nullptr);
  project.lastOpened = project.createdAt;
  project.bomText = bomText;

  // Re-importing the same file replaces its project instead of duplicating it.
  const auto existing = find_if(bomProjects_.begin(), bomProjects_.end(), [&](const BomProject& candidate) {
    return !candidate.sourcePath.empty() && candidate.sourcePath == project.sourcePath;
  });
  if (existing != bomProjects_.end()) {
    project.id = existing->id;
    project.boards = existing->boards;
    project.createdAt = existing->createdAt;
    project.lastBuilt = existing->lastBuilt;
    project.overrides = existing->overrides;
    project.enrichment = existing->enrichment;
    *existing = project;
  } else {
    bomProjects_.insert(bomProjects_.begin(), project);
  }

  // Line keys come from the line's content, so another project can share them: its marks start empty.
  if (projects_.activeProjectId != project.id) projects_.orderOpened.clear();
  projects_.activeProjectId = project.id;
  projects_.projectSelection = 0;
  projects_.splitSelection = 0;
  projects_.buildStep = 0;
  projects_.deductPrompt = false;
  projects_.suggestions.clear();
  projects_.commits.clear();
  projects_.commitTaken.clear();
  projects_.view = BomView::Overview;
  projects_.overviewSelection = 0;
  inputMode_ = InputMode::None;
  refreshBomAnalysis();
  applyBomChoicesFromOtherProjects();
  // Save now so an imported BOM survives a restart.
  const bool projectSaved = saveBomProject(project.id);
  changePage(Page::Projects);

  string summary = to_string(projects_.analysis.readyCount) + " ready, " +
                   to_string(projects_.analysis.shortCount) + " short";
  if (!projectSaved) summary += ", project changes unsaved; press R to retry";
  if (!projects_.file.warnings.empty()) {
    summary += ", " + to_string(projects_.file.warnings.size()) + " rows not orderable";
  }
  setMessage(summary, 6);
}

void App::refreshBomAnalysis() {
  auto* project = activeBomProject();
  if (project == nullptr || !projects_.file.ok) {
    projects_.analysisValid = false;
    return;
  }

  string selectedLineKey;
  if (projects_.analysisValid && !projects_.analysis.matches.empty()) {
    const auto selectedIndex = min(projects_.splitSelection, projects_.analysis.matches.size() - 1);
    const auto& selectedMatch = projects_.analysis.matches[selectedIndex];
    if (selectedMatch.lineIndex < projects_.analysis.lines.size()) {
      selectedLineKey = bomLineKey(projects_.analysis.lines[selectedMatch.lineIndex]);
    }
  }

  projects_.analysis =
      analyzeBom(projects_.file, store_.items(), project->boards, project->overrides, projects_.suggestions);
  sortBomAnalysisForProject(projects_.analysis, store_.items(), project->enrichment);
  projects_.analysisValid = true;
  if (!projects_.analysis.matches.empty()) {
    projects_.splitSelection = 0;
    if (!selectedLineKey.empty()) {
      for (size_t index = 0; index < projects_.analysis.matches.size(); ++index) {
        const auto& match = projects_.analysis.matches[index];
        if (match.lineIndex < projects_.analysis.lines.size() &&
            bomLineKey(projects_.analysis.lines[match.lineIndex]) == selectedLineKey) {
          projects_.splitSelection = index;
          break;
        }
      }
    }
  } else {
    projects_.splitSelection = 0;
  }
  refreshBomProgress();
  dirty_ = true;
}

void App::openSelectedBomProject() {
  if (bomProjects_.empty()) {
    return;
  }
  auto& project = bomProjects_[min(projects_.projectSelection, bomProjects_.size() - 1)];
  auto parsed = parseBomText(project.bomText, project.name);
  if (!parsed.ok) {
    setMessage("Stored BOM could not be read: " + parsed.error, 6);
    return;
  }
  projects_.file = std::move(parsed);

  project.lastOpened = time(nullptr);
  if (projects_.activeProjectId != project.id) projects_.orderOpened.clear();
  projects_.activeProjectId = project.id;
  projects_.splitSelection = 0;
  projects_.buildStep = 0;
  projects_.deductPrompt = false;
  projects_.suggestions.clear();
  projects_.commits.clear();
  projects_.commitTaken.clear();
  projects_.view = BomView::Overview;
  projects_.overviewSelection = 0;
  refreshBomAnalysis();
  applyBomChoicesFromOtherProjects();
  // Not worth a message when it fails: it only sorts the list.
  if (!inventoryRecoveryRequired_) saveBomProjectOpened(inventoryPath_, project.id, project.lastOpened);
}

void App::moveBomSelection(int delta) {
  if (projects_.view == BomView::List) {
    if (bomProjects_.empty()) {
      projects_.projectSelection = 0;
      dirty_ = true;
      return;
    }
    const auto current = static_cast<int>(min(projects_.projectSelection, bomProjects_.size() - 1));
    projects_.projectSelection =
        static_cast<size_t>(clamp(current + delta, 0, static_cast<int>(bomProjects_.size() - 1)));
  } else if (projects_.view == BomView::Lines) {
    if (!projects_.analysisValid || projects_.analysis.matches.empty()) {
      projects_.splitSelection = 0;
      dirty_ = true;
      return;
    }
    const auto current = static_cast<int>(min(projects_.splitSelection, projects_.analysis.matches.size() - 1));
    projects_.splitSelection = static_cast<size_t>(
        clamp(current + delta, 0, static_cast<int>(projects_.analysis.matches.size() - 1)));
  }
  dirty_ = true;
}

void App::adjustBomBoards(int delta) {
  auto* project = activeBomProject();
  if (project == nullptr) {
    return;
  }
  const auto boards = clamp(project->boards + delta, 1, 999);
  if (boards == project->boards) {
    return;
  }
  project->boards = boards;
  refreshBomAnalysis();
  const bool saved = saveBomProject(project->id);
  setMessage(saved ? to_string(boards) + (boards == 1 ? " board" : " boards")
                  : "Board count changed in memory; press R to retry saving the project",
             saved ? 2 : 5);
}

void App::deleteSelectedBomProject() {
  if (bomProjects_.empty()) {
    return;
  }
  const auto index = min(projects_.projectSelection, bomProjects_.size() - 1);
  const auto selectedId = bomProjects_[index].id;
  const auto now = time(nullptr);
  if (projects_.deleteConfirmationProjectId != selectedId || now > projects_.deleteConfirmationUntil) {
    projects_.deleteConfirmationProjectId = selectedId;
    projects_.deleteConfirmationUntil = now + 5;
    setMessage("Press d again within 5 seconds to forget " + bomProjects_[index].name, 5);
    dirty_ = true;
    return;
  }
  projects_.deleteConfirmationProjectId.clear();
  projects_.deleteConfirmationUntil = 0;
  const auto name = bomProjects_[index].name;
  if (bomProjects_[index].id == projects_.activeProjectId) {
    projects_.activeProjectId.clear();
    projects_.analysisValid = false;
  }
  bomProjects_.erase(bomProjects_.begin() + static_cast<long>(index));
  projects_.projectSelection = bomProjects_.empty() ? 0 : min(index, bomProjects_.size() - 1);
  if (!saveBomProject(selectedId)) {
    setMessage("Could not save project deletion; press R to retry", 5);
    return;
  }
  setMessage(name + " forgotten", 3);
}

}  // namespace inventatory
