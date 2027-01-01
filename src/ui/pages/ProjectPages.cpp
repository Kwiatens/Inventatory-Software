// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The Projects page: what a board still needs, what to decide next, and collecting the parts from the racks.

#include "App.h"

#include "core/parts/DecimalParse.h"
#include "core/racks/SlotFit.h"
#include "core/text/Voice.h"
#include "import/bom/BomImport.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>

namespace inventatory {

using namespace std;
using look::Ink;
using look::SlotAt;

namespace {

string joinedDesignators(const vector<string>& designators) {
  string text;
  for (const auto& each : designators) text += (text.empty() ? "" : " ") + each;
  return text;
}

string firstWord(const string& text) { return text.substr(0, text.find(' ')); }

// "499k 1% 0603"
string shortWords(const look::PartFacts& facts, int columns) {
  if (!facts.measured) return look::shortNumber(facts.number.empty() ? facts.value : facts.number, 15);
  auto rating = firstWord(facts.rating);
  if (facts.rating.rfind(rating + " V", 0) == 0) rating += "V";
  const auto words = trim(facts.value + " " + rating);
  const auto all = trim(words + " " + facts.package);
  return displayWidth(all) > static_cast<size_t>(columns) ? words : all;
}

string parts(int count) { return voiceCount(count, "part", "parts"); }

vector<look::BarPart> barParts(const BomProjectProgress& progress) {
  return {{progress.inStock, Ink::BarStock, "in stock"},
          {progress.toConfirm, Ink::BarConfirm, "to confirm", true},
          {progress.ordered, Ink::BarOrdered, "on the way"},
          {progress.chosen, Ink::BarChosen, "chosen"},
          {progress.toChoose, Ink::BarOpen, "to choose"}};
}

string nextStep(const BomProjectProgress& progress) {
  if (progress.toConfirm > 0) {
    const auto confirm = "Confirm " + parts(progress.toConfirm);
    return progress.toChoose > 0 ? confirm + ", then choose " + to_string(progress.toChoose) + " to buy" : confirm;
  }
  if (progress.toChoose > 0) return "Choose " + parts(progress.toChoose) + " to buy";
  if (progress.chosen > 0) return "Order " + parts(progress.chosen);
  if (progress.ordered > 0) return "Receive " + parts(progress.ordered) + " when they arrive";
  return "You have everything, so collect the parts";
}

void lineHead(look::PageCanvas& page, int y, const BomLine& line) {
  page.canvas.put(page.text, y, look::shortNumber(line.designation, 10), Ink::Text, true);
  page.canvas.put(page.text + 11, y, look::shortNumber(packageFromFootprint(line.footprint), 13), Ink::Second);
}

// The words with a number in them are the values, like "25V" and "X7R".
void putBoldValues(look::Canvas& canvas, int x, int y, const string& words, Ink ink) {
  istringstream in(words);
  for (string word; in >> word;) {
    const bool value = word.find_first_of("0123456789") != string::npos;
    x = canvas.put(x, y, word, ink, value) + 1;
  }
}

string ratingWhy(const BomLine& line, const InventoryItem& item, RatingFit fit) {
  const auto asked = bomLineRatings(line);
  const auto has = itemRatings(item);
  const auto percent = [](double value) { return formatClassicDecimal(value, 4) + "%"; };
  switch (fit) {
    case RatingFit::VoltageUnknown:
      return "The design says part should be " + formatClassicDecimal(asked.volts.value_or(0), 4) +
             "V rated, but this one doesn't have that parameter. Please verify";
    case RatingFit::WorseTolerance:
      return "The design says part should be " + percent(asked.tolerance.value_or(0)) + " and this one is " +
             percent(has.tolerance.value_or(0));
    case RatingFit::OtherDielectric:
      return "The design says part should be " + asked.dielectric + " and this one is " + has.dielectric;
    case RatingFit::Fits:
    case RatingFit::VoltageTooLow: break;
  }
  return {};
}

string whyAsk(const BomMatch& match, const BomLine& line, const BomMatchCandidate& candidate,
              const look::PartFacts& facts, const InventoryItem& item) {
  // A rating left to check matters more than a value a little off.
  if (candidate.ratings != RatingFit::Fits) return ratingWhy(line, item, candidate.ratings);
  ValueKind kind = ValueKind::None;
  const auto wanted = parseElectricalValue(splitRatings(line.designation).value, kind);
  if (facts.measured && wanted.has_value() && *wanted > 0.0) {
    const double difference = facts.size / *wanted - 1.0;
    if (abs(difference) >= 0.0005) {
      return formatClassicFixed(abs(difference) * 100.0, abs(difference) < 0.1 ? 1 : 0) + "% " +
             (difference < 0.0 ? "lower" : "higher") + " than the board asks for";
    }
  }
  if (candidate.similarNumber) return "Nearly the same part number, the ending is different";
  switch (match.check) {
    case BomCheckReason::Ambiguous: return "More than one of your parts fits";
    case BomCheckReason::IdentityNotInStock: return "The board asks for another part number";
    case BomCheckReason::SimilarNumber: return "Nearly the same part number, the ending is different";
    case BomCheckReason::QuantityConflict: return "The file has two different counts for this part";
    case BomCheckReason::NearValue: return "Not exactly the value the board asks for";
    case BomCheckReason::Unverified: return "Same value, but check the package";
    case BomCheckReason::OverrideLost: return "You said yes to a part here, but it has changed since";
    case BomCheckReason::OtherRefused: return "This one fits too, but you said no to a similar part";
    case BomCheckReason::None: break;
  }
  return {};
}

}  // namespace

const PageState::ProjectFacts& App::projectFacts(const BomProject& project) const {
  size_t stamp = 0;
  const hash<string> hashed;
  const auto mix = [&](const string& text) { stamp ^= hashed(text) + 0x9e3779b9U + (stamp << 6U) + (stamp >> 2U); };
  for (const auto& each : bomProjects_) {
    mix(each.id + to_string(each.boards));
    for (const auto& [key, value] : each.overrides) mix(key + value);
    for (const auto& [key, value] : each.enrichment) mix(key + value);
  }
  const auto now = contentStamp() + "|" + to_string(stamp);
  if (ui_.projectsFor != now) {
    ui_.projectsFor = now;
    ui_.projects.clear();
  }
  const auto known = ui_.projects.find(project.id);
  if (known != ui_.projects.end()) return known->second;
  auto& facts = ui_.projects[project.id];
  const auto file = parseBomText(project.bomText, project.name);
  if (!file.ok) return facts;
  const auto analysis = analyzeBom(file, store_.items(), project.boards, project.overrides);
  facts.progress = bomProjectProgress(analysis, project.enrichment, store_);
  for (const auto& match : analysis.matches) {
    if (match.confirmed) facts.itemIds.insert(match.chosenItemId());
  }
  return facts;
}

vector<size_t> App::projectOrder() const {
  const auto query = trim(ui_.projectQuery);
  vector<size_t> order;
  for (size_t index = 0; index < bomProjects_.size(); ++index) {
    if (query.empty() || containsInsensitive(bomProjects_[index].name, query)) order.push_back(index);
  }
  return order;
}

const BomProject* App::chosenProject() const {
  const auto order = projectOrder();
  if (order.empty()) return nullptr;
  const bool found = find(order.begin(), order.end(), projects_.projectSelection) != order.end();
  return &bomProjects_[found ? projects_.projectSelection : order.front()];
}

void App::askProjectDelete(const string& id) {
  projects_.view = BomView::List;
  for (size_t index = 0; index < bomProjects_.size(); ++index) {
    if (bomProjects_[index].id == id) projects_.projectSelection = index;
  }
  // The question is shown at the chosen project, and a search can hide that one.
  if (const auto* shown = chosenProject(); shown == nullptr || shown->id != id) ui_.projectQuery.clear();
  askDelete(id);
}

vector<string> App::openLines() const {
  vector<string> confirm;
  vector<string> choose;
  const auto* project = activeBomProject();
  if (project == nullptr || !projects_.analysisValid) return confirm;
  for (const auto& match : projects_.analysis.matches) {
    const auto key = bomLineKey(projects_.analysis.lines[match.lineIndex]);
    const auto state = bomLineState(match, key, project->enrichment);
    if (state == BomLineState::ToConfirm) confirm.push_back(key);
    else if (state == BomLineState::ToChoose) choose.push_back(key);
  }
  confirm.insert(confirm.end(), choose.begin(), choose.end());
  return confirm;
}

size_t App::candidateAt(const BomMatch& match) const {
  const auto found = find_if(match.candidates.begin(), match.candidates.end(),
                             [&](const BomMatchCandidate& candidate) { return candidate.itemId == ui_.candidateId; });
  return found == match.candidates.end() ? 0 : static_cast<size_t>(found - match.candidates.begin());
}

// A scan can put another line or another part first, and Enter would then confirm something the user hasn't read.
void App::keepProjectCursor() {
  if (page_ != Page::Projects || !projects_.analysisValid) return;
  if (ui_.mode == PageState::Mode::Buying && ui_.buying.asking == PageState::Buying::Asking::Own) {
    if (!ui_.buying.partId.empty()) return;
    const auto parts = ownParts();
    if (!parts.empty()) ui_.buying.partId = store_.items()[parts.front()].id;
    return;
  }
  if (projects_.view != BomView::Overview) return;
  const auto open = openLines();
  if (open.empty()) return;
  if (find(open.begin(), open.end(), ui_.lineKey) == open.end()) {
    ui_.lineKey = open.front();
    ui_.candidateId.clear();
    dirty_ = true;
  }
  const auto index = bomMatchIndex(ui_.lineKey);
  if (index == string::npos || projects_.analysis.matches[index].candidates.empty()) return;
  const auto& match = projects_.analysis.matches[index];
  ui_.candidateId = match.candidates[candidateAt(match)].itemId;
}

void App::drawProjects(look::PageCanvas& page, look::FrameText& about) const {
  if (buyingPage() || (ui_.mode == PageState::Mode::Buying && ui_.buying.asking == PageState::Buying::Asking::Own)) {
    drawBuying(page, about);
    return;
  }
  if (projects_.analysisValid && projects_.view == BomView::Build) {
    if (projects_.deductPrompt) drawCollected(page, about);
    else drawCollect(page, about);
    return;
  }
  if (projects_.analysisValid && projects_.view == BomView::Overview && activeBomProject() != nullptr) {
    drawProject(page, about);
    return;
  }

  auto* self = const_cast<App*>(this);
  const auto order = projectOrder();
  about.text = ui_.projectQuery;
  about.hint = "Search a project";
  about.typing = ui_.mode == PageState::Mode::Typing;
  about.note = voiceCount(static_cast<int>(order.size()), "project", "projects");
  const bool deleting = ui_.mode == PageState::Mode::Deleting;
  if (about.typing) {
    about.keys = {{"Enter", "done"}, {"Up/Down", "choose"}, {"Esc", "clear"}};
  } else if (deleting) {
    about.keys = {{"y", "yes"}, {"x", "no"}};
  } else if (order.empty()) {
    about.keys = {{"n", "add a project"}, {"Space", "all actions"}};
  } else {
    about.keys = {{"Up/Down", "choose"},  {"Enter", "open"}, {"c", "collect"},
                  {"n", "add a project"}, {"/", "search"},   {"Space", "all actions"}};
  }
  if (bomProjects_.empty()) {
    page.canvas.put(page.text, page.top + 1, "No projects yet.", Ink::Text, true);
    page.canvas.put(page.text, page.top + 2, "Open the parts list of a board to see which parts you have.", Ink::Muted);
    page.buttons(page.text, page.top + 4, {{"Add a project", "n", look::ButtonKind::Main}});
    return;
  }
  if (order.empty()) {
    page.canvas.put(page.text, page.top + 1, "No project is called that.", Ink::Text, true);
    return;
  }

  const int lead = page.small ? 0 : 1;
  look::Flow flow;
  for (const auto index : order) {
    const auto& project = bomProjects_[index];
    const auto& facts = projectFacts(project);
    if (&project == chosenProject()) {
      const int height = page.small ? 7 : 10;
      flow.cursorInNext(0, height - 1);
      flow.add(height, [&page, &project, &facts, height, lead, deleting](int y) {
        const int first = y + lead;
        if (deleting) {
          page.opened(y, height, Ink::Warn);
          page.canvas.put(page.text, first, "Delete " + look::fit(project.name, 60) + "?", Ink::Text, true);
          page.canvas.put(page.text, first + 1, "Your stock stays as it is, but you can't get the project back.",
                          Ink::Second);
          if (facts.progress.ordered > 0)
            page.canvas.put(page.text, first + 2, "It still has " + parts(facts.progress.ordered) + " on the way.",
                            Ink::Warn);
          page.buttons(page.text, first + 4, {{"Yes, delete it", "y", look::ButtonKind::Main}, {"No", "x"}});
          return;
        }
        page.opened(y, height);
        page.canvas.put(page.text, first, look::fit(project.name, 60), Ink::Text, true);
        page.canvas.putRight(page.right, first,
                             voiceCount(project.boards, "board", "boards") + ", " + parts(facts.progress.lines),
                             Ink::Text);
        look::projectBar(page, first + 2 - (page.small ? 1 : 0), barParts(facts.progress));
        const int next = page.small ? y + 4 : y + 6;
        page.canvas.put(page.text, next, "Next", Ink::Muted);
        page.canvas.put(page.text + 6, next, nextStep(facts.progress));
        page.buttons(page.text, page.small ? y + 6 : y + 8,
                     {{"Open", "Enter", look::ButtonKind::Main}, {"Collect what you have", "c"}});
      });
      flow.gap(page.small ? 1 : 2);
      continue;
    }
    flow.add(1, [self, &page, &project, &facts, index](int y) {
      const string id = "project." + project.id;
      const bool hovered = page.canvas.hovered(id);
      if (hovered) page.canvas.fill(page.left, y, look::kColumnWidth, 1, Ink::Panel);
      page.canvas.put(page.text, y, look::fit(project.name, 60), Ink::Text, true);
      page.canvas.putRight(page.right, y, parts(facts.progress.lines), Ink::Muted);
      page.canvas.click(page.left, y, look::kColumnWidth, 1, id, [self, index] {
        self->projects_.projectSelection = index;
        if (self->ui_.mode == PageState::Mode::Deleting) self->ui_.mode = PageState::Mode::Browse;
        self->dirty_ = true;
      });
    });
    flow.gap(1);
  }
  flow.draw(page, page.top, page.bottom, ui_.projectScroll);
}

void App::drawProject(look::PageCanvas& page, look::FrameText& about) const {
  const auto& project = *activeBomProject();
  const auto& progress = projects_.progress;
  const auto open = openLines();
  const auto here = find(open.begin(), open.end(), ui_.lineKey);
  const auto chosen = here == open.end() ? size_t{0} : static_cast<size_t>(here - open.begin());
  const bool confirming = chosen < open.size() && chosen < static_cast<size_t>(progress.toConfirm);

  about.text = project.name;
  about.searchable = false;
  about.note = voiceCount(project.boards, "board", "boards") + ", " + parts(progress.lines);
  if (!open.empty()) about.keys.push_back({"Enter", confirming ? "use it" : "choose a part"});
  if (open.size() > 1) about.keys.push_back({"Up/Down", "choose"});
  about.keys.push_back({"c", "collect"});
  if (progress.chosen > 0) about.keys.push_back({"o", "order"});
  about.keys.push_back({"Esc", "back"});
  about.keys.push_back({"Space", "all actions"});

  look::projectBar(page, page.top, barParts(progress));
  const int flowTop = page.top + (page.small ? 3 : 4);
  const int flowBottom = drawProjectSteps(page) - 4;
  look::Flow flow;
  addUnclearRows(page, flow);
  if (open.empty()) {
    const bool unclear = !projects_.file.warnings.empty();
    flow.add(1, [&page, words = string(progress.chosen > 0    ? "Every missing part is chosen, so you can order them."
                                       : progress.ordered > 0 ? "The missing parts are ordered."
                                       : unclear              ? "You have all the other parts for this board."
                                                              : "You have every part for this board.")](int y) {
      page.canvas.put(page.text, y, words, Ink::Text, true);
    });
    flow.draw(page, flowTop, flowBottom, ui_.projectScroll);
    return;
  }
  addOpenLines(page, flow, open, chosen);
  const int below = flow.draw(page, flowTop, flowBottom, ui_.projectScroll);
  if (below > 0) page.canvas.put(page.text, flowBottom + 1, to_string(below) + " more", Ink::Dim);
}

// What can be done with the lines that need nothing any more, at the bottom of the page. Returns the first row of it.
int App::drawProjectSteps(look::PageCanvas& page) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto& progress = projects_.progress;
  struct Step {
    string title;
    string words;
    string price;
    string key;
    string action;
  };
  vector<Step> steps;
  if (progress.chosen > 0)
    steps.push_back({"Chosen", parts(progress.chosen) + " to order", projects_.orderCost, "o", "order"});
  if (progress.ordered > 0) steps.push_back({"On the way", parts(progress.ordered) + " ordered", {}, "r", "receive"});
  if (progress.inStock > 0) {
    const auto plan = bomPickPlan();
    const auto racks = count_if(plan.stops.begin(), plan.stops.end(),
                                [](const BomPickStop& stop) { return !stop.rackId.empty(); });
    steps.push_back({"In stock",
                     parts(progress.inStock) +
                         (racks > 0 ? " in " + voiceCount(static_cast<int>(racks), "rack", "racks") : string()),
                     {},
                     "c",
                     "collect"});
  }
  const int last = canvas.height() - (page.small ? 4 : 7);
  const int first = steps.empty() ? last : last - 2 * (static_cast<int>(steps.size()) - 1);
  int row = first;
  for (const auto& step : steps) {
    canvas.put(page.text, row, step.title, Ink::Text, true);
    canvas.put(page.text + 11, row, step.words, Ink::Muted);
    canvas.put(page.text + 59, row, look::fit(step.price, 14));
    canvas.putRight(page.right, row, step.key + "  " + step.action, Ink::Accent);
    canvas.click(page.left, row, look::kColumnWidth, 1, "foot." + step.key,
                 [self, key = step.key] { self->pressKey(key); });
    row += 2;
  }
  return first;
}

// The rows of the file that couldn't be read as a part.
void App::addUnclearRows(look::PageCanvas& page, look::Flow& flow) const {
  const auto& unclear = projects_.file.warnings;
  if (unclear.empty()) return;
  const size_t shown = min<size_t>(unclear.size(), page.small ? 2 : 4);
  flow.add(static_cast<int>(shown) + 1, [&page, &unclear, shown](int y) {
    page.canvas.put(page.text, y, "Check these rows in your file, then open it again", Ink::Warn, true);
    page.canvas.putRight(page.right, y, to_string(unclear.size()), Ink::Warn, true);
    for (size_t row = 0; row < shown; ++row) {
      const bool more = row + 1 == shown && unclear.size() > shown;
      page.canvas.put(page.text, y + 1 + static_cast<int>(row),
                      more ? "and " + to_string(unclear.size() - row) + " more" : look::fit(unclear[row], 86),
                      Ink::Second);
    }
  });
  flow.gap(page.small ? 1 : 2);
}

// The lines to confirm come first in `keys`, then the ones that need a part.
void App::addOpenLines(look::PageCanvas& page, look::Flow& flow, const vector<string>& keys, size_t chosen) const {
  const auto& progress = projects_.progress;
  const auto toConfirm = static_cast<size_t>(progress.toConfirm);
  const int lead = page.small ? 0 : 1;
  const auto heading = [&](const string& words, int count, Ink ink) {
    flow.addHeading(lead, [&page, words, count, ink](int y) {
      page.canvas.put(page.text, y, words, Ink::Text, true);
      page.canvas.putRight(page.right, y, to_string(count), ink, true);
    });
  };
  for (size_t index = 0; index < keys.size(); ++index) {
    const auto matchIndex = bomMatchIndex(keys[index]);
    if (matchIndex == string::npos) continue;
    const auto& match = projects_.analysis.matches[matchIndex];
    const bool confirm = index < toConfirm;
    if (index == 0 && confirm) heading("To confirm", progress.toConfirm, Ink::Warn);
    if (index == toConfirm) {
      if (index > 0) flow.gap(page.small ? 1 : 2);
      heading("To choose", progress.toChoose, Ink::Text);
    }
    if (index != chosen) {
      flow.add(
          1, [this, &page, &match, key = keys[index], confirm](int y) { drawClosedLine(page, y, match, key, confirm); },
          true);
      continue;
    }
    const bool underHeading = index == 0 || index == toConfirm;
    const int whyRows = confirm ? max(1, static_cast<int>(whyToConfirm(match).size())) : 0;
    const int height = confirm ? (page.small ? 3 : 5) + whyRows : (page.small ? 2 : 5);
    if (!underHeading) flow.gap(lead);
    flow.cursorInNext(underHeading ? -(lead + 1) : 0, height - 1);
    flow.add(height, [this, &page, &match, height, confirm](int y) {
      page.opened(y, height);
      if (confirm) drawLineToConfirm(page, y, height, match);
      else drawLineToChoose(page, y, height, match);
    });
    flow.gap(confirm && index + 1 == toConfirm ? 0 : lead);
  }
}

void App::drawClosedLine(look::PageCanvas& page, int y, const BomMatch& match, const string& key, bool confirm) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto& line = projects_.analysis.lines[match.lineIndex];
  const string id = "line." + key;
  if (canvas.hovered(id)) canvas.fill(page.left, y, look::kColumnWidth, 1, Ink::Panel);
  lineHead(page, y, line);
  canvas.put(page.text + 25, y, look::fit(joinedDesignators(line.designators), confirm ? 8 : 48), Ink::Muted);
  if (confirm && match.chosenCandidate() != nullptr) {
    const auto* item = store_.findById(match.chosenItemId());
    canvas.put(page.text + 34, y, "You have", Ink::Muted);
    if (item != nullptr)
      canvas.put(page.text + 43, y, look::fit(shortWords(look::partFacts(*item), 24), 24), Ink::Second);
  }
  page.pieces(y, match.needed, Ink::Text);
  canvas.click(page.left, y, look::kColumnWidth, 1, id, [self, key] {
    self->ui_.lineKey = key;
    self->ui_.candidateId.clear();
    self->dirty_ = true;
  });
}

void App::drawLineToChoose(look::PageCanvas& page, int y, int height, const BomMatch& match) const {
  const auto& line = projects_.analysis.lines[match.lineIndex];
  const int lead = page.small ? 0 : 1;
  lineHead(page, y + lead, line);
  page.canvas.put(page.text + 25, y + lead, look::fit(joinedDesignators(line.designators), 48));
  page.pieces(y + lead, match.needed, Ink::Text);
  page.buttons(page.text + 11, y + height - 1 - lead,
               {{"Choose a part to buy", "Enter", look::ButtonKind::Main}, {"I have this one", "i"}, {"Later", "s"}});
}

// Why this line asks about the part that is shown, in rows that fit below it.
vector<string> App::whyToConfirm(const BomMatch& match) const {
  if (match.candidates.empty()) return {};
  const auto& candidate = match.candidates[candidateAt(match)];
  const auto* item = store_.findById(candidate.itemId);
  if (item == nullptr) return {};
  auto why = whyAsk(match, projects_.analysis.lines[match.lineIndex], candidate, look::partFacts(*item), *item);
  if (item->quantity < match.needed) {
    if (!why.empty()) why += ". ";
    why += "The board needs " + to_string(match.needed);
  }
  return wrapText(why, 76);
}

void App::drawLineToConfirm(look::PageCanvas& page, int y, int height, const BomMatch& match) const {
  auto& canvas = page.canvas;
  const auto& line = projects_.analysis.lines[match.lineIndex];
  const int lead = page.small ? 0 : 1;
  const int first = y + lead;
  const int last = y + height - 1 - lead;
  lineHead(page, first, line);
  canvas.put(page.text + 25, first, look::fit(joinedDesignators(line.designators), 8), Ink::Muted);
  const auto at = candidateAt(match);
  const auto* item = match.candidates.empty() ? nullptr : store_.findById(match.candidates[at].itemId);
  if (item != nullptr) {
    const auto facts = look::partFacts(*item);
    canvas.put(page.text + 34, first, "You have", Ink::Muted);
    canvas.put(page.text + 43, first, look::fit(shortWords(facts, 15), 15), Ink::Text, true);
    canvas.put(page.text + 59, first, look::fitPlace(look::placeText(*item, store_.racks()), 18));
    page.pieces(first, item->quantity, item->quantity < match.needed ? Ink::Warn : Ink::Text, false);
    const auto ink = match.candidates[at].ratings == RatingFit::Fits ? Ink::Muted : Ink::Warn;
    int row = first;
    for (const auto& words : whyToConfirm(match)) {
      ++row;
      if (ink == Ink::Warn) putBoldValues(canvas, page.text + 11, row, words, ink);
      else canvas.put(page.text + 11, row, words, ink);
    }
  }
  const int end = page.buttons(page.text + 11, last,
                               {{"Use it", "Enter", look::ButtonKind::Main}, {"No", "x"}, {"Later", "s"}});
  if (match.candidates.size() > 1) {
    const auto which = to_string(at + 1) + " of " + to_string(match.candidates.size());
    canvas.putRight(page.right, last, which, Ink::Muted);
    canvas.put(end + 4, last, "Left/Right", Ink::Accent, true);
    canvas.put(end + 15, last, "see another one", Ink::Muted);
  }
}

// By a scan or a store, while a project is open. The other steps keep their rows until they end, so nothing moves
// under the user's cursor.
void App::stockHasChanged() {
  if (page_ != Page::Projects || !projects_.analysisValid) return;
  if (projects_.view == BomView::Overview || projects_.view == BomView::Lines) refreshBomAnalysis();
  if (projects_.view == BomView::Receive) refreshWaitingOrders();
}

void App::handleProjectsKey(const KeyEvent& key) {
  if (buyingPage()) {
    handleBuyingKey(key);
    return;
  }
  if (projects_.analysisValid && projects_.view == BomView::Build) {
    handleCollectKey(key);
    return;
  }
  if (projects_.analysisValid && projects_.view == BomView::Overview && activeBomProject() != nullptr) {
    handleProjectKey(key);
    return;
  }
  const auto order = projectOrder();
  if (!order.empty() && find(order.begin(), order.end(), projects_.projectSelection) == order.end())
    projects_.projectSelection = order.front();
  if (key.type == KeyType::Up || key.type == KeyType::Down) {
    const auto at = find(order.begin(), order.end(), projects_.projectSelection);
    if (at == order.end()) return;
    if (key.type == KeyType::Down && at + 1 != order.end()) projects_.projectSelection = *(at + 1);
    if (key.type == KeyType::Up && at != order.begin()) projects_.projectSelection = *(at - 1);
  } else if (key.type == KeyType::Enter && !order.empty()) {
    ui_.lineKey.clear();
    ui_.candidateId.clear();
    ui_.projectScroll = 0;
    openSelectedBomProject();
  } else if (key.type == KeyType::Escape) {
    ui_.projectQuery.clear();
  } else if (key.type == KeyType::Character) {
    if ((key.ch == 'c' || key.ch == 'C') && !order.empty()) {
      openSelectedBomProject();
      // One that can't be read isn't opened, and the project from before still is.
      if (projects_.view == BomView::Overview) beginCollect();
    } else if (key.ch == 'n' || key.ch == 'N') {
      beginCsvImport();
    }
  }
}

void App::handleProjectKey(const KeyEvent& key) {
  const auto open = openLines();
  const auto found = find(open.begin(), open.end(), ui_.lineKey);
  const size_t at = found == open.end() ? 0 : static_cast<size_t>(found - open.begin());
  const auto lineKey = open.empty() ? string() : open[at];
  const bool confirming = !open.empty() && at < static_cast<size_t>(projects_.progress.toConfirm);
  const auto go = [&](size_t to) {
    ui_.lineKey = open[to];
    ui_.candidateId.clear();
  };
  switch (key.type) {
    case KeyType::Up:
      if (at > 0) go(at - 1);
      return;
    case KeyType::Down:
      if (at + 1 < open.size()) go(at + 1);
      return;
    case KeyType::Left:
    case KeyType::Right: {
      const auto match = confirming ? bomMatchIndex(lineKey) : string::npos;
      if (match == string::npos) return;
      const auto& candidates = projects_.analysis.matches[match].candidates;
      const auto count = candidates.size();
      if (count > 0)
        ui_.candidateId =
            candidates[(candidateAt(projects_.analysis.matches[match]) + (key.type == KeyType::Left ? count - 1 : 1)) %
                       count]
                .itemId;
      return;
    }
    case KeyType::Enter:
      if (open.empty()) return;
      if (confirming) answerLine(true);
      else openBomStep(1, lineKey);
      return;
    case KeyType::Escape: projects_.view = BomView::List; return;
    default: break;
  }
  if (key.type != KeyType::Character) return;
  switch (key.ch) {
    case 'n':
    case 'N': beginCsvImport(); return;
    case 'x':
    case 'X':
      if (confirming) answerLine(false);
      return;
    case 's':
    case 'S':
      if (!open.empty()) go((at + 1) % open.size());
      return;
    case 'i':
    case 'I':
      if (!open.empty() && !confirming) beginOwnPart(lineKey);
      return;
    case 'c':
    case 'C': beginCollect(); return;
    case 'o':
    case 'O':
      if (projects_.progress.chosen > 0) openBomStep(2);
      else setMessage("Choose a part to buy first", 4);
      return;
    case 'r':
    case 'R':
      if (projects_.progress.ordered > 0) openBomStep(3);
      return;
    case '+':
    case '=': adjustBomBoards(1); return;
    case '-': adjustBomBoards(-1); return;
    default: return;
  }
}

void App::answerLine(bool useIt) {
  const auto open = openLines();
  if (open.empty()) return;
  const auto found = find(open.begin(), open.end(), ui_.lineKey);
  const size_t at = found == open.end() ? 0 : static_cast<size_t>(found - open.begin());
  const auto& key = open[at];
  const auto index = bomMatchIndex(key);
  if (index == string::npos) return;
  const auto& match = projects_.analysis.matches[index];
  if (match.candidates.empty()) return;
  const auto candidate = candidateAt(match);
  const auto line = projects_.analysis.lines[match.lineIndex].designation;
  const auto* item = store_.findById(match.candidates[candidate].itemId);
  const auto facts = item == nullptr ? look::PartFacts{} : look::partFacts(*item);
  const auto name = facts.measured || facts.number.empty() ? facts.name() : look::shortNumber(facts.number, 16);

  openBomStep(0, key);
  projects_.confirmSelection = candidate;
  if (useIt) useBomConfirmCandidate();
  else refuseBomCandidate();
  openBomOverview();
  // After a no the line stays while it still has a part to ask about.
  const auto left = bomMatchIndex(key);
  const bool another = !useIt && left != string::npos && projects_.analysis.matches[left].needsConfirmation();
  ui_.lineKey = another ? key : at + 1 < open.size() ? open[at + 1] : open.front();
  ui_.candidateId.clear();
  if (messageSeverity_ == UiMessageSeverity::Error) return;
  if (useIt) sayDone(name + " is used for " + line, false);
  else sayDone(another ? string("Here's another part that could fit") : line + " is a part to buy now", false);
}

void App::beginCollect() {
  ui_.collectStop.reset();
  beginBomBuild();
}

pair<int, int> App::slotOfStop(size_t stop) const {
  if (ui_.collectStop == stop) return ui_.collectSlot;
  const auto plan = bomPickPlan();
  if (stop < plan.stops.size() && !plan.stops[stop].picks.empty()) {
    if (const auto first = look::slotAt(plan.stops[stop].picks.front().slot)) return *first;
  }
  return {0, 0};
}

void App::drawCollect(look::PageCanvas& page, look::FrameText& about) const {
  const auto* project = activeBomProject();
  const auto plan = bomPickPlan();
  about.text = "Collecting for " + (project == nullptr ? string("this board") : project->name);
  about.searchable = false;
  if (plan.stops.empty()) {
    about.keys = {{"Esc", "back"}};
    page.canvas.put(page.text, page.top + 1, "There is nothing to collect any more.", Ink::Text, true);
    return;
  }
  const auto index = min(projects_.buildStep, plan.stops.size() - 1);
  const auto& stop = plan.stops[index];
  const bool inRack = !stop.rackId.empty();
  const auto racks = count_if(plan.stops.begin(), plan.stops.end(),
                              [](const BomPickStop& each) { return !each.rackId.empty(); });
  about.note = (inRack ? "Rack " + to_string(index + 1) + " of " + to_string(racks) : string("Last stop")) + ", take " +
               voiceCount(stop.pieces(), "piece", "pieces");
  about.keys = {{"Enter", inRack ? "rack done" : "done"}};
  if (inRack) about.keys.push_back({"Arrows", "look at a slot"});
  if (index > 0) about.keys.push_back({"Bksp", "back"});
  about.keys.push_back({"Esc", "stop"});

  if (inRack) drawRackStop(page, plan, index);
  else drawLooseStop(page, stop, index + 1 == plan.stops.size());
}

// The parts that aren't in a rack.
void App::drawLooseStop(look::PageCanvas& page, const BomPickStop& stop, bool last) const {
  page.heading(page.top, "Not in a rack", parts(static_cast<int>(stop.picks.size())));
  look::Flow flow;
  for (const auto& pick : stop.picks) {
    flow.add(page.small ? 1 : 2, [this, &page, &pick](int y) {
      const auto facts = factsOf(pick.itemId, pick.designation);
      const auto* item = store_.findById(pick.itemId);
      page.canvas.put(page.text, y, look::fit(facts.value, 10), Ink::Text, true);
      page.canvas.put(page.text + 11, y, look::fit(trim(facts.type + "  " + facts.package + "  " + facts.rating), 44),
                      Ink::Second);
      page.canvas.put(page.text + 57, y,
                      item == nullptr ? string() : look::fitPlace(look::placeText(*item, store_.racks()), 18),
                      Ink::Second);
      page.canvas.putRight(page.right, y, "Take " + to_string(pick.quantity), Ink::Accent, true);
    });
  }
  int scroll = 0;
  flow.draw(page, page.top + 2, page.bottom - 3, scroll);
  page.buttonsRight(page.bottom - 1, {{last ? "All collected" : "Done", "Enter", look::ButtonKind::Main}});
}

void App::drawRackStop(look::PageCanvas& page, const BomPickPlan& plan, size_t index) const {
  auto* self = const_cast<App*>(this);
  const auto& stop = plan.stops[index];
  auto stores = storeFaces(false);
  const auto racks = sortedRackIndices();
  size_t active = 0;
  for (size_t position = 0; position < racks.size() && position < stores.size(); ++position) {
    const auto& rackId = store_.racks()[racks[position]].id;
    if (rackId == stop.rackId) active = position;
    for (const auto& each : plan.stops) {
      if (each.rackId != rackId) continue;
      stores[position].extra = to_string(each.pieces());
      for (const auto& pick : each.picks) {
        if (const auto slot = look::slotAt(pick.slot)) stores[position].lit.insert(*slot);
      }
    }
  }
  map<SlotAt, int> takes;
  for (const auto& pick : stop.picks) {
    if (const auto slot = look::slotAt(pick.slot)) takes[*slot] += pick.quantity;
  }
  auto& store = stores[active];
  for (const auto& [slot, count] : takes) store.slots[slot].instead = "Take " + to_string(count);
  const SlotAt here = slotOfStop(index);

  look::storeLine(page, page.top, stores, active, [self, plan, racks](size_t rack) {
    if (rack >= racks.size()) return;
    for (size_t each = 0; each < plan.stops.size(); ++each) {
      if (plan.stops[each].rackId == self->store_.racks()[racks[rack]].id) self->projects_.buildStep = each;
    }
    self->ui_.collectStop.reset();
    self->dirty_ = true;
  });
  look::slotGrid(page, page.top + (page.small ? 1 : 5), store, here, true, [self, index](SlotAt slot) {
    self->ui_.collectSlot = std::move(slot);
    self->ui_.collectStop = index;
    self->dirty_ = true;
  });
  const auto take = takes.find(here);
  drawSlotToCollect(page, stop, here, take == takes.end() ? 0 : take->second);
}

// `take` is how many the board needs from this slot, or 0.
void App::drawSlotToCollect(look::PageCanvas& page, const BomPickStop& stop, const SlotAt& slot, int take) const {
  auto& canvas = page.canvas;
  const int y = look::openSlotStrip(page);
  const int at = page.text + 4;
  canvas.put(page.text, y, look::slotName(slot), Ink::Accent, true);
  if (const auto* item = itemAtRackSlot(store_, stop.rackId, look::slotName(slot))) {
    const auto facts = factsOf(item->id, item->partName);
    const auto words = trim(facts.name() + "  " + facts.rating);
    string below = "You don't need this one.";
    if (take > 0) {
      below.clear();
      for (const auto& pick : stop.picks) {
        if (look::slotAt(pick.slot) == slot) below += (below.empty() ? "" : " ") + joinedDesignators(pick.designators);
      }
    }
    // A part in several slots has only its share in each of them.
    int there = item->quantity;
    const auto held = heldSlots(*item);
    for (size_t index = 0; index < held.size(); ++index) {
      if (held[index].rackId != stop.rackId || held[index].slot != look::slotName(slot)) continue;
      there = piecesInSlot(*item, index);
      // What this tube doesn't cover comes from the ones before it.
      string rest;
      int missing = take - there;
      for (size_t earlier = index; earlier > 0 && missing > 0; --earlier) {
        const int from = min(missing, piecesInSlot(*item, earlier - 1));
        rest += "Then " + to_string(from) + " from " + rackLocationAt(*item, store_.racks(), earlier - 1) + ", ";
        missing -= from;
      }
      below = rest + below;
    }
    canvas.put(at, y, look::fit(take > 0 ? "Take " + to_string(take) + " of " + words : words, 66), Ink::Text, true);
    canvas.putRight(page.right, y, to_string(there) + " pcs there", Ink::Muted);
    canvas.put(at, y + 1, look::fit(below, 64), Ink::Muted);
  } else {
    canvas.put(at, y, "Empty slot", Ink::Text, true);
  }
  page.buttonsRight(y + 1, {{"Rack done", "Enter", look::ButtonKind::Main}});
}

void App::drawCollected(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto* project = activeBomProject();
  const auto plan = bomPickPlan();
  vector<const BomPick*> picks;
  int pieces = 0;
  for (const auto& stop : plan.stops) {
    for (const auto& pick : stop.picks) {
      picks.push_back(&pick);
      pieces += bomPickTaken(pick);
    }
  }
  about.text = "Collecting for " + (project == nullptr ? string("this board") : project->name);
  about.searchable = false;
  about.note = "Everything collected";
  about.keys = {{"y", "yes"},     {"x", "no"},    {"Up/Down", "choose"}, {"+ -", "change the number"},
                {"Bksp", "back"}, {"Esc", "stop"}};

  const int lead = page.small ? 0 : 1;
  // A second board is collected the same way as the first, so say when the parts were taken out last.
  const auto last = project == nullptr ? nullopt : lastCollectedFor(inventoryCommits_, project->id);
  const bool built = last.has_value();
  const int height = 4 + lead * 2 + (built ? 1 : 0);
  page.opened(page.top, height, built ? Ink::Warn : Ink::Accent);
  canvas.put(page.text, page.top + lead, "Take these " + voiceCount(pieces, "piece", "pieces") + " out of your stock?",
             Ink::Text, true);
  canvas.put(page.text, page.top + lead + 1, "If you took fewer of something, change its number below.", Ink::Muted);
  if (built) {
    const auto day = dayText(*last);
    canvas.put(page.text, page.top + lead + 2,
               "You already collected this board " + (day == "Today" ? string("today") : "on " + day) + ".", Ink::Warn);
  }
  page.buttons(page.text, page.top + lead + 3 + (built ? 1 : 0),
               {{"Yes, take them out", "y", look::ButtonKind::Main}, {"No, leave my stock", "x"}});

  // Two lines of a board can use the same part, so its count goes down in steps.
  map<string, int> left;
  const auto cursor = picks.empty() ? 0 : min(projects_.finishSelection, picks.size() - 1);
  look::Flow flow;
  for (size_t index = 0; index < picks.size(); ++index) {
    const auto& pick = *picks[index];
    const auto* item = store_.findById(pick.itemId);
    const int taken = bomPickTaken(pick);
    const int before = left.count(pick.itemId) != 0 ? left[pick.itemId] : item == nullptr ? 0 : item->quantity;
    left[pick.itemId] = before - taken;
    if (index == cursor) flow.cursorInNext(0, 0);
    flow.add(1, [this, self, &page, &pick, item, taken, before, index, cursor](int y) {
      auto& grid = page.canvas;
      const string id = "pick." + to_string(index);
      if (index == cursor || grid.hovered(id)) grid.fill(page.left, y, look::kColumnWidth, 1, Ink::Panel);
      if (index == cursor) grid.fill(page.left, y, 1, 1, Ink::Accent);
      const auto facts = factsOf(pick.itemId, pick.designation);
      grid.put(page.text, y, look::fit(facts.value, 10), Ink::Text, true);
      grid.put(page.text + 11, y, look::fit(trim(facts.package + "  " + facts.rating), 26), Ink::Second);
      grid.put(page.text + 39, y,
               item == nullptr ? string() : look::fitPlace(look::placeText(*item, store_.racks()), 18), Ink::Second);
      grid.put(page.text + 59, y, to_string(before) + " to " + to_string(before - taken), Ink::Muted);
      page.pieces(y, taken, taken < pick.needed ? Ink::Warn : Ink::Text);
      grid.click(page.left, y, look::kColumnWidth, 1, id, [self, index] {
        self->projects_.finishSelection = index;
        self->dirty_ = true;
      });
    });
  }
  int scroll = 0;
  flow.draw(page, page.top + height + 1, page.bottom, scroll);
}

void App::handleCollectKey(const KeyEvent& key) {
  const auto plan = bomPickPlan();
  if (key.type == KeyType::Escape || plan.stops.empty()) {
    projects_.deductPrompt = false;
    projects_.buildStep = 0;
    openBomOverview();
    sayDone("Stopped, nothing was taken out", false);
    return;
  }
  if (key.type == KeyType::Backspace) {
    ui_.collectStop.reset();
    if (projects_.buildStep > 0 || projects_.deductPrompt) advanceBomBuild(-1);
    return;
  }
  if (projects_.deductPrompt) {
    size_t count = 0;
    for (const auto& stop : plan.stops) count += stop.picks.size();
    if (key.type == KeyType::Up && projects_.finishSelection > 0) --projects_.finishSelection;
    if (key.type == KeyType::Down && projects_.finishSelection + 1 < count) ++projects_.finishSelection;
    if (key.type != KeyType::Character) return;
    if (key.ch == '+' || key.ch == '=') adjustBomPickTaken(1);
    if (key.ch == '-') adjustBomPickTaken(-1);
    if (key.ch == 'y' || key.ch == 'Y') {
      int pieces = 0;
      for (const auto& stop : plan.stops) {
        for (const auto& pick : stop.picks) pieces += bomPickTaken(pick);
      }
      const auto newest = inventoryCommits_.empty() ? string() : inventoryCommits_.front().id;
      finishBomBuild(true);
      if (!inventoryCommits_.empty() && inventoryCommits_.front().id != newest) {
        const auto left = messageSeverity_ == UiMessageSeverity::Warning ? message_ : string();
        sayDone("Took " + voiceCount(pieces, "piece", "pieces") + " out");
        if (!left.empty()) setMessage(left, 8, UiMessageSeverity::Warning);
      }
    }
    if (key.ch == 'x' || key.ch == 'X') {
      finishBomBuild(false);
      sayDone("Your stock stays as it was", false);
    }
    return;
  }
  const auto stop = min(projects_.buildStep, plan.stops.size() - 1);
  if (key.type == KeyType::Enter) {
    ui_.collectStop.reset();
    advanceBomBuild(1);
    return;
  }
  int across = 0;
  int down = 0;
  if (key.type == KeyType::Left) across = -1;
  else if (key.type == KeyType::Right) across = 1;
  else if (key.type == KeyType::Up) down = -1;
  else if (key.type == KeyType::Down) down = 1;
  else return;
  const auto& racks = store_.racks();
  const auto rack = find_if(racks.begin(), racks.end(),
                            [&](const InventatoryRack& each) { return each.id == plan.stops[stop].rackId; });
  if (rack == racks.end()) return;
  auto slot = slotOfStop(stop);
  slot.first = clamp(slot.first + across, 0, max(0, storageGridRows(*rack) - 1));
  slot.second = clamp(slot.second + down, 0, max(0, storageGridColumns(*rack) - 1));
  ui_.collectSlot = std::move(slot);
  ui_.collectStop = stop;
}

}  // namespace inventatory
