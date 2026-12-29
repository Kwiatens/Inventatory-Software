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

string App::bomComparisonCategory(const BomLine& line, const BomMatch& match, const vector<InventoryItem>& items) {
  const auto itemId = match.chosenItemId();
  const auto item = find_if(items.begin(), items.end(),
                            [&](const InventoryItem& candidate) { return candidate.id == itemId; });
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

const BomProject* App::activeBomProject() const { return const_cast<App*>(this)->activeBomProject(); }

bool App::saveBomProject(const string& id) {
  unsavedBomProjects_.insert(id);
  return saveUnsavedBomProjects();
}

bool App::saveUnsavedBomProjects() {
  if (unsavedBomProjects_.empty()) return true;
  if (inventoryRecoveryRequired_) {
    persistenceError_ = inventoryRecoveryDetail_.empty()
                            ? "Your inventory has to open first, then projects can be saved"
                            : inventoryRecoveryDetail_ + ". Your projects weren't changed.";
    return false;
  }
  // The stock goes first: a received order must not be gone from the disk while its parts are only in memory.
  if (inventorySaver_.waiting()) return false;
  if (!inventatory::saveBomProjects(inventoryPath_, bomProjects_, unsavedBomProjects_)) {
    persistenceError_ = "Your projects aren't saved yet";
    setMessage(persistenceError_ + ". Press R to try again", 6);
    return false;
  }
  unsavedBomProjects_.clear();
  return true;
}

void App::beginBomProject(const string& bomText, const string& name, const filesystem::path& sourcePath) {
  // Parse into a local so a failed re-import keeps the open project's analysis valid.
  auto parsed = parseBomText(bomText, name);
  if (!parsed.ok) {
    setMessage("This parts list can't be read: " + parsed.error, 6);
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
  import_ = {};  // changePage() stays on a review that is open
  ui_.columns = {};
  // A file can be dropped while a question is open, and its y would answer something on this page.
  ui_.mode = PageState::Mode::Browse;
  ui_.buying = {};
  ui_.takingBack = {};
  ui_.lineKey.clear();
  ui_.candidateId.clear();
  ui_.projectScroll = 0;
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

  // The page shows the rest.
  const auto rows = static_cast<int>(projects_.file.notBought.size());
  if (!projectSaved) {
    setMessage("The project isn't saved yet. Press R to try again", 6, UiMessageSeverity::Error);
  } else if (rows > 0) {
    setMessage(voiceCount(rows, "row", "rows") + " in the file " + (rows == 1 ? "is" : "are") + " nothing you buy", 6);
  }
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

  projects_.analysis = analyzeBom(projects_.file, store_.items(), project->boards, project->overrides,
                                  projects_.suggestions);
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
    setMessage("The parts list of this project can't be read: " + parsed.error, 6);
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
    projects_.projectSelection = static_cast<size_t>(
        clamp(current + delta, 0, static_cast<int>(bomProjects_.size() - 1)));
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
                   : "The number of boards isn't saved yet. Press R to try again",
             saved ? 2 : 5);
}

void App::deleteBomProject(const string& id) {
  const auto found = find_if(bomProjects_.begin(), bomProjects_.end(),
                             [&](const BomProject& project) { return project.id == id; });
  if (found == bomProjects_.end()) return;
  const auto name = found->name;
  if (id == projects_.activeProjectId) {
    projects_.activeProjectId.clear();
    projects_.analysisValid = false;
    projects_.view = BomView::List;
  }
  const auto index = static_cast<size_t>(found - bomProjects_.begin());
  bomProjects_.erase(found);
  projects_.projectSelection = bomProjects_.empty() ? 0 : min(index, bomProjects_.size() - 1);
  if (saveBomProject(id)) setMessage(name + " is deleted", 3);
  else setMessage(name + " couldn't be deleted from the disk yet. Press R to try again", 6, UiMessageSeverity::Error);
}

}  // namespace inventatory
