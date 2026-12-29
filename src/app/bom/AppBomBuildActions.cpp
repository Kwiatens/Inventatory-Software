// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "app/common/AppActionSupport.h"

#include "core/storage/AtomicFile.h"
#include "core/text/Voice.h"
#include "core/transfer/CsvExport.h"
#include "core/storage/InventorySqlite.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <map>
#include <utility>

namespace inventatory {

using namespace std;
using namespace app_actions;

BomPickPlan App::bomPickPlan() const {
  if (!projects_.analysisValid) return {};
  return planBomPicks(projects_.analysis, store_);
}

int App::bomPickTaken(const BomPick& pick) const {
  if (pick.commitIndex >= projects_.commitTaken.size()) return pick.quantity;
  return clamp(projects_.commitTaken[pick.commitIndex], 0, pick.quantity);
}

void App::adjustBomPickTaken(int delta) {
  if (!projects_.deductPrompt) return;
  const auto plan = bomPickPlan();
  vector<const BomPick*> picks;
  for (const auto& stop : plan.stops) {
    for (const auto& pick : stop.picks) picks.push_back(&pick);
  }
  if (picks.empty()) return;
  const auto& pick = *picks[min(projects_.finishSelection, picks.size() - 1)];
  if (pick.commitIndex >= projects_.commitTaken.size()) return;
  projects_.commitTaken[pick.commitIndex] = clamp(bomPickTaken(pick) + delta, 0, pick.quantity);
  dirty_ = true;
}

void App::beginBomBuild() {
  if (!projects_.analysisValid) {
    return;
  }
  // Picks are frozen here; finishing deducts only these, and only if stock still matches.
  refreshBomAnalysis();
  const auto plan = bomPickPlan();
  if (plan.empty()) {
    setMessage("Nothing to collect yet, every part still has to be ordered", 4);
    return;
  }
  projects_.commits = bomPickCommits(plan, projects_.analysis, store_);
  projects_.commitTaken.clear();
  for (const auto& commit : projects_.commits) projects_.commitTaken.push_back(commit.quantity);
  projects_.buildStep = 0;
  projects_.deductPrompt = false;
  projects_.finishSelection = 0;
  projects_.view = BomView::Build;
  dirty_ = true;
}

void App::advanceBomBuild(int delta) {
  const auto plan = bomPickPlan();
  if (plan.empty()) {
    projects_.deductPrompt = false;
    openBomOverview();
    return;
  }

  if (projects_.deductPrompt) {
    if (delta < 0) {
      projects_.deductPrompt = false;
      projects_.buildStep = plan.stops.size() - 1;
      dirty_ = true;
    }
    return;
  }

  const auto next = static_cast<int>(projects_.buildStep) + delta;
  if (next < 0) {
    projects_.buildStep = 0;
    openBomOverview();
    return;
  }
  if (next >= static_cast<int>(plan.stops.size())) {
    // Shortages do not block the finish; missing lines stay on the shopping list.
    projects_.deductPrompt = true;
    projects_.finishSelection = 0;
    dirty_ = true;
    return;
  }

  projects_.buildStep = static_cast<size_t>(next);
  dirty_ = true;
}

void App::finishBomBuild(bool subtractFromStock) {
  // Refresh first: the check below must compare against live stock, not the last analysis.
  if (subtractFromStock) refreshBomAnalysis();
  const auto plan = bomPickPlan();
  int parts = 0;
  int pieces = 0;
  bool stockSaved = true;
  // Only a build with every line covered counts as built; a partial kit leaves the project open.
  const bool complete = bomBuildReady(projects_.analysis);
  auto* project = activeBomProject();

  if (subtractFromStock) {
    // Deduct nothing unless every pick still matches: same item, unchanged, enough units.
    const auto abandon = [this](const string& reason) {
      projects_.deductPrompt = false;
      projects_.buildStep = 0;
      projects_.commits.clear();
      projects_.commitTaken.clear();
      projects_.view = BomView::Overview;
      refreshBomAnalysis();
      setMessage(reason, 7, UiMessageSeverity::Error);
    };
    if (!sameBomPickCommits(bomPickCommits(plan, projects_.analysis, store_), projects_.commits)) {
      abandon("Your stock has changed since you started, so nothing was taken out. Collect the parts again");
      return;
    }
    const auto problems = bomPickProblems(projects_.commits, projects_.commitTaken, store_);
    if (!problems.empty()) {
      string reason = "Nothing was taken out. " + problems.front();
      if (problems.size() > 1) reason += " " + to_string(problems.size() - 1) + " more changed too.";
      abandon(reason + " Collect the parts again");
      return;
    }

    const auto now = time(nullptr);
    for (size_t index = 0; index < projects_.commits.size(); ++index) {
      const int taken = projects_.commitTaken[index];
      auto* item = store_.findById(projects_.commits[index].itemId);
      if (item == nullptr || taken <= 0) {
        continue;
      }
      item->quantity -= taken;  // checked above: on hand covers the draw
      item->lastUpdated = now;
      reconcileRackAssignment(store_, *item);
      ++parts;
      pieces += taken;
    }
    // A failed save keeps the deduction in memory for retry; the walkthrough still closes below.
    InventoryCommitDraft draft;
    draft.source = "bom_build";
    draft.reference = projects_.activeProjectId;
    if (project != nullptr)
      draft.message = (complete ? "Built " : "Partly built ") + project->name + ": " +
                      voiceCount(parts, "part", "parts");
    if (project != nullptr && complete && pieces > 0) {
      draft.builtProjectId = project->id;
      draft.builtAt = now;
    }
    stockSaved = saveInventoryState(draft);
  }

  // With no stock taken, the project is all there is to save.
  bool projectSaved = true;
  if (project != nullptr && complete && pieces == 0) {
    project->lastBuilt = time(nullptr);
    projectSaved = saveBomProject(project->id);
  }

  const auto name = project == nullptr ? string("Project") : project->name;
  if (subtractFromStock) {
    logActivity("build", name + (complete ? "" : " (partial)") + " · " + to_string(parts) + " parts · " +
                             to_string(pieces) + " pieces · " + to_string(projects_.analysis.boards) + " boards");
  }

  // Always close, saved or not: an open walkthrough could deduct the same pieces again.
  const auto shortLines = plan.shortMatches.size();
  const auto unconfirmedLines = count_if(plan.unconfirmedMatches.begin(), plan.unconfirmedMatches.end(),
                                         [&](size_t index) {
                                           const auto& match = projects_.analysis.matches[index];
                                           const auto key = bomLineKey(projects_.analysis.lines[match.lineIndex]);
                                           return project == nullptr || bomLineState(match, key, project->enrichment) ==
                                                                            BomLineState::ToConfirm;
                                         });
  projects_.deductPrompt = false;
  projects_.buildStep = 0;
  projects_.commits.clear();
  projects_.commitTaken.clear();
  projects_.view = BomView::Overview;
  refreshBomAnalysis();
  if (!stockSaved) {
    // When only a smaller file failed, saveInventoryState() has already said which one.
    if (inventorySaver_.waiting()) {
      setMessage("Your stock changes aren't saved yet. Press R to try again", 7, UiMessageSeverity::Error);
    }
    return;
  }
  if (!projectSaved) {
    setMessage("The build is finished, but its date isn't saved yet. Press R to try again", 7);
    return;
  }
  // How many pieces were taken out is said at the top right.
  string message;
  if (shortLines > 0) {
    message = voiceCount(static_cast<int>(shortLines), "line is", "lines are") + " still on the shopping list.";
  }
  if (unconfirmedLines > 0) {
    message += (message.empty() ? "" : " ") +
               voiceCount(static_cast<int>(unconfirmedLines), "line still needs", "lines still need") +
               " a choice, so nothing was taken for " + (unconfirmedLines == 1 ? "it." : "them.");
  }
  message_.clear();
  if (!message.empty()) setMessage(message, 8, UiMessageSeverity::Warning);
}

void App::exportBomShortages() {
  if (!projects_.analysisValid || activeBomProject() == nullptr) return;

  filesystem::path target = dataPath_ / "Inventatory-BOM-shortages.csv";
  const string filter = string("CSV files (*.csv)") + '\0' + "*.csv" + '\0' + "All files (*.*)" + '\0' + "*.*" + '\0';
  const auto result = saveFileDialog(target, "Save the missing parts", filter, "csv");
  choosePath(result, target,
             {PathKind::SaveFile, "Save the missing parts as", "Nothing was saved",
              [this](const filesystem::path& path) { writeBomShortages(path); }, "csv"});
}

bool App::writeBomShortages(const filesystem::path& target) {
  const auto* project = activeBomProject();
  if (!projects_.analysisValid || project == nullptr) return false;

  // Write atomically so a full disk never leaves a truncated export or reports success.
  const BomPurchaseFinder finder = [this](const BomLine& line, const BomMatch& match, uint64_t toBuy) {
    return bestOfferForBomLine(line, match, toBuy);
  };
  const auto exported = buildBomShortageCsv(projects_.analysis, project->enrichment, finder);
  string writeError;
  if (!writeFileAtomically(target, exported.text, &writeError)) {
    setMessage("Couldn't write " + target.filename().u8string() + (writeError.empty() ? string() : ": " + writeError),
               5, UiMessageSeverity::Error);
    return false;
  }

  string priced;
  if (exported.pricedRows > 0) {
    priced = ", " + to_string(exported.pricedRows) + " priced, about " + formatPriceMicros(exported.totalMicros) + " " +
             exported.purchaseCurrency;
  }
  setMessage("Saved " + voiceCount(static_cast<int>(exported.rows), "missing part", "missing parts") + " in " +
                 target.filename().u8string() + priced,
             6);
  return true;
}

}  // namespace inventatory
