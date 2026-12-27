// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The Projects page: what a board still needs, what to decide next, and collecting the parts from the racks.

#include "App.h"

#include "core/parts/DecimalParse.h"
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
string shortWords(const look::PartFacts& facts) {
  if (!facts.measured) return look::shortNumber(facts.number.empty() ? facts.value : facts.number, 15);
  return trim(trim(facts.value + " " + firstWord(facts.rating)) + " " + facts.package);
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

optional<SlotAt> slotAt(const string& slot) {
  if (!isValidRackSlot(slot)) return nullopt;
  return SlotAt{slot[0] - 'A', atoi(slot.c_str() + 1) - 1};
}

string whyAsk(const BomMatch& match, const BomLine& line, const BomMatchCandidate& candidate, const look::PartFacts& facts) {
  ValueKind kind = ValueKind::None;
  const auto wanted = parseElectricalValue(line.designation, kind);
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
    case BomCheckReason::None: break;
  }
  return {};
}

}  // namespace

const NewLook::ProjectFacts& App::lookProjectFacts(const BomProject& project) const {
  size_t stamp = 0;
  const hash<string> hashed;
  const auto mix = [&](const string& text) { stamp ^= hashed(text) + 0x9e3779b9U + (stamp << 6U) + (stamp >> 2U); };
  for (const auto& each : bomProjects_) {
    mix(each.id + to_string(each.boards));
    for (const auto& [key, value] : each.overrides) mix(key + value);
    for (const auto& [key, value] : each.enrichment) mix(key + value);
  }
  const auto now = lookStamp() + "|" + to_string(stamp);
  if (look_.projectsFor != now) {
    look_.projectsFor = now;
    look_.projects.clear();
  }
  const auto known = look_.projects.find(project.id);
  if (known != look_.projects.end()) return known->second;
  auto& facts = look_.projects[project.id];
  const auto file = parseBomText(project.bomText, project.name);
  if (!file.ok) return facts;
  const auto analysis = analyzeBom(file, store_.items(), project.boards, project.overrides);
  facts.progress = bomProjectProgress(analysis, project.enrichment, store_);
  for (const auto& match : analysis.matches) {
    if (match.confirmed) facts.itemIds.insert(match.chosenItemId());
  }
  return facts;
}

vector<size_t> App::lookProjectOrder() const {
  const auto query = trim(look_.projectQuery);
  vector<size_t> order;
  for (size_t index = 0; index < bomProjects_.size(); ++index) {
    if (query.empty() || containsInsensitive(bomProjects_[index].name, query)) order.push_back(index);
  }
  return order;
}

vector<string> App::lookOpenLines() const {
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

void App::drawLookProjects(look::PageCanvas& page, look::FrameText& about) const {
  if (lookBuyingPage() || (look_.mode == NewLook::Mode::Buying && look_.buying.asking == NewLook::Buying::Asking::Own)) {
    drawLookBuying(page, about);
    return;
  }
  if (projects_.analysisValid && projects_.view == BomView::Build) {
    if (projects_.deductPrompt) drawLookCollected(page, about);
    else drawLookCollect(page, about);
    return;
  }
  if (projects_.analysisValid && projects_.view == BomView::Overview && activeBomProject() != nullptr) {
    drawLookProject(page, about);
    return;
  }

  auto* self = const_cast<App*>(this);
  const auto order = lookProjectOrder();
  about.text = look_.projectQuery;
  about.hint = "Search a project";
  about.typing = look_.mode == NewLook::Mode::Typing;
  about.note = voiceCount(static_cast<int>(order.size()), "project", "projects");
  if (about.typing) {
    about.keys = {{"Enter", "done"}, {"Up/Down", "choose"}, {"Esc", "clear"}};
  } else if (order.empty()) {
    about.keys = {{"n", "add a project"}, {"Space", "all actions"}};
  } else {
    about.keys = {{"Up/Down", "choose"}, {"Enter", "open"}, {"c", "collect"}, {"n", "add a project"}, {"/", "search"}, {"Space", "all actions"}};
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
  for (size_t position = 0; position < order.size(); ++position) {
    const auto index = order[position];
    const auto& project = bomProjects_[index];
    const auto& facts = lookProjectFacts(project);
    if (index == projects_.projectSelection || (find(order.begin(), order.end(), projects_.projectSelection) == order.end() && position == 0)) {
      const int height = page.small ? 7 : 10;
      flow.cursorInNext(0, height - 1);
      flow.add(height, [&page, &project, &facts, height, lead](int y) {
        page.opened(y, height);
        const int first = y + lead;
        page.canvas.put(page.text, first, look::fit(project.name, 60), Ink::Text, true);
        page.canvas.putRight(page.right, first, voiceCount(project.boards, "board", "boards") + ", " + parts(facts.progress.lines), Ink::Text);
        look::projectBar(page, first + 2 - (page.small ? 1 : 0), barParts(facts.progress));
        const int next = page.small ? y + 4 : y + 6;
        page.canvas.put(page.text, next, "Next", Ink::Muted);
        page.canvas.put(page.text + 6, next, nextStep(facts.progress));
        page.buttons(page.text, page.small ? y + 6 : y + 8, {{"Open", "Enter", look::ButtonKind::Main}, {"Collect what you have", "c"}});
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
        self->dirty_ = true;
      });
    });
    flow.gap(1);
  }
  flow.draw(page, page.top, page.bottom, look_.projectScroll);
}

void App::drawLookProject(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto& project = *activeBomProject();
  const auto& analysis = projects_.analysis;
  const auto& progress = projects_.progress;
  const auto open = lookOpenLines();
  const auto chosenKey = find(open.begin(), open.end(), look_.lineKey) != open.end() ? look_.lineKey : open.empty() ? string() : open.front();
  const auto confirmCount = static_cast<size_t>(progress.toConfirm);
  const bool confirming = !open.empty() && find(open.begin(), open.end(), chosenKey) - open.begin() < static_cast<ptrdiff_t>(confirmCount);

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

  struct Foot {
    string title;
    string words;
    string price;
    string key;
    string action;
  };
  vector<Foot> feet;
  if (progress.chosen > 0) feet.push_back({"Chosen", parts(progress.chosen) + " to order", projects_.orderCost, "o", "order"});
  if (progress.ordered > 0) feet.push_back({"On the way", parts(progress.ordered) + " ordered", {}, "r", "receive"});
  if (progress.inStock > 0) {
    const auto plan = bomPickPlan();
    const auto racks = count_if(plan.stops.begin(), plan.stops.end(), [](const BomPickStop& stop) { return !stop.rackId.empty(); });
    feet.push_back({"In stock", parts(progress.inStock) + (racks > 0 ? " in " + voiceCount(static_cast<int>(racks), "rack", "racks") : string()), {}, "c", "collect"});
  }
  const int lastFoot = page.canvas.height() - (page.small ? 4 : 7);
  const int firstFoot = lastFoot - 2 * (static_cast<int>(feet.size()) - 1);
  for (size_t index = 0; index < feet.size(); ++index) {
    const auto& foot = feet[index];
    const int row = firstFoot + static_cast<int>(index) * 2;
    canvas.put(page.text, row, foot.title, Ink::Text, true);
    canvas.put(page.text + 11, row, foot.words, Ink::Muted);
    canvas.put(page.text + 59, row, look::fit(foot.price, 14));
    const auto words = foot.key + "  " + foot.action;
    canvas.putRight(page.right, row, words, Ink::Accent);
    canvas.click(page.left, row, look::kColumnWidth, 1, "foot." + foot.key, [self, key = foot.key] { self->lookPress(key); });
  }

  const int flowTop = page.top + (page.small ? 3 : 4);
  const int flowBottom = (feet.empty() ? lastFoot : firstFoot) - 4;
  if (open.empty()) {
    canvas.put(page.text, flowTop, progress.chosen > 0 ? "Every missing part is chosen, so you can order them." :
                                   progress.ordered > 0 ? "The missing parts are ordered." : "You have every part for this board.", Ink::Text, true);
    return;
  }

  const int lead = page.small ? 0 : 1;
  look::Flow flow;
  const auto heading = [&](const string& words, int count, Ink ink) {
    flow.addHeading(lead, [&page, words, count, ink](int y) {
      page.canvas.put(page.text, y, words, Ink::Text, true);
      page.canvas.putRight(page.right, y, to_string(count), ink, true);
    });
  };
  const auto lineRow = [&page](int y, const BomLine& line) {
    page.canvas.put(page.text, y, look::shortNumber(line.designation, 10), Ink::Text, true);
    page.canvas.put(page.text + 11, y, look::shortNumber(packageFromFootprint(line.footprint), 13), Ink::Second);
  };
  for (size_t index = 0; index < open.size(); ++index) {
    const auto& key = open[index];
    const auto matchIndex = bomMatchIndex(key);
    if (matchIndex == string::npos) continue;
    const auto& match = analysis.matches[matchIndex];
    const auto& line = analysis.lines[match.lineIndex];
    const bool toConfirm = index < confirmCount;
    const bool here = key == chosenKey;
    const int above = index == 0 || index == confirmCount ? lead + 1 : 0;
    if (index == 0 && toConfirm) heading("To confirm", progress.toConfirm, Ink::Warn);
    if (index == confirmCount) {
      if (index > 0) flow.gap(page.small ? 1 : 2);
      heading("To choose", progress.toChoose, Ink::Text);
    }
    const string id = "line." + key;
    const auto choose = [self, key] {
      self->look_.lineKey = key;
      self->look_.candidate = 0;
      self->dirty_ = true;
    };
    if (!here) {
      flow.add(1, [this, &page, &match, &line, toConfirm, lineRow, id, choose](int y) {
        auto& grid = page.canvas;
        if (grid.hovered(id)) grid.fill(page.left, y, look::kColumnWidth, 1, Ink::Panel);
        lineRow(y, line);
        grid.put(page.text + 25, y, look::fit(joinedDesignators(line.designators), toConfirm ? 8 : 48), Ink::Muted);
        if (toConfirm && match.chosenCandidate() != nullptr) {
          const auto* item = store_.findById(match.chosenItemId());
          grid.put(page.text + 34, y, "You have", Ink::Muted);
          if (item != nullptr) grid.put(page.text + 43, y, look::fit(shortWords(look::partFacts(*item)), 24), Ink::Second);
        }
        page.pieces(y, match.needed, Ink::Text);
        grid.click(page.left, y, look::kColumnWidth, 1, id, choose);
      }, true);
      continue;
    }
    if (!toConfirm) {
      if (above == 0) flow.gap(lead);
      const int height = lead * 2 + (page.small ? 2 : 3);
      flow.cursorInNext(-above, height - 1);
      flow.add(height, [&page, &match, &line, lineRow, height, lead](int y) {
        page.opened(y, height);
        lineRow(y + lead, line);
        page.canvas.put(page.text + 25, y + lead, look::fit(joinedDesignators(line.designators), 48));
        page.pieces(y + lead, match.needed, Ink::Text);
        page.buttons(page.text + 11, y + height - 1 - lead, {{"Choose a part to buy", "Enter", look::ButtonKind::Main}, {"I have this one", "i"}, {"Later", "s"}});
      });
      flow.gap(lead);
      continue;
    }
    const int height = page.small ? 4 : 6;
    if (above == 0) flow.gap(lead);
    flow.cursorInNext(-above, height - 1);
    flow.add(height, [this, &page, &match, &line, lineRow, height, lead](int y) {
      auto& grid = page.canvas;
      page.opened(y, height);
      const int first = y + lead;
      lineRow(first, line);
      grid.put(page.text + 25, first, look::fit(joinedDesignators(line.designators), 8), Ink::Muted);
      const auto candidateAt = min(look_.candidate, match.candidates.empty() ? 0 : match.candidates.size() - 1);
      const auto* item = match.candidates.empty() ? nullptr : store_.findById(match.candidates[candidateAt].itemId);
      if (item != nullptr) {
        const auto facts = look::partFacts(*item);
        grid.put(page.text + 34, first, "You have", Ink::Muted);
        grid.put(page.text + 43, first, look::fit(shortWords(facts), 15), Ink::Text, true);
        grid.put(page.text + 59, first, look::fit(look::placeText(*item, store_.racks()), 18));
        page.pieces(first, item->quantity, item->quantity < match.needed ? Ink::Warn : Ink::Text, false);
        auto why = whyAsk(match, line, match.candidates[candidateAt], facts);
        if (item->quantity < match.needed) why += string(why.empty() ? "" : ". ") + "The board needs " + to_string(match.needed);
        grid.put(page.text + 11, first + 1, look::fit(why, 76), Ink::Muted);
      }
      const int last = y + height - 1 - lead;
      const int end = page.buttons(page.text + 11, last, {{"Use it", "Enter", look::ButtonKind::Main}, {"No", "x"}, {"Later", "s"}});
      if (match.candidates.size() > 1) {
        const auto which = to_string(candidateAt + 1) + " of " + to_string(match.candidates.size()) + " that could fit";
        grid.putRight(page.right, last, which, Ink::Muted);
        grid.put(end + 4, last, "Left/Right", Ink::Accent, true);
        grid.put(end + 15, last, "see another one", Ink::Muted);
      }
    });
    flow.gap(index + 1 == confirmCount ? 0 : lead);
  }
  const int below = flow.draw(page, flowTop, flowBottom, look_.projectScroll);
  if (below > 0) canvas.put(page.text, flowBottom + 1, to_string(below) + " more", Ink::Dim);
}

void App::handleLookProjectsKey(const KeyEvent& key) {
  if (lookBuyingPage()) {
    handleLookBuyingKey(key);
    return;
  }
  if (projects_.analysisValid && projects_.view == BomView::Build) {
    handleLookCollectKey(key);
    return;
  }
  if (projects_.analysisValid && projects_.view == BomView::Overview && activeBomProject() != nullptr) {
    handleLookProjectKey(key);
    return;
  }
  const auto order = lookProjectOrder();
  if (!order.empty() && find(order.begin(), order.end(), projects_.projectSelection) == order.end()) projects_.projectSelection = order.front();
  if (key.type == KeyType::Up || key.type == KeyType::Down) {
    const auto at = find(order.begin(), order.end(), projects_.projectSelection);
    if (at == order.end()) return;
    if (key.type == KeyType::Down && at + 1 != order.end()) projects_.projectSelection = *(at + 1);
    if (key.type == KeyType::Up && at != order.begin()) projects_.projectSelection = *(at - 1);
  } else if (key.type == KeyType::Enter && !order.empty()) {
    look_.lineKey.clear();
    look_.candidate = 0;
    look_.projectScroll = 0;
    openSelectedBomProject();
  } else if (key.type == KeyType::Escape) {
    look_.projectQuery.clear();
  } else if (key.type == KeyType::Character) {
    if ((key.ch == 'c' || key.ch == 'C') && !order.empty()) {
      openSelectedBomProject();
      beginLookCollect();
    } else if (key.ch == 'n' || key.ch == 'N') {
      leaveToOldPage([this] { beginCsvImport(); });
    }
  }
}

void App::handleLookProjectKey(const KeyEvent& key) {
  const auto open = lookOpenLines();
  const auto found = find(open.begin(), open.end(), look_.lineKey);
  const size_t at = found == open.end() ? 0 : static_cast<size_t>(found - open.begin());
  const auto lineKey = open.empty() ? string() : open[at];
  const bool confirming = !open.empty() && at < static_cast<size_t>(projects_.progress.toConfirm);
  const auto go = [&](size_t to) {
    look_.lineKey = open[to];
    look_.candidate = 0;
  };
  switch (key.type) {
    case KeyType::Up: if (at > 0) go(at - 1); return;
    case KeyType::Down: if (at + 1 < open.size()) go(at + 1); return;
    case KeyType::Left:
    case KeyType::Right: {
      const auto match = confirming ? bomMatchIndex(lineKey) : string::npos;
      if (match == string::npos) return;
      const auto count = projects_.analysis.matches[match].candidates.size();
      if (count > 0) look_.candidate = (min(look_.candidate, count - 1) + (key.type == KeyType::Left ? count - 1 : 1)) % count;
      return;
    }
    case KeyType::Enter:
      if (open.empty()) return;
      if (confirming) answerLookLine(true);
      else openBomStep(1, lineKey);
      return;
    case KeyType::Escape:
      projects_.view = BomView::List;
      return;
    default:
      break;
  }
  if (key.type != KeyType::Character) return;
  switch (key.ch) {
    case 'x': case 'X': if (confirming) answerLookLine(false); return;
    case 's': case 'S': if (!open.empty()) go((at + 1) % open.size()); return;
    case 'i': case 'I': if (!open.empty() && !confirming) beginLookOwnPart(lineKey); return;
    case 'c': case 'C': beginLookCollect(); return;
    case 'o': case 'O':
      if (projects_.progress.chosen > 0) openBomStep(2);
      else setMessage("Choose a part to buy first", 4);
      return;
    case 'r': case 'R': if (projects_.progress.ordered > 0) openBomStep(3); return;
    case '+': case '=': adjustBomBoards(1); return;
    case '-': adjustBomBoards(-1); return;
    default: return;
  }
}

void App::answerLookLine(bool useIt) {
  const auto open = lookOpenLines();
  if (open.empty()) return;
  const auto found = find(open.begin(), open.end(), look_.lineKey);
  const size_t at = found == open.end() ? 0 : static_cast<size_t>(found - open.begin());
  const auto key = open[at];
  const auto index = bomMatchIndex(key);
  if (index == string::npos) return;
  const auto& match = projects_.analysis.matches[index];
  if (match.candidates.empty()) return;
  const auto candidate = min(look_.candidate, match.candidates.size() - 1);
  const auto line = projects_.analysis.lines[match.lineIndex].designation;
  const auto* item = store_.findById(match.candidates[candidate].itemId);
  const auto facts = item == nullptr ? look::PartFacts{} : look::partFacts(*item);
  const auto name = facts.measured || facts.number.empty() ? facts.name() : look::shortNumber(facts.number, 16);

  openBomStep(0, key);
  projects_.confirmSelection = candidate;
  if (useIt) useBomConfirmCandidate();
  else markBomLineNotInStock();
  // Both go on to the next question on the old page.
  openBomOverview();
  look_.lineKey = at + 1 < open.size() ? open[at + 1] : open.front();
  look_.candidate = 0;
  if (messageSeverity_ == UiMessageSeverity::Error) return;
  lookSaid(useIt ? name + " is used for " + line : line + " is a part to buy now", false);
}

void App::beginLookCollect() {
  look_.collectStop.reset();
  beginBomBuild();
}

pair<int, int> App::lookCollectSlot(size_t stop) const {
  if (look_.collectStop == stop) return look_.collectSlot;
  const auto plan = bomPickPlan();
  if (stop < plan.stops.size() && !plan.stops[stop].picks.empty()) {
    if (const auto first = slotAt(plan.stops[stop].picks.front().slot)) return *first;
  }
  return {0, 0};
}

void App::drawLookCollect(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto* project = activeBomProject();
  const auto plan = bomPickPlan();
  about.text = "Collecting for " + (project == nullptr ? string("this board") : project->name);
  about.searchable = false;
  if (plan.stops.empty()) {
    about.keys = {{"Esc", "back"}};
    canvas.put(page.text, page.top + 1, "There is nothing to collect any more.", Ink::Text, true);
    return;
  }
  const auto stopIndex = min(projects_.buildStep, plan.stops.size() - 1);
  const auto& stop = plan.stops[stopIndex];
  const bool last = stopIndex + 1 == plan.stops.size();
  about.note = (stop.rackId.empty() ? string("Last stop") : "Rack " + to_string(stopIndex + 1) + " of " +
                   to_string(count_if(plan.stops.begin(), plan.stops.end(), [](const BomPickStop& each) { return !each.rackId.empty(); }))) +
               ", take " + voiceCount(stop.pieces(), "piece", "pieces");
  about.keys = {{"Enter", stop.rackId.empty() ? "done" : "rack done"}};
  if (!stop.rackId.empty()) about.keys.push_back({"Arrows", "look at a slot"});
  if (stopIndex > 0) about.keys.push_back({"Bksp", "back"});
  about.keys.push_back({"Esc", "stop"});

  if (stop.rackId.empty()) {
    page.heading(page.top, "Not in a rack", parts(static_cast<int>(stop.picks.size())));
    look::Flow flow;
    for (const auto& pick : stop.picks) {
      flow.add(page.small ? 1 : 2, [this, &page, &pick](int y) {
        const auto facts = lookFactsOf(pick.itemId, pick.designation);
        const auto* item = store_.findById(pick.itemId);
        page.canvas.put(page.text, y, look::fit(facts.value, 10), Ink::Text, true);
        page.canvas.put(page.text + 11, y, look::fit(trim(facts.type + "  " + facts.package + "  " + facts.rating), 44), Ink::Second);
        page.canvas.put(page.text + 57, y, item == nullptr ? string() : look::fit(look::placeText(*item, store_.racks()), 18), Ink::Second);
        page.canvas.putRight(page.right, y, "Take " + to_string(pick.quantity), Ink::Accent, true);
      });
    }
    int scroll = 0;
    flow.draw(page, page.top + 2, page.bottom - 3, scroll);
    page.buttonsRight(page.bottom - 1, {{last ? "All collected" : "Done", "Enter", look::ButtonKind::Main}});
    return;
  }

  auto stores = lookStores(false);
  const auto indices = sortedRackIndices();
  map<SlotAt, int> takes;
  size_t active = 0;
  for (size_t position = 0; position < indices.size() && position < stores.size(); ++position) {
    const auto& rackId = store_.racks()[indices[position]].id;
    if (rackId == stop.rackId) active = position;
    for (const auto& each : plan.stops) {
      if (each.rackId != rackId) continue;
      stores[position].extra = to_string(each.pieces());
      for (const auto& pick : each.picks) {
        if (const auto slot = slotAt(pick.slot)) stores[position].lit.insert(*slot);
      }
    }
  }
  auto& store = stores[active];
  for (const auto& pick : stop.picks) {
    if (const auto slot = slotAt(pick.slot)) takes[*slot] += pick.quantity;
  }
  for (const auto& [slot, count] : takes) store.slots[slot].instead = "Take " + to_string(count);
  const SlotAt here = lookCollectSlot(stopIndex);

  look::storeLine(page, page.top, stores, active, [self, plan, indices](size_t index) {
    if (index >= indices.size()) return;
    for (size_t each = 0; each < plan.stops.size(); ++each) {
      if (plan.stops[each].rackId == self->store_.racks()[indices[index]].id) self->projects_.buildStep = each;
    }
    self->look_.collectStop.reset();
    self->dirty_ = true;
  });
  look::slotGrid(page, page.top + (page.small ? 1 : 5), store, here, true, [self, stopIndex](SlotAt slot) {
    self->look_.collectSlot = slot;
    self->look_.collectStop = stopIndex;
    self->dirty_ = true;
  });

  const int strip = page.top + (page.small ? 22 : 26);
  const int first = page.small ? strip : strip + 1;
  page.opened(strip, page.small ? 2 : 4);
  canvas.put(page.text, first, look::slotName(here), Ink::Accent, true);
  const auto* item = itemAtRackSlot(store_, stop.rackId, look::slotName(here));
  const auto take = takes.find(here);
  if (item == nullptr) {
    canvas.put(page.text + 4, first, "Empty slot", Ink::Text, true);
  } else {
    const auto facts = lookFactsOf(item->id, item->partName);
    const auto words = trim(facts.name() + "  " + facts.rating);
    canvas.put(page.text + 4, first, look::fit(take == takes.end() ? words : "Take " + to_string(take->second) + " of " + words, 66), Ink::Text, true);
    canvas.putRight(page.right, first, to_string(item->quantity) + " pcs there", Ink::Muted);
    string designators;
    for (const auto& pick : stop.picks) {
      if (slotAt(pick.slot) == optional<SlotAt>(here)) designators += (designators.empty() ? "" : " ") + joinedDesignators(pick.designators);
    }
    canvas.put(page.text + 4, first + 1, look::fit(take == takes.end() ? "You don't need this one." : designators, 64), Ink::Muted);
  }
  page.buttonsRight(first + 1, {{"Rack done", "Enter", look::ButtonKind::Main}});
}

void App::drawLookCollected(look::PageCanvas& page, look::FrameText& about) const {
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
  about.keys = {{"y", "yes"}, {"x", "no"}, {"Up/Down", "choose"}, {"+ -", "change the number"}, {"Bksp", "back"}, {"Esc", "stop"}};

  const int lead = page.small ? 0 : 1;
  const int height = 4 + lead * 2;
  page.opened(page.top, height);
  canvas.put(page.text, page.top + lead, "Take these " + voiceCount(pieces, "piece", "pieces") + " out of your stock?", Ink::Text, true);
  canvas.put(page.text, page.top + lead + 1, "If you took fewer of something, change its number below.", Ink::Muted);
  page.buttons(page.text, page.top + lead + 3, {{"Yes, take them out", "y", look::ButtonKind::Main}, {"No, leave my stock", "x"}});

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
      const auto facts = lookFactsOf(pick.itemId, pick.designation);
      grid.put(page.text, y, look::fit(facts.value, 10), Ink::Text, true);
      grid.put(page.text + 11, y, look::fit(trim(facts.package + "  " + facts.rating), 26), Ink::Second);
      grid.put(page.text + 39, y, item == nullptr ? string() : look::fit(look::placeText(*item, store_.racks()), 18), Ink::Second);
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

void App::handleLookCollectKey(const KeyEvent& key) {
  const auto plan = bomPickPlan();
  if (key.type == KeyType::Escape || plan.stops.empty()) {
    projects_.deductPrompt = false;
    projects_.buildStep = 0;
    openBomOverview();
    lookSaid("Stopped, nothing was taken out", false);
    return;
  }
  if (key.type == KeyType::Backspace) {
    look_.collectStop.reset();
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
        lookSaid("Took " + voiceCount(pieces, "piece", "pieces") + " out");
      }
    }
    if (key.ch == 'x' || key.ch == 'X') {
      finishBomBuild(false);
      lookSaid("Your stock stays as it was", false);
    }
    return;
  }
  const auto stop = min(projects_.buildStep, plan.stops.size() - 1);
  if (key.type == KeyType::Enter) {
    look_.collectStop.reset();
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
  const auto rack = find_if(racks.begin(), racks.end(), [&](const InventatoryRack& each) { return each.id == plan.stops[stop].rackId; });
  if (rack == racks.end()) return;
  auto slot = lookCollectSlot(stop);
  slot.first = clamp(slot.first + across, 0, max(0, storageGridRows(*rack) - 1));
  slot.second = clamp(slot.second + down, 0, max(0, storageGridColumns(*rack) - 1));
  look_.collectSlot = slot;
  look_.collectStop = stop;
}

}  // namespace inventatory
