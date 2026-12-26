// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The project page: its Overview, the notice before Find in racks, the four steps and the full table.

#include "App.h"

#include "core/inventory/SameNameParts.h"
#include "core/inventory/VendorProvider.h"
#include "core/parts/DecimalParse.h"
#include "core/vendor/VendorPurchase.h"
#include "ui/pages/bom/BomPageShared.h"
#include "ui/shared/AppUiShared.h"

#include <ftxui/component/screen_interactive.hpp>

#include <algorithm>
#include <chrono>
#include <string>
#include <vector>

namespace inventatory {

using namespace std;
using namespace bom_page;

namespace {

constexpr int kGutter = 15;

string lineName(const BomLine& line) { return trim(line.designation + "  " + packageFromFootprint(line.footprint)); }

// "C12 10uF 0805", "R1 +3 10k 0603": the first designator says where on the board.
string lineLabel(const BomLine& line) {
  string label;
  if (!line.designators.empty()) {
    label = line.designators.front();
    if (line.designators.size() > 1) label += " +" + to_string(line.designators.size() - 1);
    label += "  ";
  }
  return label + lineName(line);
}

string itemPackage(const InventoryItem& item) {
  for (const auto& parameter : item.parameters) {
    if (toLower(parameter.name).find("package") != string::npos) return trim(parameter.value);
  }
  return {};
}

// "+0.83%" for a 12.1k part on a 12k line.
string valueDifferenceText(double difference) {
  if (difference == 0.0) return "Same";
  return (difference > 0.0 ? "+" : "") + formatClassicDecimal(difference * 100.0, 2) + "%";
}

string checkReasonText(BomCheckReason reason) {
  switch (reason) {
    case BomCheckReason::Ambiguous: return "Several stock parts fit this line.";
    case BomCheckReason::SimilarNumber: return "Almost the same part number. Look at its ending before you use it.";
    case BomCheckReason::IdentityNotInStock: return "The BOM names a part number that no stock part carries.";
    case BomCheckReason::QuantityConflict: return "The BOM's quantity and its designators disagree.";
    case BomCheckReason::NearValue: return "The value is close to the BOM's, but not the same.";
    case BomCheckReason::Unverified: return "The package is unknown, or differs from the BOM's.";
    case BomCheckReason::OverrideLost: return "The part confirmed before has changed or is gone.";
    case BomCheckReason::None: break;
  }
  return {};
}

// A muted name in the gutter column, then the row's content.
ftxui::Element gutterRow(const string& label, ftxui::Element content) {
  return ftxui::hbox({ftxui::text(" "), cell(label, kGutter - 1, uiMutedText()), move(content), ftxui::filler()});
}

// A full-width group row: the name in its state colour, then a muted count.
ftxui::Element groupRow(const string& name, ftxui::Color color, int count) {
  return ftxui::hbox({ftxui::text(" "), uiHeaderText(name, color), styledText("  " + to_string(count), uiMutedText()),
                      ftxui::filler()}) |
         ftxui::bgcolor(uiRaisedSurfaceBg());
}

ftxui::Element selectableRow(ftxui::Elements cells, bool selected) {
  cells.insert(cells.begin(), styledText(selected ? " > " : "   ", uiFocusColor()));
  cells.push_back(ftxui::filler());
  auto row = ftxui::hbox(move(cells)) | ftxui::bgcolor(selected ? uiSelectionBg() : uiSurfaceBg());
  return selected ? row | ftxui::select : row;
}

string partCount(int count) { return voiceCount(count, "part", "parts"); }

}  // namespace

ftxui::Element App::renderBomOverview(int screenWidth) const {
  auto self = const_cast<App*>(this);
  const auto* project = activeBomProject();
  const auto& progress = projects_.progress;
  auto buttons = buttonGroup({
      target(uiButton("Find in racks", "f", UiButtonKind::Primary), "bom.find-in-racks", UiTargetKind::Button,
             [self] { self->requestBomFindInRacks(); }),
      target(uiButton("All lines", "t"), "bom.lines", UiTargetKind::Button, [self] {
        self->projects_.view = BomView::Lines;
        self->dirty_ = true;
      }),
  });
  auto header = uiPageHeader(uiHeaderText(project == nullptr ? string("Project") : project->name, uiPrimaryText()),
                             ftxui::text(""), move(buttons));

  ftxui::Elements body;
  body.push_back(ftxui::hbox({ftxui::text(" "), cell("Boards", kGutter - 1, uiMutedText()),
                              uiHeaderText(to_string(projects_.analysis.boards), uiPrimaryText()), ftxui::filler(),
                              target(uiButton("-"), "bom.boards.less", UiTargetKind::Button, [self] { self->adjustBomBoards(-1); }),
                              ftxui::text(" "),
                              target(uiButton("+"), "bom.boards.more", UiTargetKind::Button, [self] { self->adjustBomBoards(1); }),
                              ftxui::text(" ")}));
  body.push_back(ftxui::text(" "));

  // In stock: how many, then where, so the user knows what Find in racks will lead to.
  const int countWidth = 21;
  const int detailWidth = max(10, screenWidth - kGutter - countWidth - 2);
  const auto joinedNames = [](const vector<string>& names) {
    string text;
    for (const auto& name : names) text += (text.empty() ? "" : ", ") + name;
    return text;
  };
  body.push_back(gutterRow("In stock", uiHeaderText(progress.inStock == progress.lines && progress.lines > 0
                                                         ? "All " + partCount(progress.lines)
                                                         : to_string(progress.inStock) + " of " + partCount(progress.lines),
                                                     progress.inStock == progress.lines ? uiSuccessColor() : uiPrimaryText())));
  const auto placeRow = [&](int count, const string& what, const string& detail) {
    if (count == 0) return;
    body.push_back(gutterRow("", ftxui::hbox({cell(to_string(count) + " " + what, countWidth, uiSecondaryText()),
                                              cell(detail, detailWidth, uiMutedText())})));
  };
  placeRow(progress.inRacks, "in racks", "");
  placeRow(progress.otherPlaces, progress.otherPlaces == 1 ? "in another place" : "in other places", joinedNames(progress.places));
  placeRow(progress.noLocation, "with no location", joinedNames(progress.noLocationParts));
  body.push_back(ftxui::text(" "));

  body.push_back(ftxui::hbox({ftxui::text(" "), cell("To sort out", kGutter - 1, uiMutedText()), ftxui::filler()}));
  if (progress.lines > 0 && progress.notCovered() == 0) {
    body.push_back(ftxui::hbox({ftxui::text("   "), styledText("Nothing to sort out. Every part is in stock.", uiSuccessColor()),
                                ftxui::filler()}));
  } else {
    const auto steps = bomProjectSteps(progress, projects_.orderCost, projects_.orderStores);
    // The count sits right after the longest sentence, not at the far edge of the screen.
    auto nameColumn = tableColumn(12), sentenceColumn = tableColumn(10), countColumnFit = tableColumn(5);
    for (const auto& step : steps) {
      nameColumn.fit(step.name);
      sentenceColumn.fit(step.sentence);
      countColumnFit.fit(step.count);
    }
    const auto widths = fitColumns({nameColumn, sentenceColumn, countColumnFit}, screenWidth - 5);
    const int nameWidth = widths[0];
    const int sentenceWidth = widths[1];
    const int countColumn = widths[2];
    for (size_t index = 0; index < steps.size(); ++index) {
      const auto& step = steps[index];
      const bool selected = index == min<size_t>(projects_.overviewSelection, steps.size() - 1);
      const auto countColor = step.open ? uiWarnColor() : step.count == "Done" ? uiSuccessColor() : uiMutedText();
      auto row = selectableRow({tableCell(step.name, nameWidth, selected ? uiFocusColor() : uiPrimaryText(), true),
                                tableCell(step.sentence, sentenceWidth, step.open ? uiSecondaryText() : uiMutedText()),
                                tableCell(step.count, countColumn, countColor)},
                               selected);
      body.push_back(target(move(row), "bom.step." + to_string(index), UiTargetKind::Row, [self, index] {
        self->projects_.overviewSelection = index;
        self->openBomStep(index);
      }));
    }
  }
  return ftxui::vbox({move(header), ftxui::vbox(move(body)) | ftxui::yframe | ftxui::flex});
}

ftxui::Element App::renderBomStartNotice(int screenWidth) const {
  auto self = const_cast<App*>(this);
  const auto* project = activeBomProject();
  const auto& progress = projects_.progress;
  auto buttons = buttonGroup({
      target(uiButton("Get them first", "s"), "bom.start.sort", UiTargetKind::Button, [self] { self->openFirstOpenBomStep(); }),
      target(uiButton("Start anyway", "Enter", UiButtonKind::Primary), "bom.start.anyway", UiTargetKind::Button, [self] {
        self->beginBomBuild();
        if (self->projects_.view != BomView::Build) self->openBomOverview();
      }),
  });
  const auto missing = progress.notCovered();
  auto header = uiPageHeader(
      uiHeaderText((project == nullptr ? string("Project") : project->name) + ": find in racks", uiPrimaryText()),
      styledText(to_string(missing) + " of " + partCount(progress.lines) + (missing == 1 ? " is" : " are") +
                     " not sorted out yet. Find in racks will skip " + (missing == 1 ? "it." : "them."),
                 uiWarnColor()),
      move(buttons));

  // One row per part left out, with where it is on the way to stock.
  struct Row {
    string where;
    string value;
    string package;
    string state;
    ftxui::Color color;
  };
  vector<Row> rows;
  for (const auto& match : projects_.analysis.matches) {
    if (match.sufficient) continue;
    const auto& line = projects_.analysis.lines[match.lineIndex];
    string where;
    for (const auto& designator : line.designators) where += (where.empty() ? "" : " ") + designator;
    Row row{where, line.designation, packageFromFootprint(line.footprint), "Not in stock", uiWarnColor()};
    switch (project == nullptr ? BomLineState::ToChoose : bomLineState(match, bomLineKey(line), project->enrichment)) {
      case BomLineState::ToConfirm: row.state = "To confirm"; row.color = uiLinkColor(); break;
      case BomLineState::Chosen: row.state = "Chosen, not ordered"; row.color = uiSecondaryText(); break;
      case BomLineState::Ordered: row.state = "Ordered"; row.color = uiSuccessColor(); break;
      case BomLineState::InStock:
      case BomLineState::ToChoose: break;
    }
    rows.push_back(move(row));
  }

  const auto* activeScreen = ftxui::ScreenInteractive::Active();
  const int screenHeight = activeScreen != nullptr ? activeScreen->dimy() : 40;
  // Tab bar, header, column names, the closing sentence and the status bar take the rest.
  const size_t shown = min(rows.size(), static_cast<size_t>(max(4, screenHeight - 15)));
  auto valueColumn = tableColumn(14), packageColumn = tableColumn(8), stateColumn = tableColumn(21), whereColumn = tableColumn(12);
  valueColumn.fit("Part");
  packageColumn.fit("Package");
  stateColumn.fit("Now");
  whereColumn.fit("On the board");
  for (size_t index = 0; index < shown; ++index) {
    valueColumn.fit(asciiVendorText(rows[index].value));
    packageColumn.fit(rows[index].package);
    stateColumn.fit(rows[index].state);
    whereColumn.fit(rows[index].where);
  }
  const auto widths = fitColumns({valueColumn, packageColumn, stateColumn, whereColumn}, screenWidth - 5);
  const int valueWidth = widths[0];
  const int packageWidth = widths[1];
  const int stateWidth = widths[2];
  const int whereWidth = widths[3];
  ftxui::Elements body;
  body.push_back(ftxui::hbox({ftxui::text("   "), tableCell("Part", valueWidth, uiMutedText()),
                              tableCell("Package", packageWidth, uiMutedText()), tableCell("Now", stateWidth, uiMutedText()),
                              tableCell("On the board", whereWidth, uiMutedText()), ftxui::filler()}));
  for (size_t index = 0; index < shown; ++index) {
    const auto& row = rows[index];
    body.push_back(ftxui::hbox({ftxui::text("   "), tableCell(asciiVendorText(row.value), valueWidth, uiPrimaryText()),
                                tableCell(row.package, packageWidth, uiSecondaryText()), tableCell(row.state, stateWidth, row.color),
                                tableCell(row.where, whereWidth, uiSecondaryText()), ftxui::filler()}));
  }
  if (shown < rows.size()) {
    body.push_back(ftxui::hbox({ftxui::text("   "),
                                styledText("and " + to_string(rows.size() - shown) + " more. All lines shows every part.", uiMutedText()),
                                ftxui::filler()}));
  }
  body.push_back(ftxui::text(" "));

  vector<string> help;
  if (progress.toConfirm > 0) help.push_back("confirm " + to_string(progress.toConfirm) + " that may be in stock");
  if (progress.toChoose + progress.chosen > 0) help.push_back("choose and order " + to_string(progress.toChoose + progress.chosen));
  if (progress.ordered > 0) help.push_back("receive " + to_string(progress.ordered) + " ordered");
  string sentence = "The system can help: ";
  for (size_t index = 0; index < help.size(); ++index) {
    sentence += (index == 0 ? "" : index + 1 == help.size() ? ", and " : ", ") + help[index];
  }
  if (!help.empty()) {
    body.push_back(ftxui::hbox({ftxui::text(" "), styledText(sentence + ". Press s to start.", uiSecondaryText()), ftxui::filler()}));
  }
  return ftxui::vbox({move(header), ftxui::vbox(move(body)) | ftxui::flex});
}

ftxui::Element App::renderBomConfirm(int screenWidth) const {
  auto self = const_cast<App*>(this);
  const auto index = projects_.stepPosition < projects_.stepKeys.size() ? bomMatchIndex(projects_.stepKeys[projects_.stepPosition]) : string::npos;
  if (index == string::npos) return ftxui::text("");
  const auto& match = projects_.analysis.matches[index];
  const auto& line = projects_.analysis.lines[match.lineIndex];
  auto buttons = buttonGroup({
      target(uiButton("Use this part", "Enter", UiButtonKind::Primary), "bom.confirm.use", UiTargetKind::Button,
             [self] { self->useBomConfirmCandidate(); }),
      target(uiButton("None of these", "n"), "bom.confirm.none", UiTargetKind::Button, [self] { self->markBomLineNotInStock(); }),
      target(uiButton("Skip", "s"), "bom.confirm.skip", UiTargetKind::Button, [self] { self->advanceBomStep(false); }),
      target(uiButton("All parts", "a"), "bom.confirm.browse", UiTargetKind::Button, [self] { self->openBomBrowse(); }),
  });
  const string who = line.designators.empty() ? lineName(line) : line.designators.front();
  auto header = uiPageHeader(uiHeaderText("Confirm matches", uiPrimaryText()),
                             styledText("Part " + to_string(projects_.stepPosition + 1) + " of " + to_string(projects_.stepKeys.size()) +
                                            ". Is one of these in stock the right part for " + who + "?",
                                        uiMutedText()),
                             move(buttons));

  // Shown only when a part's value is not exactly the BOM's.
  const bool nearValues = any_of(match.candidates.begin(), match.candidates.end(),
                                 [](const BomMatchCandidate& candidate) { return candidate.valueDifference != 0.0; });
  auto nameColumn = tableColumn(16), packageColumn = tableColumn(8), whereColumn = tableColumn(10), haveColumn = tableColumn(5);
  nameColumn.fit("Stock part");
  packageColumn.fit("Package");
  whereColumn.fit("Where");
  haveColumn.fit("Have");
  const auto nameDetails = sameNameDetails(store_.items(), store_.racks());
  const auto nameDetail = [&](const InventoryItem& item) {
    if (match.check == BomCheckReason::SimilarNumber) return item.sku;
    const auto found = nameDetails.find(item.id);
    return found == nameDetails.end() ? string() : found->second;
  };
  for (const auto& candidate : match.candidates) {
    const auto* item = store_.findById(candidate.itemId);
    if (item == nullptr) continue;
    const auto place = bomItemPlace(*item, store_.racks());
    const auto detail = nameDetail(*item);
    nameColumn.fit(detail.empty() ? item->partName : item->partName + string(kNameDetailGap, ' ') + detail);
    packageColumn.fit(itemPackage(*item));
    whereColumn.fit(place.empty() ? string("No location") : place);
    haveColumn.fit(to_string(item->quantity));
  }
  constexpr int kDifferenceWidth = 9;
  const auto widths = fitColumns({nameColumn, packageColumn, whereColumn, haveColumn},
                                 screenWidth - 5 - (nearValues ? kDifferenceWidth : 0));
  const int nameWidth = widths[0];
  const int packageWidth = widths[1];
  const int whereWidth = widths[2];
  const int haveWidth = widths[3];
  ftxui::Elements body;
  body.push_back(gutterRow("BOM line", ftxui::hbox({uiHeaderText(lineLabel(line), uiPrimaryText()),
                                                    styledText("   need " + to_string(match.needed), uiSecondaryText())})));
  body.push_back(ftxui::text(" "));
  ftxui::Elements headings{ftxui::text("   "), tableCell("Stock part", nameWidth, uiMutedText())};
  if (nearValues) headings.push_back(tableCell("Value", kDifferenceWidth, uiMutedText()));
  headings.push_back(tableCell("Package", packageWidth, uiMutedText()));
  headings.push_back(tableCell("Where", whereWidth, uiMutedText()));
  headings.push_back(tableCell("Have", haveWidth, uiMutedText(), false, true));
  headings.push_back(ftxui::filler());
  body.push_back(ftxui::hbox(move(headings)));
  for (size_t candidateIndex = 0; candidateIndex < match.candidates.size(); ++candidateIndex) {
    const auto* item = store_.findById(match.candidates[candidateIndex].itemId);
    if (item == nullptr) continue;
    const bool selected = candidateIndex == projects_.confirmSelection;
    const auto place = bomItemPlace(*item, store_.racks());
    const auto difference = match.candidates[candidateIndex].valueDifference;
    const bool matched = match.candidates[candidateIndex].matched;
    const auto detail = nameDetail(*item);
    ftxui::Elements cells{
        detail.empty()
            ? tableCell(item->partName, nameWidth, selected ? uiFocusColor() : uiPrimaryText(), true)
            : ftxui::hbox({uiPartNameWithDetail(item->partName, detail, max(1, nameWidth - kColumnGap), selected), ftxui::filler()}) |
                  ftxui::size(ftxui::WIDTH, ftxui::EQUAL, nameWidth)};
    if (nearValues) {
      cells.push_back(tableCell(matched ? valueDifferenceText(difference) : string("Yours"), kDifferenceWidth,
                                difference == 0.0 ? uiSecondaryText() : uiWarnColor()));
    }
    cells.push_back(tableCell(itemPackage(*item), packageWidth, uiSecondaryText()));
    cells.push_back(tableCell(place.empty() ? string("No location") : place, whereWidth,
                              place.empty() ? uiMutedText() : uiLinkColor()));
    cells.push_back(tableCell(to_string(item->quantity), haveWidth, uiPrimaryText(), false, true));
    auto row = selectableRow(move(cells), selected);
    body.push_back(target(move(row), "bom.confirm.row." + to_string(candidateIndex), UiTargetKind::Row, [self, candidateIndex] {
      self->projects_.confirmSelection = candidateIndex;
      self->dirty_ = true;
    }));
  }
  if (const auto reason = checkReasonText(match.check); !reason.empty()) {
    body.push_back(ftxui::text(" "));
    body.push_back(ftxui::hbox({ftxui::text(" "), styledText(reason, uiWarnColor()), ftxui::filler()}));
  }
  return ftxui::vbox({move(header), ftxui::vbox(move(body)) | ftxui::yframe | ftxui::flex | ftxui::reflect(projects_.tableBounds)});
}

ftxui::Element App::renderBomChoose(int screenWidth) const {
  auto self = const_cast<App*>(this);
  const auto index = projects_.stepPosition < projects_.stepKeys.size() ? bomMatchIndex(projects_.stepKeys[projects_.stepPosition]) : string::npos;
  if (index == string::npos) return ftxui::text("");
  const auto& match = projects_.analysis.matches[index];
  const auto& line = projects_.analysis.lines[match.lineIndex];
  const auto* project = activeBomProject();
  const auto found = project == nullptr ? map<string, string>::const_iterator{} : project->enrichment.find(projects_.picker.lineKey);
  const string chosenPart = project != nullptr && found != project->enrichment.end() && bomEnrichmentChosen(found->second)
                                ? bomEnrichmentPart(found->second)
                                : string();
  const bool keepOnly = projects_.picker.entries.empty() && !chosenPart.empty() && !bomPickerFuture_.valid();
  const string storeName = vendorDisplayName(projects_.picker.store);

  ftxui::Elements buttonList;
  if (!projects_.picker.entries.empty()) {
    buttonList.push_back(target(uiButton("Use this part", "Enter", UiButtonKind::Primary), "bom.choose.use", UiTargetKind::Button,
                                [self] { self->useBomPickerSelection(); }));
  } else if (keepOnly) {
    buttonList.push_back(target(uiButton("Keep it", "Enter", UiButtonKind::Primary), "bom.choose.keep", UiTargetKind::Button,
                                [self] { self->advanceBomStep(true); }));
  }
  buttonList.push_back(target(uiButton("Open in store", "l"), "bom.choose.page", UiTargetKind::Button, [self] { self->openBomPartPage(); }));
  buttonList.push_back(target(uiButton("Skip", "s"), "bom.choose.skip", UiTargetKind::Button, [self] { self->advanceBomStep(false); }));
  buttonList.push_back(target(uiButton("All parts", "a"), "bom.choose.browse", UiTargetKind::Button, [self] { self->openBomBrowse(); }));
  auto header = uiPageHeader(uiHeaderText("Choose parts to buy", uiPrimaryText()),
                             styledText("Part " + to_string(projects_.stepPosition + 1) + " of " + to_string(projects_.stepKeys.size()) + ". " +
                                            lineLabel(line) + ", need " + to_string(projects_.picker.quantity) + ".",
                                        uiMutedText()),
                             buttonGroup(move(buttonList)));

  ftxui::Elements body;
  // Each button sits beside the value it changes.
  const int valueWidth = max(20, min(60, screenWidth - kGutter - 30));
  body.push_back(ftxui::hbox({ftxui::text(" "), cell("Store", kGutter - 1, uiMutedText()), cell(storeName, valueWidth, uiPrimaryText(), true),
                              ftxui::text("  "),
                              target(uiButton("Change store", "v"), "bom.choose.store", UiTargetKind::Button, [self] { self->cycleBomStore(); }),
                              ftxui::filler()}));
  const bool searchable = bomPickerSearchable(projects_.picker.store);
  const string searchText = searchable ? asciiVendorText(projects_.picker.query) +
                                             (projects_.picker.reading.empty() ? string() : ", read as " + asciiVendorText(projects_.picker.reading))
                                       : "Not available for " + storeName + " yet";
  body.push_back(ftxui::hbox({ftxui::text(" "), cell("Searched for", kGutter - 1, uiMutedText()),
                              cell(searchText, valueWidth, searchable ? uiPrimaryText() : uiMutedText()), ftxui::text("  "),
                              searchable ? target(uiButton("Search again", "/"), "bom.choose.search", UiTargetKind::Button,
                                                  [self] { self->beginBomPartSearchEdit(); })
                                         : ftxui::text(""),
                              ftxui::filler()}));
  // The warning about a store with less reliable answers stays up while that store is selected.
  if (const auto note = bomPickerStoreNote(projects_.picker.store); !note.empty()) {
    body.push_back(ftxui::hbox({ftxui::text(" "), ftxui::paragraphAlignLeft(note) | ftxui::color(uiWarnColor()) | ftxui::flex}));
  }
  body.push_back(ftxui::text(" "));

  const auto statusRow = [&](const string& text, ftxui::Color color) {
    return ftxui::hbox({ftxui::text(" "), styledText(text, color), ftxui::filler()});
  };
  if (bomPickerFuture_.valid()) {
    const auto done = projects_.picker.progress ? projects_.picker.progress->done.load() : size_t{0};
    const auto total = projects_.picker.progress ? projects_.picker.progress->total.load() : size_t{0};
    const auto seconds = chrono::duration_cast<chrono::seconds>(chrono::steady_clock::now() - projects_.picker.searchStarted).count();
    body.push_back(statusRow("Searching " + storeName + ", " + to_string(done) + " of " + to_string(total) + " done, " +
                                 to_string(seconds) + " s",
                             uiLinkColor()));
    return ftxui::vbox({move(header), ftxui::vbox(move(body)) | ftxui::flex});
  }
  if (projects_.picker.entries.empty()) {
    body.push_back(statusRow(projects_.picker.status,
                             projects_.picker.statusWarns ? uiWarnColor() : uiSecondaryText()));
    return ftxui::vbox({move(header), ftxui::vbox(move(body)) | ftxui::flex});
  }

  const bool generic = bomPartSpec(line).kind == BomPartKind::Generic;
  if (generic) {
    body.push_back(statusRow("Choose one: many parts fit this line.", uiWarnColor()));
    body.push_back(ftxui::text(" "));
  }
  // Each column is as wide as the longest text it holds, so a name is cut only when the screen has no room left
  // for it, and the numbers stay next to the details they belong to.
  const bool showMaker = screenWidth >= 110;
  auto partColumn = tableColumn(16), makerColumn = tableColumn(10), detailColumn = tableColumn(12), stockColumn = tableColumn(9),
       orderColumn = tableColumn(8), costColumn = tableColumn(10), tagColumn = tableColumn(12);
  partColumn.fit("Part number");
  makerColumn.fit("Maker");
  stockColumn.fit("In stock");
  orderColumn.fit("Order");
  costColumn.fit("Cost");
  tagColumn.fit("End of life");  // the longest tag
  for (const auto& entry : projects_.picker.entries) {
    const auto& candidate = entry.candidate;
    const auto cost = vendorCandidateCost(candidate, projects_.picker.quantity);
    const string currency = candidate.offers.empty() ? string() : " " + candidate.offers.front().currency;
    partColumn.fit(asciiVendorText(candidate.manufacturerPartNumber));
    makerColumn.fit(asciiVendorText(candidate.manufacturer));
    detailColumn.fit(pickerDetails(candidate));
    stockColumn.fit(to_string(vendorCandidateStock(candidate)));
    if (cost.has_value()) {
      orderColumn.fit(to_string(cost->orderQuantity) + " pcs");
      costColumn.fit(formatMicros(cost->totalMicros) + currency);
    }
  }
  if (!showMaker) makerColumn = TableColumn{};
  const auto widths = fitColumns({partColumn, makerColumn, detailColumn, stockColumn, orderColumn, costColumn, tagColumn},
                                 screenWidth - 6);
  const int partWidth = widths[0];
  const int makerWidth = widths[1];
  const int detailWidth = widths[2];
  const int stockWidth = widths[3];
  const int orderWidth = widths[4];
  const int costWidth = widths[5];
  const int tagWidth = widths[6];
  ftxui::Elements headerCells{tableCell("Part number", partWidth, uiMutedText())};
  if (showMaker) headerCells.push_back(tableCell("Maker", makerWidth, uiMutedText()));
  for (auto& next : {tableCell("Details", detailWidth, uiMutedText()), tableCell("In stock", stockWidth, uiMutedText(), false, true),
                     tableCell("Order", orderWidth, uiMutedText(), false, true),
                     tableCell("Cost", costWidth, uiMutedText(), false, true)}) {
    headerCells.push_back(next);
  }
  ftxui::Elements rows;
  rows.push_back(ftxui::hbox({ftxui::text("   "), ftxui::hbox(move(headerCells)), ftxui::filler()}));
  const auto mayNotFit = count_if(projects_.picker.entries.begin(), projects_.picker.entries.end(), [](const BomPickerEntry& entry) { return !entry.fits; });
  bool bestShown = false;
  for (size_t entryIndex = 0; entryIndex < projects_.picker.entries.size(); ++entryIndex) {
    const auto& entry = projects_.picker.entries[entryIndex];
    const auto& candidate = entry.candidate;
    // Parts the checks cannot confirm come last, under their own heading.
    if (!entry.fits && (entryIndex == 0 || projects_.picker.entries[entryIndex - 1].fits)) {
      rows.push_back(ftxui::text(" "));
      rows.push_back(ftxui::hbox({ftxui::text(" "),
                                  ftxui::paragraphAlignLeft("The next " + to_string(mayNotFit) + (mayNotFit == 1 ? " part" : " parts") +
                                                            " may not match this line. Check them in the store before you use one.") |
                                      ftxui::color(uiWarnColor()) | ftxui::bold | ftxui::flex}));
      rows.push_back(ftxui::text(" "));
    }
    const bool selected = entryIndex == projects_.picker.selection;
    const auto cost = vendorCandidateCost(candidate, projects_.picker.quantity);
    const string currency = candidate.offers.empty() ? string() : " " + candidate.offers.front().currency;
    // A part the maker has stopped making is never marked Best, so the picker does not recommend it.
    const bool endOfLife = candidateEndOfLife(candidate);
    string tag;
    if (!chosenPart.empty() && trim(candidate.manufacturerPartNumber) == chosenPart) {
      tag = "Chosen";
    } else if (endOfLife) {
      tag = "End of life";
    } else if (entry.fits && !generic && !bestShown) {
      tag = "Best";
    }
    if (entry.fits) bestShown = true;
    ftxui::Elements cells{tableCell(asciiVendorText(candidate.manufacturerPartNumber), partWidth,
                                    selected ? uiFocusColor() : uiPrimaryText(), true)};
    if (showMaker) cells.push_back(tableCell(asciiVendorText(candidate.manufacturer), makerWidth, uiSecondaryText()));
    cells.push_back(tableCell(pickerDetails(candidate), detailWidth, uiSecondaryText()));
    cells.push_back(tableCell(to_string(vendorCandidateStock(candidate)), stockWidth, uiPrimaryText(), false, true));
    cells.push_back(tableCell(cost.has_value() ? to_string(cost->orderQuantity) + " pcs" : string(), orderWidth, uiPrimaryText(),
                              false, true));
    cells.push_back(tableCell(cost.has_value() ? formatMicros(cost->totalMicros) + currency : string(), costWidth, uiPrimaryText(),
                              true, true));
    const auto tagColor = tag == "Chosen" ? uiFocusColor() : endOfLife ? uiWarnColor() : uiSuccessColor();
    cells.push_back(tableCell(tag, tagWidth, tagColor));
    rows.push_back(target(selectableRow(move(cells), selected), "bom.choose.row." + to_string(entryIndex), UiTargetKind::Row,
                          [self, entryIndex] {
                            self->projects_.picker.selection = entryIndex;
                            self->dirty_ = true;
                          }));
  }

  // The selected part in full, since the table cuts long names to fit its columns.
  ftxui::Elements panel;
  if (projects_.picker.selection < projects_.picker.entries.size()) {
    const auto& entry = projects_.picker.entries[projects_.picker.selection];
    const auto& candidate = entry.candidate;
    const int textWidth = max(20, screenWidth - kGutter - 2);
    const auto panelRow = [&](const string& label, const string& text, ftxui::Color color) {
      if (trim(text).empty()) return;
      panel.push_back(gutterRow(label, cell(text, textWidth, color)));
    };
    panel.push_back(ftxui::text(" "));
    panelRow("Selected", asciiVendorText(candidate.manufacturerPartNumber) + "  by " + asciiVendorText(candidate.manufacturer),
             uiPrimaryText());
    panelRow("", asciiVendorText(candidate.description), uiSecondaryText());
    if (const auto details = pickerDetails(candidate); details != asciiVendorText(candidate.description)) {
      panelRow("", details, uiSecondaryText());
    }
    const auto cost = vendorCandidateCost(candidate, projects_.picker.quantity);
    const string currency = candidate.offers.empty() ? string() : " " + candidate.offers.front().currency;
    string buying = to_string(vendorCandidateStock(candidate)) + " in stock at " + storeName + ".";
    if (cost.has_value()) {
      buying += " " + to_string(cost->orderQuantity) + " pcs cost " + formatMicros(cost->totalMicros) + currency + ".";
    }
    panelRow("", buying, uiSecondaryText());
    if (candidateEndOfLife(candidate)) {
      panelRow("", "End of life: the manufacturer has stopped making this part.", uiWarnColor());
      panelRow("", storeName + " still sells it while stock lasts. Find another part if you can.", uiWarnColor());
    }
    if (!entry.fits) panelRow("", "The checks cannot confirm this part fits the BOM line. Check it in the store first.", uiWarnColor());
  }
  panel.push_back(ftxui::text(" "));
  panel.push_back(statusRow(projects_.picker.status, uiMutedText()));
  return ftxui::vbox({move(header), ftxui::vbox(move(body)),
                      ftxui::vbox(move(rows)) | ftxui::yframe | ftxui::vscroll_indicator | ftxui::flex | ftxui::reflect(projects_.tableBounds),
                      ftxui::vbox(move(panel))});
}

ftxui::Element App::renderBomOrder(int screenWidth) const {
  auto self = const_cast<App*>(this);
  const auto rows = bomPurchasesIn(BomLineState::Chosen);
  auto buttons = buttonGroup({
      target(uiButton("Save cart file", "c", UiButtonKind::Primary), "bom.order.cart", UiTargetKind::Button,
             [self] { self->saveBomCartFiles(); }),
      target(uiButton("Open next page", "l"), "bom.order.page", UiTargetKind::Button, [self] { self->openBomOrderPage(true); }),
      target(uiButton("Mark ordered", "m"), "bom.order.mark", UiTargetKind::Button, [self] { self->markBomOrdered(false); }),
  });
  const auto count = static_cast<int>(rows.size());
  const auto buyableCount = static_cast<int>(count_if(rows.begin(), rows.end(), [](const BomPurchase* row) { return row->buyable(); }));
  string line2 = partCount(count) + " to order" +
                 (projects_.orderStores.empty() ? string() : " at " + projects_.orderStores) +
                 (projects_.orderCost.empty() ? string() : ", about " + projects_.orderCost) + ".";
  auto sub = projects_.orderConfirm ? styledText("Mark " + partCount(buyableCount) + " as ordered? Press y to confirm or n to cancel.", uiWarnColor())
                                    : styledText(line2, uiMutedText());
  auto header = uiPageHeader(uiHeaderText("Order", uiPrimaryText()), move(sub), move(buttons));

  auto partColumn = tableColumn(14), numberColumn = tableColumn(14), storeColumn = tableColumn(8), orderColumn = tableColumn(8),
       costColumn = tableColumn(12), pageColumn = tableColumn(8);
  partColumn.fit("Part");
  numberColumn.fit("Part number");
  storeColumn.fit("Store");
  orderColumn.fit("Order");
  costColumn.fit("Not buyable now");
  // The price of a Mouser part is only known until the app closes.
  const auto costText = [](const BomPurchase& row) {
    return row.cost->priced ? formatMicros(row.cost->totalMicros) + " " + row.offer->currency
                            : "See " + vendorDisplayName(row.provider);
  };
  pageColumn.fit("Opened");
  for (const auto* row : rows) {
    partColumn.fit(lineName(projects_.analysis.lines[projects_.analysis.matches[row->matchIndex].lineIndex]));
    numberColumn.fit(row->part);
    storeColumn.fit(vendorDisplayName(row->provider));
    if (row->buyable()) {
      orderColumn.fit(to_string(row->cost->orderQuantity) + " pcs");
      costColumn.fit(costText(*row));
    }
  }
  costColumn.fit(projects_.orderCost);
  const auto widths = fitColumns({partColumn, numberColumn, storeColumn, orderColumn, costColumn, pageColumn}, screenWidth - 5);
  const int partWidth = widths[0];
  const int numberWidth = widths[1];
  const int storeWidth = widths[2];
  const int orderWidth = widths[3];
  const int costWidth = widths[4];
  const int pageWidth = widths[5];
  ftxui::Elements table;
  table.push_back(ftxui::hbox({ftxui::text("   "), tableCell("Part", partWidth, uiMutedText()),
                               tableCell("Part number", numberWidth, uiMutedText()), tableCell("Store", storeWidth, uiMutedText()),
                               tableCell("Order", orderWidth, uiMutedText(), false, true),
                               tableCell("Cost", costWidth, uiMutedText(), false, true), tableCell("Page", pageWidth, uiMutedText()),
                               ftxui::filler()}));
  for (size_t index = 0; index < rows.size(); ++index) {
    const auto& row = *rows[index];
    const auto& line = projects_.analysis.lines[projects_.analysis.matches[row.matchIndex].lineIndex];
    const bool selected = index == min(projects_.orderSelection, rows.size() - 1);
    const bool buyable = row.buyable();
    auto tableRow = selectableRow(
        {tableCell(lineName(line), partWidth, selected ? uiFocusColor() : uiPrimaryText(), true),
         tableCell(row.part, numberWidth, uiSecondaryText()), tableCell(vendorDisplayName(row.provider), storeWidth, uiSecondaryText()),
         tableCell(buyable ? to_string(row.cost->orderQuantity) + " pcs" : string(), orderWidth, uiPrimaryText(), false, true),
         tableCell(buyable ? costText(row) : string("Not buyable now"), costWidth,
                   buyable ? uiPrimaryText() : uiWarnColor(), buyable, true),
         tableCell(projects_.orderOpened.count(row.lineKey) > 0 ? "Opened" : "", pageWidth, uiSuccessColor())},
                                  selected);
    table.push_back(target(move(tableRow), "bom.order.row." + to_string(index), UiTargetKind::Row, [self, index] {
      self->projects_.orderSelection = index;
      self->dirty_ = true;
    }));
  }
  table.push_back(ftxui::text(" "));
  table.push_back(ftxui::hbox({ftxui::text("   "), tableCell("Total", partWidth + numberWidth + storeWidth + orderWidth, uiSecondaryText()),
                               tableCell(projects_.orderCost.empty() ? string("-") : projects_.orderCost, costWidth, uiPrimaryText(), true, true),
                               ftxui::filler()}));
  return ftxui::vbox({move(header), ftxui::vbox(move(table)) | ftxui::yframe | ftxui::flex | ftxui::reflect(projects_.tableBounds)});
}

ftxui::Element App::renderBomReceive(int screenWidth) const {
  auto self = const_cast<App*>(this);
  const auto rows = bomPurchasesIn(BomLineState::Ordered);
  auto buttons = buttonGroup({
      target(uiButton("Receive", "Enter", UiButtonKind::Primary), "bom.receive.one", UiTargetKind::Button,
             [self] { self->beginBomReceive(); }),
      target(uiButton("Receive all", "a"), "bom.receive.all", UiTargetKind::Button, [self] { self->receiveAllBomOrders(); }),
  });
  set<string> providers;
  for (const auto* row : rows) providers.insert(vendorDisplayName(row->provider));
  string stores;
  for (const auto& name : providers) stores += (stores.empty() ? "" : " and ") + name;
  const auto count = static_cast<int>(rows.size());
  auto header = uiPageHeader(uiHeaderText("Receive", uiPrimaryText()),
                             styledText(voiceCount(count, "part", "parts") + " ordered" + (stores.empty() ? string() : " from " + stores) +
                                            ". Receive each one when it arrives.",
                                        uiMutedText()),
                             move(buttons));

  auto partColumn = tableColumn(12), numberColumn = tableColumn(14), orderedColumn = tableColumn(8), stockColumn = tableColumn(14),
       whereColumn = tableColumn(10);
  partColumn.fit("Part");
  numberColumn.fit("Part number");
  orderedColumn.fit("Ordered");
  stockColumn.fit("Stock part");
  whereColumn.fit("Goes to");
  for (const auto* row : rows) {
    partColumn.fit(lineName(projects_.analysis.lines[projects_.analysis.matches[row->matchIndex].lineIndex]));
    numberColumn.fit(row->part);
    orderedColumn.fit(to_string(row->order.has_value() ? row->order->quantity : row->toBuy) + " pcs");
    stockColumn.fit(row->stockPart);
    whereColumn.fit(row->goesTo);
  }
  const auto widths = fitColumns({partColumn, numberColumn, orderedColumn, stockColumn, whereColumn}, screenWidth - 5);
  const int partWidth = widths[0];
  const int numberWidth = widths[1];
  const int orderedWidth = widths[2];
  const int stockWidth = widths[3];
  const int whereWidth = widths[4];
  ftxui::Elements table;
  table.push_back(ftxui::hbox({ftxui::text("   "), tableCell("Part", partWidth, uiMutedText()),
                               tableCell("Part number", numberWidth, uiMutedText()),
                               tableCell("Ordered", orderedWidth, uiMutedText(), false, true),
                               tableCell("Stock part", stockWidth, uiMutedText()), tableCell("Goes to", whereWidth, uiMutedText()),
                               ftxui::filler()}));
  for (size_t index = 0; index < rows.size(); ++index) {
    const auto& row = *rows[index];
    const auto& line = projects_.analysis.lines[projects_.analysis.matches[row.matchIndex].lineIndex];
    const bool selected = index == min(projects_.receiveSelection, rows.size() - 1);
    auto tableRow = selectableRow({tableCell(lineName(line), partWidth, selected ? uiFocusColor() : uiPrimaryText(), true),
                                   tableCell(row.part, numberWidth, uiSecondaryText()),
                                   tableCell(to_string(row.order.has_value() ? row.order->quantity : row.toBuy) + " pcs", orderedWidth,
                                             uiPrimaryText(), false, true),
                                   tableCell(row.stockPart, stockWidth, uiSecondaryText()),
                                   tableCell(row.goesTo, whereWidth, row.goesTo == "No location" ? uiMutedText() : uiLinkColor())},
                                  selected);
    table.push_back(target(move(tableRow), "bom.receive.row." + to_string(index), UiTargetKind::Row, [self, index] {
      self->projects_.receiveSelection = index;
      self->dirty_ = true;
    }));
  }
  return ftxui::vbox({move(header), ftxui::vbox(move(table)) | ftxui::yframe | ftxui::flex | ftxui::reflect(projects_.tableBounds)});
}

ftxui::Element App::renderBomLines(int screenWidth) const {
  auto self = const_cast<App*>(this);
  const auto* project = activeBomProject();
  auto buttons = buttonGroup({target(uiButton("Find in racks", "f", UiButtonKind::Primary), "bom.find-in-racks",
                                     UiTargetKind::Button, [self] { self->requestBomFindInRacks(); })});
  auto header = uiPageHeader(uiHeaderText((project == nullptr ? string("Project") : project->name) + ": all lines", uiPrimaryText()),
                             styledText(partCount(projects_.progress.lines) + " for " + voiceCount(projects_.analysis.boards, "board", "boards") + ".",
                                        uiMutedText()),
                             move(buttons));

  // Rows keep the analysis order, so the arrow keys and the groups agree.
  const auto groupOf = [](BomLineState state) {
    return state == BomLineState::InStock ? 0 : state == BomLineState::ToConfirm ? 1 : 2;
  };
  struct LineCells {
    BomLineState state;
    string where;
    string stateText;
    ftxui::Color stateColor;
  };
  vector<int> groupCounts(3, 0);
  vector<LineCells> lineCells;
  auto partColumn = tableColumn(14), packageColumn = tableColumn(8), whereColumn = tableColumn(12), needColumn = tableColumn(5),
       haveColumn = tableColumn(5), stateColumn = tableColumn(12);
  partColumn.fit("Part");
  packageColumn.fit("Package");
  whereColumn.fit("Where");
  needColumn.fit("Need");
  haveColumn.fit("Have");
  stateColumn.fit("State");
  for (const auto& match : projects_.analysis.matches) {
    const auto& line = projects_.analysis.lines[match.lineIndex];
    const auto state = project == nullptr ? BomLineState::ToChoose : bomLineState(match, bomLineKey(line), project->enrichment);
    ++groupCounts[groupOf(state)];
    const auto* item = store_.findById(match.chosenItemId());
    const auto place = item == nullptr ? string() : bomItemPlace(*item, store_.racks());
    LineCells cells{state, item == nullptr ? string("-") : place.empty() ? string("No location") : place, "In stock", uiSuccessColor()};
    const int shortBy = max(0, match.needed - match.available);
    switch (state) {
      case BomLineState::InStock: break;
      case BomLineState::ToConfirm: cells.stateText = "To confirm"; cells.stateColor = uiWarnColor(); break;
      case BomLineState::ToChoose:
        cells.stateText = match.confirmed && match.available > 0 ? "Short " + to_string(shortBy) : string("To choose");
        cells.stateColor = uiDangerColor();
        break;
      case BomLineState::Chosen: {
        const auto chosen = project->enrichment.find(bomLineKey(line));
        cells.stateText = "Chosen at " + bomEnrichmentSupplier(chosen->second);
        cells.stateColor = uiSecondaryText();
        break;
      }
      case BomLineState::Ordered: cells.stateText = "Ordered"; cells.stateColor = uiLinkColor(); break;
    }
    if (state != BomLineState::InStock && state != BomLineState::ToConfirm && !match.confirmed) cells.where = "-";
    partColumn.fit(line.designation);
    packageColumn.fit(packageFromFootprint(line.footprint));
    whereColumn.fit(cells.where);
    needColumn.fit(to_string(match.needed));
    haveColumn.fit(to_string(match.available));
    stateColumn.fit(cells.stateText);
    lineCells.push_back(move(cells));
  }
  const auto widths = fitColumns({partColumn, packageColumn, whereColumn, needColumn, haveColumn, stateColumn}, screenWidth - 5);
  const int partWidth = widths[0];
  const int packageWidth = widths[1];
  const int whereWidth = widths[2];
  const int needWidth = widths[3];
  const int haveWidth = widths[4];
  const int stateWidth = widths[5];
  ftxui::Elements table;
  table.push_back(ftxui::hbox({ftxui::text("   "), tableCell("Part", partWidth, uiMutedText()),
                               tableCell("Package", packageWidth, uiMutedText()), tableCell("Where", whereWidth, uiMutedText()),
                               tableCell("Need", needWidth, uiMutedText(), false, true),
                               tableCell("Have", haveWidth, uiMutedText(), false, true), tableCell("State", stateWidth, uiMutedText()),
                               ftxui::filler()}));

  int previousGroup = -1;
  for (size_t index = 0; index < projects_.analysis.matches.size(); ++index) {
    const auto& match = projects_.analysis.matches[index];
    const auto& line = projects_.analysis.lines[match.lineIndex];
    const auto& [state, where, stateText, stateColor] = lineCells[index];
    const int group = groupOf(state);
    if (group != previousGroup) {
      table.push_back(groupRow(group == 0 ? "In stock" : group == 1 ? "To confirm" : "Not in stock",
                               group == 0 ? uiSuccessColor() : group == 1 ? uiWarnColor() : uiDangerColor(), groupCounts[group]));
      previousGroup = group;
    }
    const bool selected = index == min(projects_.splitSelection, projects_.analysis.matches.size() - 1);
    auto row = selectableRow({tableCell(line.designation, partWidth, selected ? uiFocusColor() : uiPrimaryText(), true),
                              tableCell(packageFromFootprint(line.footprint), packageWidth, uiSecondaryText()),
                              tableCell(where, whereWidth, where == "-" || where == "No location" ? uiMutedText() : uiLinkColor()),
                              tableCell(to_string(match.needed), needWidth, uiSecondaryText(), false, true),
                              tableCell(to_string(match.available), haveWidth, match.sufficient ? uiPrimaryText() : uiDangerColor(),
                                        true, true),
                              tableCell(stateText, stateWidth, stateColor)},
                             selected);
    table.push_back(target(move(row), "bom.line." + to_string(index), UiTargetKind::Row, [self, index] {
      self->projects_.splitSelection = index;
      self->dirty_ = true;
    }));
  }
  return ftxui::vbox({move(header), ftxui::vbox(move(table)) | ftxui::yframe | ftxui::vscroll_indicator | ftxui::flex |
                                        ftxui::reflect(projects_.tableBounds)});
}

ftxui::Element App::renderBomBrowse(int screenWidth) const {
  auto self = const_cast<App*>(this);
  const auto* project = activeBomProject();
  const bool confirming = projects_.browseReturn == BomView::Confirm;
  size_t open = 0;
  struct Row {
    string part, package, detail, mark;
    ftxui::Color color;
    bool todo;
  };
  vector<Row> rows;
  auto partColumn = tableColumn(14), packageColumn = tableColumn(8), detailColumn = tableColumn(12);
  partColumn.fit("Part");
  packageColumn.fit("Package");
  detailColumn.fit("State");
  for (const auto& key : projects_.stepKeys) {
    const auto index = bomMatchIndex(key);
    if (index == string::npos || project == nullptr) continue;
    const auto& match = projects_.analysis.matches[index];
    const auto& line = projects_.analysis.lines[match.lineIndex];
    const auto state = bomLineState(match, key, project->enrichment);
    Row row{lineName(line), packageFromFootprint(line.footprint), "", "[x]", uiSuccessColor(), false};
    if (confirming) {
      row.todo = state == BomLineState::ToConfirm;
      row.detail = row.todo ? "To confirm" : "Done";
    } else {
      row.todo = state == BomLineState::ToChoose;
      row.detail = state == BomLineState::ToChoose ? "To choose"
                   : state == BomLineState::Chosen ? "Chosen at " + bomEnrichmentSupplier(project->enrichment.at(key))
                                                   : "Done";
    }
    if (row.todo) {
      row.mark = "[ ]";
      row.color = uiWarnColor();
      ++open;
    }
    partColumn.fit(row.part);
    packageColumn.fit(row.package);
    detailColumn.fit(row.detail);
    rows.push_back(move(row));
  }
  auto header = uiPageHeader(uiHeaderText(confirming ? "All parts to confirm" : "All parts to buy", uiPrimaryText()),
                             styledText(to_string(open) + " of " + to_string(rows.size()) + " still to do. Pick any part to go to it.",
                                        uiMutedText()),
                             buttonGroup({target(uiButton("Back to the project", "Esc"), "bom.browse.back", UiTargetKind::Button,
                                                 [self] { self->openBomOverview(); })}));
  const auto widths = fitColumns({partColumn, packageColumn, detailColumn}, screenWidth - 9);
  ftxui::Elements table;
  table.push_back(ftxui::hbox({ftxui::text("      "), tableCell("Part", widths[0], uiMutedText()),
                               tableCell("Package", widths[1], uiMutedText()), tableCell("State", widths[2], uiMutedText()),
                               ftxui::filler()}));
  const auto selection = rows.empty() ? size_t{0} : min(projects_.browseSelection, rows.size() - 1);
  for (size_t index = 0; index < rows.size(); ++index) {
    const auto& row = rows[index];
    const bool selected = index == selection;
    const bool current = index == projects_.stepPosition;
    auto line = selectableRow({styledText(row.mark + " ", row.color),
                               tableCell(row.part, widths[0], selected ? uiFocusColor() : row.todo ? uiPrimaryText() : uiMutedText(), true),
                               tableCell(row.package, widths[1], uiSecondaryText()),
                               tableCell(row.detail + (current ? "  (here)" : ""), widths[2], row.color)},
                              selected);
    table.push_back(target(move(line), "bom.browse.row." + to_string(index), UiTargetKind::Row, [self, index] {
      self->projects_.browseSelection = index;
      self->pickBomBrowseLine(index);
    }));
  }
  return ftxui::vbox({move(header), ftxui::vbox(move(table)) | ftxui::yframe | ftxui::vscroll_indicator | ftxui::flex |
                                        ftxui::reflect(projects_.tableBounds)});
}

}  // namespace inventatory
