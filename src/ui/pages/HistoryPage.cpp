// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The History page: what happened to the parts, day by day, and going back to an earlier count.

#include "App.h"

#include "core/inventory/VendorProvider.h"
#include "core/text/Voice.h"
#include "app/persistence/HistoryWords.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <ctime>
#include <set>

namespace inventatory {

using namespace std;
using look::Ink;

namespace {

constexpr size_t kMovements = 2000;
// A change and its history entry are written by the same save, but not always in the same second.
constexpr time_t kSameSave = 2;

tm localTime(time_t when) {
  tm local{};
#ifdef _WIN32
  localtime_s(&local, &when);
#else
  localtime_r(&when, &local);
#endif
  return local;
}

int dayNumber(time_t when) {
  const auto local = localTime(when);
  return local.tm_year * 400 + local.tm_yday;
}

string dayText(time_t when) {
  static constexpr const char* kMonths[] = {"January", "February", "March",     "April",   "May",      "June",
                                            "July",    "August",   "September", "October", "November", "December"};
  const auto now = time(nullptr);
  const auto local = localTime(when);
  if (dayNumber(when) == dayNumber(now)) return "Today";
  string text = to_string(local.tm_mday) + " " + kMonths[clamp(local.tm_mon, 0, 11)];
  if (local.tm_year != localTime(now).tm_year) text += " " + to_string(local.tm_year + 1900);
  return text;
}

string clockText(time_t when);

string momentText(time_t when) {
  const auto day = dayText(when);
  return (day == "Today" ? "today" : day) + ", " + clockText(when);
}

string clockText(time_t when) {
  const auto local = localTime(when);
  char text[8]{};
  strftime(text, sizeof(text), "%H:%M", &local);
  return text;
}

}  // namespace

const vector<PageState::Story>& App::partStories() const {
  const auto query = toLower(trim(ui_.historyQuery));
  const auto stamp = contentStamp() + "|" + to_string(inventoryCommits_.size()) + "|" + query;
  auto& stories = ui_.stories;
  if (ui_.historyFor == stamp) return stories;
  ui_.historyFor = stamp;
  stories.clear();
  auto& movements = ui_.movements;
  movements = loadInventoryMovements(inventoryPath_, kMovements);
  // Two changes in the same second come in any order, so put the one that continues the other first.
  for (size_t index = 1; index < movements.size(); ++index) {
    auto& newer = movements[index - 1];
    auto& older = movements[index];
    if (newer.itemId == older.itemId && newer.occurredAt == older.occurredAt &&
        newer.quantityBefore != older.quantityAfter && older.quantityBefore == newer.quantityAfter) {
      swap(newer, older);
    }
  }

  for (size_t index = 0; index < movements.size(); ++index) {
    const auto& movement = movements[index];
    if (!query.empty()) {
      const auto facts = factsOf(movement.itemId, movement.itemName);
      if (!containsInsensitive(facts.value + " " + facts.type + " " + facts.number + " " + movement.itemName + " " +
                                   movementWords(movement),
                               query))
        continue;
    }
    if (!stories.empty() && !stories.back().steps.empty()) {
      const auto& above = movements[stories.back().steps.front()];
      if (above.itemId == movement.itemId && dayNumber(above.occurredAt) == dayNumber(movement.occurredAt)) {
        stories.back().steps.push_back(index);
        continue;
      }
    }
    PageState::Story story;
    story.steps.push_back(index);
    story.when = movement.occurredAt;
    stories.push_back(move(story));
  }
  for (const auto& commit : inventoryCommits_) {
    if (commit.parentId.empty() || (movements.size() == kMovements && commit.timestamp < movements.back().occurredAt))
      continue;
    // A checkpoint can be saved together with a change, and it is still something to go back to.
    const bool counted = !commit.checkpoint &&
                         any_of(movements.begin(), movements.end(), [&](const InventoryMovement& movement) {
                           return movement.source == commit.source && movement.reference == commit.reference &&
                                  abs(movement.occurredAt - commit.timestamp) <= kSameSave;
                         });
    if (counted || (!query.empty() &&
                    !containsInsensitive((commit.checkpoint ? "Checkpoint " : "") + wordsOfCommit(commit.id), query)))
      continue;
    PageState::Story story;
    story.commitId = commit.id;
    story.when = commit.timestamp;
    stories.push_back(move(story));
  }
  stable_sort(stories.begin(), stories.end(),
              [](const PageState::Story& lhs, const PageState::Story& rhs) { return lhs.when > rhs.when; });
  return stories;
}

string App::keyOfStory(const PageState::Story& story) const {
  return story.commitId.empty() ? ui_.movements[story.steps.back()].id : story.commitId;
}

size_t App::storyAt() const {
  const auto& stories = partStories();
  const auto found = find_if(stories.begin(), stories.end(),
                             [&](const PageState::Story& story) { return keyOfStory(story) == ui_.storyKey; });
  return found == stories.end() ? 0 : static_cast<size_t>(found - stories.begin());
}

void App::chooseStory(size_t index) {
  const auto& stories = partStories();
  ui_.storyKey = index < stories.size() ? keyOfStory(stories[index]) : string();
  ui_.storyStep.clear();
}

size_t App::stepAt(const PageState::Story& story) const {
  if (ui_.storyStep == PageState::kBeforeAll) return story.steps.size();
  const auto found = find_if(story.steps.begin(), story.steps.end(),
                             [&](size_t step) { return ui_.movements[step].id == ui_.storyStep; });
  return found == story.steps.end() ? 0 : static_cast<size_t>(found - story.steps.begin());
}

void App::chooseStep(const PageState::Story& story, size_t step) {
  ui_.storyStep = step < story.steps.size() ? ui_.movements[story.steps[step]].id : string(PageState::kBeforeAll);
}

string App::wordsOfCommit(const string& commitId) const {
  const auto known = ui_.commitWords.find(commitId);
  if (known != ui_.commitWords.end()) return known->second;
  InventoryCommitDetail detail;
  string words = "Something changed";
  if (loadInventoryCommit(inventoryPath_, commitId, detail)) {
    words = historyCommitWords(detail);
    set<string> ids;
    for (const auto& change : detail.changes) ids.insert(change.entityId);
    // Every lookup in a store saves one of these.
    for (const auto* ending : {" enrichment", " refresh batch"}) {
      const auto at = words.find(ending);
      if (at == string::npos || at + string(ending).size() != words.size() || ids.empty()) continue;
      const auto what = ids.size() > 1 ? voiceCount(static_cast<int>(ids.size()), "part", "parts")
                                       : factsOf(*ids.begin(), detail.changes.front().label).name();
      words = words.substr(0, at) + " filled in " + what;
    }
    if (words.rfind("Reversed changes from commit", 0) == 0) {
      const auto& earlier = detail.commit.revertedCommitId;
      words = earlier.empty() || earlier == commitId ? "Took back an earlier change"
                                                     : "Took back: " + wordsOfCommit(earlier);
    }
    if (words.rfind("Restored snapshot from commit", 0) == 0) words = "Everything went back to an earlier point";
  }
  ui_.commitWords[commitId] = words;
  return words;
}

const InventoryCommit* App::checkpointOf(const PageState::Story& story) const {
  if (story.commitId.empty()) return nullptr;
  const auto found = find_if(inventoryCommits_.begin(), inventoryCommits_.end(),
                             [&](const InventoryCommit& commit) { return commit.id == story.commitId; });
  return found != inventoryCommits_.end() && found->checkpoint ? &*found : nullptr;
}

void App::beginCheckpoint() {
  openPage(3);
  if (page_ != Page::History) return;  // something there has to be finished first
  ui_.checkpointName.clear();
  ui_.lineChosen = false;
  ui_.storyOpen = false;
  ui_.mode = PageState::Mode::Naming;
}

void App::handleCheckpointKey(const KeyEvent& key) {
  dirty_ = true;
  if (key.type == KeyType::Escape) {
    ui_.mode = PageState::Mode::Browse;
    return;
  }
  if (key.type != KeyType::Enter) {
    handleLine(key, ui_.checkpointName);
    return;
  }
  InventoryCommitDraft draft;
  draft.source = "checkpoint";
  draft.message = trim(ui_.checkpointName);
  draft.checkpoint = true;
  if (draft.message.empty()) {
    setMessage("Type a name first, so you find it again later", 4, UiMessageSeverity::Warning);
    return;
  }
  ui_.mode = PageState::Mode::Browse;
  ui_.historyQuery.clear();
  ui_.storyKey.clear();
  ui_.storyOpen = false;
  if (saveInventoryState(draft)) sayDone("Saved the checkpoint", false);
}

string App::movementWords(const InventoryMovement& movement) const {
  const auto& source = movement.source;
  if (source.empty() || source == "manual") return string("by hand");
  if (source == "scanner") return string("scanner");
  if (source == "stocktake") return string("counted");
  if (source == "import") return string("order file");
  if (source == "stock_receipt") return string("order received");
  if (source == "undo") return string("undone");
  if (source == "revert") return string("went back");
  if (source == "bom_build") {
    const auto project = find_if(bomProjects_.begin(), bomProjects_.end(),
                                 [&](const BomProject& each) { return each.id == movement.reference; });
    return project == bomProjects_.end() ? string("for a project") : "for " + project->name;
  }
  const auto vendor = vendorDisplayName(source);
  return vendor.empty() ? source : vendor;
}

vector<look::KeyHint> App::historyKeys(const PageState::Story* opened) const {
  if (ui_.mode == PageState::Mode::Naming) return {{"Enter", "save it"}, {"Esc", "cancel"}};
  if (ui_.mode == PageState::Mode::Typing) return {{"Enter", "done"}, {"Up/Down", "choose"}, {"Esc", "clear"}};
  if (opened == nullptr) return {{"Up/Down", "choose"}, {"Enter", "open"}, {"/", "search"}, {"Space", "all actions"}};
  if (opened->commitId.empty())
    return {{"Up/Down", "choose"}, {"b", "go back to here"}, {"Esc", "close"}, {"Space", "all actions"}};
  return {{"b", checkpointOf(*opened) != nullptr ? "go back to it" : "take it back"},
          {"Esc", "close"},
          {"Space", "all actions"}};
}

void App::drawHistory(look::PageCanvas& page, look::FrameText& about) const {
  const auto& stories = partStories();
  if (ui_.mode == PageState::Mode::TakingBack) {
    drawTakeBack(page, about);
    return;
  }
  const auto cursor = storyAt();
  const bool typing = ui_.mode == PageState::Mode::Typing;
  const bool naming = ui_.mode == PageState::Mode::Naming;
  const bool open = ui_.storyOpen && !stories.empty() && !typing && !naming;
  about.text = naming ? ui_.checkpointName : ui_.historyQuery;
  about.hint = naming ? "Name this checkpoint, like Before the big order" : "Search a part to see its story";
  about.typing = typing || naming;
  about.note = naming ? "new checkpoint" : "newest first";
  about.keys = historyKeys(open ? &stories[cursor] : nullptr);
  if (stories.empty()) {
    page.canvas.put(page.text, page.top + 1,
                    trim(ui_.historyQuery).empty() ? "Nothing has happened yet." : "Nothing found.", Ink::Text, true);
    return;
  }

  look::Flow flow;
  int day = -1;
  for (size_t index = 0; index < stories.size(); ++index) {
    const auto& story = stories[index];
    const bool newDay = dayNumber(story.when) != day;
    if (newDay) {
      day = dayNumber(story.when);
      if (index > 0) flow.gap(1);
      flow.addHeading(page.small ? 0 : 1, [&page, when = story.when](int y) {
        page.canvas.put(page.text, y, dayText(when), Ink::Text, true);
      });
    }
    const bool chosen = index == cursor;
    const int headingAbove = !newDay ? 0 : page.small ? 1 : 2;
    if (chosen && open) {
      if (!newDay) flow.gap(1);
      addOpenStory(page, flow, story, headingAbove);
      if (index + 1 < stories.size() && dayNumber(stories[index + 1].when) == day) flow.gap(1);
      continue;
    }
    if (chosen) flow.cursorInNext(-headingAbove, 0);
    flow.add(1, [this, &page, &story, chosen, index](int y) { drawClosedStory(page, y, story, index, chosen); });
  }
  flow.draw(page, page.top, page.bottom, ui_.historyScroll);
}

// The line of a story: when, what, and how many before and after.
void App::drawStoryLine(look::PageCanvas& page, int y, const PageState::Story& story, bool chosen) const {
  auto& canvas = page.canvas;
  canvas.put(page.text, y, clockText(story.when), chosen ? Ink::Text : Ink::Muted);
  if (checkpointOf(story) != nullptr) {
    canvas.put(page.text + 11, y, "Checkpoint", Ink::Text, true);
    canvas.put(page.text + 22, y, look::fit(wordsOfCommit(story.commitId), 65), Ink::Text);
    return;
  }
  if (!story.commitId.empty()) {
    canvas.put(page.text + 11, y, look::fit(wordsOfCommit(story.commitId), 76), Ink::Text);
    return;
  }
  const auto& newest = ui_.movements[story.steps.front()];
  const auto& oldest = ui_.movements[story.steps.back()];
  const auto facts = factsOf(newest.itemId, newest.itemName);
  const auto words = trim(trim(facts.type + " " + facts.package) + " " + facts.rating);
  canvas.put(page.text + 11, y, look::fit(facts.value, words.empty() ? 36 : 10), Ink::Text, true);
  canvas.put(page.text + 22, y, look::fit(words, 26), chosen ? Ink::Text : Ink::Second);
  canvas.put(page.text + 49, y, to_string(oldest.quantityBefore) + " to " + to_string(newest.quantityAfter), Ink::Text,
             true);
  canvas.putRight(page.right, y,
                  look::fit(story.steps.size() > 1 ? to_string(story.steps.size()) + " changes" : movementWords(newest),
                            18),
                  Ink::Muted);
}

void App::drawClosedStory(look::PageCanvas& page, int y, const PageState::Story& story, size_t index,
                          bool chosen) const {
  auto* self = const_cast<App*>(this);
  const string id = "story." + to_string(index);
  if (chosen || page.canvas.hovered(id)) page.canvas.fill(page.left, y, look::kColumnWidth, 1, Ink::Panel);
  if (chosen) page.canvas.fill(page.left, y, 1, 1, Ink::Accent);
  drawStoryLine(page, y, story, chosen);
  page.canvas.click(page.left, y, look::kColumnWidth, 1, id, [self, index] {
    self->chooseStory(index);
    self->ui_.storyOpen = true;
    self->dirty_ = true;
  });
}

void App::addOpenStory(look::PageCanvas& page, look::Flow& flow, const PageState::Story& story,
                       int headingAbove) const {
  const int lead = page.small ? 0 : 1;
  if (!story.commitId.empty()) {
    const int height = lead * 2 + 3;
    flow.cursorInNext(-headingAbove, height - 1);
    flow.add(height, [this, &page, &story, height, lead](int y) {
      page.opened(y, height);
      drawStoryLine(page, y + lead, story, true);
      const bool checkpoint = checkpointOf(story) != nullptr;
      page.buttons(page.text + 11, y + lead + 2,
                   {{checkpoint ? "Go back to it" : "Take it back", "b", look::ButtonKind::Main}});
    });
    return;
  }
  const auto chosen = stepAt(story);
  const int firstStep = lead + 2;
  const int chosenRow = firstStep + static_cast<int>(chosen);
  const int height = static_cast<int>(story.steps.size()) + lead * 2 + 3;
  flow.cursorInNext(chosen == 0 ? -headingAbove : chosenRow, chosen == story.steps.size() ? height - 1 : chosenRow);
  flow.add(height, [this, &page, &story, chosen, height, lead, firstStep](int y) {
    page.opened(y, height);
    drawStoryLine(page, y + lead, story, true);
    for (size_t step = 0; step <= story.steps.size(); ++step)
      drawStoryStep(page, y + firstStep + static_cast<int>(step), story, step, step == chosen);
  });
}

// One count of a part. The step after the last change is the count before all of them.
void App::drawStoryStep(look::PageCanvas& page, int y, const PageState::Story& story, size_t step, bool chosen) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const bool before = step == story.steps.size();
  const auto& movement = ui_.movements[story.steps[before ? step - 1 : step]];
  const int count = before ? movement.quantityBefore : movement.quantityAfter;
  const string id = "step." + to_string(step);
  if (chosen || canvas.hovered(id)) canvas.fill(page.text + 10, y, 77, 1, chosen ? Ink::Selected : Ink::Raised);
  if (before) {
    canvas.put(page.text + 22, y, "Before that", chosen ? Ink::Text : Ink::Muted);
    canvas.put(page.text + 49, y, to_string(count), Ink::Text, chosen);
  } else {
    canvas.put(page.text + 11, y, clockText(movement.occurredAt), chosen ? Ink::Text : Ink::Muted);
    canvas.put(page.text + 22, y, look::fit(movementWords(movement), 26), chosen ? Ink::Text : Ink::Muted);
    canvas.put(page.text + 49, y, to_string(movement.quantityBefore) + " to " + to_string(count), Ink::Text, chosen);
  }
  canvas.click(page.text + 10, y, 77, 1, id, [self, step] {
    const auto& shown = self->partStories();
    if (!shown.empty()) self->chooseStep(shown[self->storyAt()], step);
    self->dirty_ = true;
  });
  if (!chosen) return;
  const auto* item = store_.findById(movement.itemId);
  if (item == nullptr) return;
  if (item->quantity == count) {
    canvas.putRight(page.right - 1, y, "you have " + to_string(item->quantity) + " now", Ink::Text);
    return;
  }
  const string words = "b  go back to " + to_string(count);
  const int columns = static_cast<int>(displayWidth(words));
  canvas.putRight(page.right - 1, y, words, Ink::Accent, true);
  canvas.click(page.right - columns, y, columns, 1, "goback", [self] { self->goBackToStep(); });
}

void App::handleHistoryKey(const KeyEvent& key) {
  const auto& stories = partStories();
  if (key.type == KeyType::Up || key.type == KeyType::Down) {
    moveCursor(key.type == KeyType::Down ? 1 : -1);
  } else if (key.type == KeyType::PageUp || key.type == KeyType::PageDown) {
    moveCursor(key.type == KeyType::PageDown ? 10 : -10);
  } else if (key.type == KeyType::Enter) {
    ui_.storyOpen = !ui_.storyOpen && !stories.empty();
    if (!stories.empty()) chooseStory(storyAt());
  } else if (key.type == KeyType::Escape) {
    if (ui_.storyOpen) ui_.storyOpen = false;
    else ui_.historyQuery.clear();
  } else if (key.type == KeyType::Character && (key.ch == 'b' || key.ch == 'B')) {
    if (stories.empty()) return;
    if (!ui_.storyOpen) {
      ui_.storyOpen = true;
      chooseStory(storyAt());
    } else {
      goBackToStep();
    }
  }
}

// The commit that wrote this movement. They don't know each other, so it is the one with the same counts.
const PageState::WholeChange& App::wholeChange(const InventoryMovement& movement) const {
  const auto known = ui_.wholeChanges.find(movement.id);
  if (known != ui_.wholeChanges.end()) return known->second;
  auto& whole = ui_.wholeChanges[movement.id];
  for (const auto& commit : inventoryCommits_) {
    if (commit.source != movement.source || commit.reference != movement.reference ||
        abs(movement.occurredAt - commit.timestamp) > kSameSave)
      continue;
    InventoryCommitDetail detail;
    if (!loadInventoryCommit(inventoryPath_, commit.id, detail)) continue;
    const auto* before = detail.parentSnapshot.findById(movement.itemId);
    const auto* after = detail.snapshot.findById(movement.itemId);
    if ((before == nullptr ? 0 : before->quantity) != movement.quantityBefore ||
        (after == nullptr ? 0 : after->quantity) != movement.quantityAfter)
      continue;
    set<string> parts;
    set<string> racks;
    for (const auto& change : detail.changes) (change.entityType == "rack" ? racks : parts).insert(change.entityId);
    whole = {commit.id, static_cast<int>(parts.size()), static_cast<int>(racks.size())};
    break;
  }
  return whole;
}

// A delivery or a build changes many parts at once, and `b` only brings back one of them.
void App::addWholeChange(vector<PageAction>& actions) const {
  const auto& stories = partStories();
  if (stories.empty()) return;
  const auto& story = stories[storyAt()];
  const auto goBackTo = [&](const string& commitId, time_t when) {
    if (commitId.empty() || inventoryCommits_.empty() || commitId == inventoryCommits_.front().id) return;
    actions.push_back({"This change",
                       "Go back to how everything was then",
                       {},
                       [self = const_cast<App*>(this), commitId, moment = momentText(when)] {
                         self->askTakeBack(commitId, moment, true);
                       }});
  };
  if (!story.commitId.empty()) {
    if (checkpointOf(story) == nullptr) goBackTo(story.commitId, story.when);
    return;
  }
  const auto step = stepAt(story);
  if (step >= story.steps.size()) return;
  const auto& movement = ui_.movements[story.steps[step]];
  const auto& whole = wholeChange(movement);
  goBackTo(whole.commitId, movement.occurredAt);
  const bool receipt = movement.source == "stock_receipt";  // its order is open again after that
  if (whole.commitId.empty() || (whole.parts + whole.racks < 2 && !receipt)) return;
  const string what = receipt                          ? "delivery"
                      : movement.source == "bom_build" ? "build"
                      : movement.source == "import"    ? "order"
                                                       : "change";
  actions.push_back({"This change",
                     "Take back the whole " + what + ", " + voiceCount(whole.parts, "part", "parts") +
                         (whole.racks > 0 ? " and " + voiceCount(whole.racks, "rack", "racks") : string()),
                     {},
                     [self = const_cast<App*>(this), id = whole.commitId, what] { self->askTakeBack(id, what); }});
}

void App::askTakeBack(const string& commitId, const string& what, bool everything) {
  InventoryCommitDetail detail;
  InventoryStore target;
  string conflict;
  PageState::TakingBack asked;
  if (loadInventoryCommit(inventoryPath_, commitId, detail) && !inventorySaver_.hasUnsavedEdits(store_) &&
      (everything || (detail.hasParent && prepareInventoryCommitReverse(detail, store_, target, conflict)))) {
    if (everything) target = detail.snapshot;
    const auto rackIn = [](const InventoryStore& store, const string& id) -> const InventatoryRack* {
      const auto found = find_if(store.racks().begin(), store.racks().end(),
                                 [&](const InventatoryRack& rack) { return rack.id == id; });
      return found == store.racks().end() ? nullptr : &*found;
    };
    set<string> seen;
    for (const auto& change : inventoryCommitDiff(store_, target)) {
      if (!seen.insert(change.entityId).second) continue;
      const auto* rackNow = rackIn(store_, change.entityId);
      const auto* rackThen = rackIn(target, change.entityId);
      if (rackNow != nullptr || rackThen != nullptr) {
        asked.rows.push_back({{},
                              rackTitle(rackThen == nullptr ? *rackNow : *rackThen),
                              rackThen == nullptr  ? "will be gone"
                              : rackNow == nullptr ? "comes back"
                                                   : "as it was before"});
        continue;
      }
      const auto* now = store_.findById(change.entityId);
      const auto* then = target.findById(change.entityId);
      if (now == nullptr && then == nullptr) continue;
      PageState::TakingBack::Row row;
      row.facts = look::partFacts(then == nullptr ? *now : *then);
      if (then == nullptr) row.change = "will be gone";
      else if (now == nullptr) row.change = "comes back";
      else if (now->quantity != then->quantity)
        row.change = to_string(now->quantity) + " to " + to_string(then->quantity);
      else row.change = "as it was before";
      asked.rows.push_back(move(row));
    }
  }
  // It also says why something can't be taken back.
  if (asked.rows.size() < (everything ? 1U : 2U)) {
    ui_.mode = PageState::Mode::Browse;
    takeBackShownCommit(commitId, everything);
    return;
  }
  asked.everything = everything;
  asked.commitId = commitId;
  asked.what = what;
  asked.stamp = contentStamp();
  asked.scroll = ui_.mode == PageState::Mode::TakingBack ? ui_.takingBack.scroll : 0;
  ui_.takingBack = move(asked);
  ui_.mode = PageState::Mode::TakingBack;
  message_.clear();
  dirty_ = true;
}

void App::handleTakeBackKey(const KeyEvent& key) {
  dirty_ = true;
  auto& asked = ui_.takingBack;
  const char ch = key.type == KeyType::Character ? static_cast<char>(asciiToLower(static_cast<unsigned char>(key.ch)))
                                                 : '\0';
  if (key.type == KeyType::Up || key.type == KeyType::Down) {
    asked.scroll = clamp(asked.scroll + (key.type == KeyType::Down ? 1 : -1), 0,
                         max(0, static_cast<int>(asked.rows.size()) - 1));
  } else if (ch == 'y') {
    ui_.mode = PageState::Mode::Browse;
    takeBackShownCommit(string(asked.commitId), asked.everything);
    asked = {};
  } else if (ch == 'x' || key.type == KeyType::Escape) {
    ui_.mode = PageState::Mode::Browse;
    asked = {};
  }
}

void App::drawTakeBack(look::PageCanvas& page, look::FrameText& about) const {
  auto& canvas = page.canvas;
  const auto& asked = ui_.takingBack;
  const auto count = static_cast<int>(asked.rows.size());
  const auto racks = static_cast<int>(
      count_if(asked.rows.begin(), asked.rows.end(), [](const auto& row) { return !row.rack.empty(); }));
  about.text = asked.everything ? "Go back to " + asked.what + "?" : "Take back the whole " + asked.what + "?";
  about.searchable = false;
  if (count > racks) about.note = voiceCount(count - racks, "part", "parts");
  if (racks > 0) about.note += (about.note.empty() ? "" : ", ") + voiceCount(racks, "rack", "racks");
  about.keys = {{"y", asked.everything ? "go back" : "take it back"}, {"x", "no"}};
  const int footer = page.bottom - 1;
  const int top = page.top + (page.small ? 0 : 1);
  const int rows = footer - 1 - top;
  if (count > rows) about.keys.push_back({"Up/Down", "see them all"});
  const int from = min(asked.scroll, max(0, count - rows));
  for (int row = 0; row < rows && from + row < count; ++row) {
    const auto& part = asked.rows[static_cast<size_t>(from + row)];
    const int y = top + row;
    canvas.putRight(page.right, y, part.change, Ink::Warn, true);
    if (!part.rack.empty()) {
      canvas.put(page.text, y, look::fit(part.rack, 58), Ink::Text, true);
      continue;
    }
    const auto& facts = part.facts;
    canvas.put(page.text, y, look::fit(facts.value, facts.type.empty() ? 40 : 10), Ink::Text, true);
    canvas.put(page.text + 11, y, look::fit(facts.type, 13), Ink::Second);
    canvas.put(page.text + 25, y, look::fit(facts.package, 8), Ink::Second);
    canvas.put(page.text + 34, y, look::fit(facts.rating, 24), Ink::Second);
  }
  canvas.put(page.text, footer,
             asked.everything ? "Nothing else changes in your stock, and you can undo it."
                              : "Everything else stays as it is.",
             Ink::Muted);
  page.buttonsRight(footer,
                    {{asked.everything ? "Go back" : "Take it back", "y", look::ButtonKind::Main}, {"No", "x"}});
}

void App::takeBackShownCommit(const string& commitId, bool everything) {
  if (!takeBackCommit(commitId, everything)) return;
  ui_.storyKey.clear();
  ui_.storyOpen = false;
  constexpr int kBesideUndo = 29;  // what sayDone() has room for with "u undo" behind it
  if (displayWidth(message_) <= kBesideUndo) {
    sayDone(string(message_));
    return;
  }
  ui_.result.clear();
  ui_.resultCommit.clear();  // it was for the change before this one
  showResult();
}

void App::goBackToStep() {
  const auto& stories = partStories();
  if (stories.empty()) return;
  const auto story = stories[storyAt()];
  if (checkpointOf(story) != nullptr) {
    askTakeBack(story.commitId, "\"" + look::fit(wordsOfCommit(story.commitId), 40) + "\"", true);
    return;
  }
  if (!story.commitId.empty()) {
    askTakeBack(story.commitId, "change");
    return;
  }
  const auto step = stepAt(story);
  const bool before = step >= story.steps.size();
  const auto movement = ui_.movements[story.steps[before ? story.steps.size() - 1 : step]];
  const int target = before ? movement.quantityBefore : movement.quantityAfter;
  const auto* item = store_.findById(movement.itemId);
  if (item == nullptr) {
    setMessage("This part isn't in your inventory any more", 5, UiMessageSeverity::Warning);
    return;
  }
  if (item->quantity == target) return;
  replaceCount(item->id, target);
  const auto name = look::partFacts(*item).name();
  const auto count = to_string(target);
  if (saveCountOf(item->id, target, name + " is back to " + count, "Went back to " + count + " of " + name)) {
    ui_.storyKey.clear();
    ui_.storyStep.clear();
    ui_.storyOpen = false;
  }
}

}  // namespace inventatory
