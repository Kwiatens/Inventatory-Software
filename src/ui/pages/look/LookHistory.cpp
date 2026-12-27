// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The History page: what happened to the parts, day by day, and going back to an earlier count.

#include "App.h"

#include "core/inventory/VendorProvider.h"
#include "core/text/Voice.h"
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
  static constexpr const char* kMonths[] = {"January", "February", "March", "April", "May", "June", "July",
                                            "August", "September", "October", "November", "December"};
  const auto now = time(nullptr);
  const auto local = localTime(when);
  if (dayNumber(when) == dayNumber(now)) return "Today";
  string text = to_string(local.tm_mday) + " " + kMonths[clamp(local.tm_mon, 0, 11)];
  if (local.tm_year != localTime(now).tm_year) text += " " + to_string(local.tm_year + 1900);
  return text;
}

string clockText(time_t when) {
  const auto local = localTime(when);
  char text[8]{};
  strftime(text, sizeof(text), "%H:%M", &local);
  return text;
}

}  // namespace

const vector<NewLook::Story>& App::lookStories() const {
  const auto query = toLower(trim(look_.historyQuery));
  const auto stamp = lookStamp() + "|" + to_string(inventoryCommits_.size()) + "|" + query;
  auto& stories = look_.stories;
  if (look_.historyFor == stamp) return stories;
  look_.historyFor = stamp;
  stories.clear();
  auto& movements = look_.movements;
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
      const auto facts = lookFactsOf(movement.itemId, movement.itemName);
      if (!containsInsensitive(facts.value + " " + facts.type + " " + facts.number + " " + movement.itemName, query)) continue;
    }
    if (!stories.empty() && !stories.back().steps.empty()) {
      const auto& above = movements[stories.back().steps.front()];
      if (above.itemId == movement.itemId && dayNumber(above.occurredAt) == dayNumber(movement.occurredAt)) {
        stories.back().steps.push_back(index);
        continue;
      }
    }
    NewLook::Story story;
    story.steps.push_back(index);
    story.when = movement.occurredAt;
    stories.push_back(move(story));
  }
  for (const auto& commit : inventoryCommits_) {
    if (commit.parentId.empty() || (movements.size() == kMovements && commit.timestamp < movements.back().occurredAt)) continue;
    const bool counted = any_of(movements.begin(), movements.end(), [&](const InventoryMovement& movement) {
      return movement.source == commit.source && movement.reference == commit.reference &&
             abs(movement.occurredAt - commit.timestamp) <= kSameSave;
    });
    if (counted || (!query.empty() && !containsInsensitive(lookCommitWords(commit.id), query))) continue;
    NewLook::Story story;
    story.commitId = commit.id;
    story.when = commit.timestamp;
    stories.push_back(move(story));
  }
  stable_sort(stories.begin(), stories.end(), [](const NewLook::Story& lhs, const NewLook::Story& rhs) { return lhs.when > rhs.when; });
  return stories;
}

string App::lookCommitWords(const string& commitId) const {
  const auto known = look_.commitWords.find(commitId);
  if (known != look_.commitWords.end()) return known->second;
  InventoryCommitDetail detail;
  string words = "Something changed";
  if (loadInventoryCommit(inventoryPath_, commitId, detail)) {
    words = history_page_detail::historyCommitWords(detail);
    set<string> ids;
    for (const auto& change : detail.changes) ids.insert(change.entityId);
    // Every lookup in a store saves one of these.
    for (const auto* ending : {" enrichment", " refresh batch"}) {
      const auto at = words.find(ending);
      if (at == string::npos || at + string(ending).size() != words.size() || ids.empty()) continue;
      const auto what = ids.size() > 1 ? voiceCount(static_cast<int>(ids.size()), "part", "parts")
                                       : lookFactsOf(*ids.begin(), detail.changes.front().label).name();
      words = words.substr(0, at) + " filled in " + what;
    }
    if (words.rfind("Reversed changes from commit", 0) == 0) {
      const auto& earlier = detail.commit.revertedCommitId;
      words = earlier.empty() || earlier == commitId ? "Took back an earlier change" : "Took back: " + lookCommitWords(earlier);
    }
  }
  look_.commitWords[commitId] = words;
  return words;
}

void App::drawLookHistory(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  const auto& stories = lookStories();
  const auto& movements = look_.movements;
  const auto cursor = stories.empty() ? 0 : min(look_.storyCursor, stories.size() - 1);
  const bool typing = look_.mode == NewLook::Mode::Typing;
  const bool open = look_.storyOpen && !stories.empty() && !typing;

  about.text = look_.historyQuery;
  about.hint = "Search a part to see its story";
  about.typing = typing;
  about.note = "newest first";
  if (typing) about.keys = {{"Enter", "done"}, {"Up/Down", "choose"}, {"Esc", "clear"}};
  else if (open && stories[cursor].commitId.empty()) about.keys = {{"Up/Down", "choose"}, {"b", "go back to here"}, {"Esc", "close"}, {"Space", "all actions"}};
  else if (open) about.keys = {{"b", "take it back"}, {"Esc", "close"}, {"Space", "all actions"}};
  else about.keys = {{"Up/Down", "choose"}, {"Enter", "open"}, {"/", "search"}, {"Space", "all actions"}};
  if (stories.empty()) {
    page.canvas.put(page.text, page.top + 1, trim(look_.historyQuery).empty() ? "Nothing has happened yet." : "Nothing found.", Ink::Text, true);
    return;
  }

  const auto why = [this](const InventoryMovement& movement) {
    const auto& source = movement.source;
    if (source.empty() || source == "manual") return string("by hand");
    if (source == "scanner") return string("scanner");
    if (source == "stocktake") return string("counted");
    if (source == "import") return string("order file");
    if (source == "stock_receipt") return string("order received");
    if (source == "undo") return string("undone");
    if (source == "revert") return string("went back");
    if (source == "bom_build") {
      const auto project = find_if(bomProjects_.begin(), bomProjects_.end(), [&](const BomProject& each) { return each.id == movement.reference; });
      return project == bomProjects_.end() ? string("for a project") : "for " + project->name;
    }
    const auto vendor = vendorDisplayName(source);
    return vendor.empty() ? source : vendor;
  };
  const auto storyRow = [this, &page, &movements, why](int y, const NewLook::Story& story, bool chosen) {
    auto& canvas = page.canvas;
    canvas.put(page.text, y, clockText(story.when), chosen ? Ink::Text : Ink::Muted);
    if (!story.commitId.empty()) {
      canvas.put(page.text + 11, y, look::fit(lookCommitWords(story.commitId), 76), Ink::Text);
      return;
    }
    const auto& newest = movements[story.steps.front()];
    const auto& oldest = movements[story.steps.back()];
    const auto facts = lookFactsOf(newest.itemId, newest.itemName);
    const auto words = trim(trim(facts.type + " " + facts.package) + " " + facts.rating);
    canvas.put(page.text + 11, y, look::fit(facts.value, words.empty() ? 36 : 10), Ink::Text, true);
    canvas.put(page.text + 22, y, look::fit(words, 26), chosen ? Ink::Text : Ink::Second);
    canvas.put(page.text + 49, y, to_string(oldest.quantityBefore) + " to " + to_string(newest.quantityAfter), Ink::Text, true);
    canvas.putRight(page.right, y, look::fit(story.steps.size() > 1 ? to_string(story.steps.size()) + " changes" : why(newest), 18), Ink::Muted);
  };

  look::Flow flow;
  int day = -1;
  for (size_t index = 0; index < stories.size(); ++index) {
    const auto& story = stories[index];
    const bool newDay = dayNumber(story.when) != day;
    if (newDay) {
      day = dayNumber(story.when);
      if (index > 0) flow.gap(1);
      flow.addHeading(page.small ? 0 : 1, [&page, when = story.when](int y) { page.canvas.put(page.text, y, dayText(when), Ink::Text, true); });
    }
    const bool chosen = index == cursor;
    const int above = newDay ? (page.small ? 1 : 2) : 0;
    const string id = "story." + to_string(index);
    if (!chosen || !open) {
      if (chosen) flow.cursorInNext(-above, 0);
      flow.add(1, [self, &page, &story, storyRow, chosen, index, id](int y) {
        if (chosen || page.canvas.hovered(id)) page.canvas.fill(page.left, y, look::kColumnWidth, 1, Ink::Panel);
        if (chosen) page.canvas.fill(page.left, y, 1, 1, Ink::Accent);
        storyRow(y, story, chosen);
        page.canvas.click(page.left, y, look::kColumnWidth, 1, id, [self, index] {
          self->look_.storyCursor = index;
          self->look_.storyStep = 0;
          self->look_.storyOpen = true;
          self->dirty_ = true;
        });
      });
      continue;
    }
    if (!newDay) flow.gap(1);
    const int lead = page.small ? 0 : 1;
    if (!story.commitId.empty()) {
      const int height = lead * 2 + 3;
      flow.cursorInNext(-above, height - 1);
      flow.add(height, [&page, &story, storyRow, height, lead](int y) {
        page.opened(y, height);
        storyRow(y + lead, story, true);
        page.buttons(page.text + 11, y + lead + 2, {{"Take it back", "b", look::ButtonKind::Main}});
      });
    } else {
      const auto step = min(look_.storyStep, story.steps.size());
      const int height = static_cast<int>(story.steps.size()) + lead * 2 + 3;
      const int stepRow = lead + 2 + static_cast<int>(step);
      flow.cursorInNext(step == 0 ? -above : stepRow, step == story.steps.size() ? height - 1 : stepRow);
      flow.add(height, [self, &page, &story, &movements, storyRow, why, step, height, lead](int y) {
        auto& canvas = page.canvas;
        page.opened(y, height);
        storyRow(y + lead, story, true);
        const auto* item = self->store_.findById(movements[story.steps.front()].itemId);
        for (size_t each = 0; each <= story.steps.size(); ++each) {
          const bool before = each == story.steps.size();
          const auto& movement = movements[story.steps[before ? each - 1 : each]];
          const int count = before ? movement.quantityBefore : movement.quantityAfter;
          const int row = y + lead + 2 + static_cast<int>(each);
          const bool on = each == step;
          const string stepId = "step." + to_string(each);
          if (on || canvas.hovered(stepId)) canvas.fill(page.text + 10, row, 77, 1, on ? Ink::Selected : Ink::Raised);
          if (before) {
            canvas.put(page.text + 22, row, "Before that", on ? Ink::Text : Ink::Muted);
            canvas.put(page.text + 49, row, to_string(count), Ink::Text, on);
          } else {
            canvas.put(page.text + 11, row, clockText(movement.occurredAt), on ? Ink::Text : Ink::Muted);
            canvas.put(page.text + 22, row, look::fit(why(movement), 26), on ? Ink::Text : Ink::Muted);
            canvas.put(page.text + 49, row, to_string(movement.quantityBefore) + " to " + to_string(count), Ink::Text, on);
          }
          canvas.click(page.text + 10, row, 77, 1, stepId, [self, each] {
            self->look_.storyStep = each;
            self->dirty_ = true;
          });
          if (!on || item == nullptr) continue;
          if (item->quantity == count) {
            canvas.putRight(page.right - 1, row, "you have " + to_string(item->quantity) + " now", Ink::Text);
            continue;
          }
          const string words = "b  go back to " + to_string(count);
          canvas.putRight(page.right - 1, row, words, Ink::Accent, true);
          const int columns = static_cast<int>(displayWidth(words));
          canvas.click(page.right - columns, row, columns, 1, "goback", [self] { self->goBackToLookStep(); });
        }
      });
    }
    if (index + 1 < stories.size() && dayNumber(stories[index + 1].when) == day) flow.gap(1);
  }
  flow.draw(page, page.top, page.bottom, look_.historyScroll);
}

void App::handleLookHistoryKey(const KeyEvent& key) {
  const auto& stories = lookStories();
  if (key.type == KeyType::Up || key.type == KeyType::Down) {
    moveLookCursor(key.type == KeyType::Down ? 1 : -1);
  } else if (key.type == KeyType::PageUp || key.type == KeyType::PageDown) {
    moveLookCursor(key.type == KeyType::PageDown ? 10 : -10);
  } else if (key.type == KeyType::Enter) {
    look_.storyOpen = !look_.storyOpen && !stories.empty();
    look_.storyStep = 0;
  } else if (key.type == KeyType::Escape) {
    if (look_.storyOpen) look_.storyOpen = false;
    else look_.historyQuery.clear();
  } else if (key.type == KeyType::Character && (key.ch == 'b' || key.ch == 'B')) {
    if (stories.empty()) return;
    if (!look_.storyOpen) {
      look_.storyOpen = true;
      look_.storyStep = 0;
    } else {
      goBackToLookStep();
    }
  }
}

void App::goBackToLookStep() {
  const auto& stories = lookStories();
  if (stories.empty()) return;
  const auto story = stories[min(look_.storyCursor, stories.size() - 1)];
  if (!story.commitId.empty()) {
    const auto commit = find_if(inventoryCommits_.begin(), inventoryCommits_.end(),
                                [&](const InventoryCommit& each) { return each.id == story.commitId; });
    if (commit == inventoryCommits_.end()) return;
    historySelection_ = static_cast<size_t>(commit - inventoryCommits_.begin());
    refreshHistoryDetail();
    if (!historyDetailValid_ || historyDetail_.commit.id != story.commitId) {
      setMessage("This change could not be opened", 5, UiMessageSeverity::Error);
      return;
    }
    // It checks first if anything later is in the way, and asks on the old page. The button here was the question.
    beginHistoryRestore(InventoryRevertMode::Reverse);
    if (inputMode_ != InputMode::HistoryConfirm || !applyHistoryRevert(InventoryRevertMode::Reverse)) return;
    look_.storyCursor = 0;
    look_.storyOpen = false;
    lookSaid("Took it back");
    return;
  }
  const bool before = look_.storyStep >= story.steps.size();
  const auto movement = look_.movements[story.steps[before ? story.steps.size() - 1 : look_.storyStep]];
  const int target = before ? movement.quantityBefore : movement.quantityAfter;
  const auto* item = store_.findById(movement.itemId);
  if (item == nullptr) {
    setMessage("This part isn't in your inventory any more", 5, UiMessageSeverity::Warning);
    return;
  }
  if (item->quantity == target) return;
  const auto name = look::partFacts(*item).name();
  const auto count = to_string(target);
  if (setLookCount(item->id, target, name + " is back to " + count, "Went back to " + count + " of " + name)) {
    look_.storyCursor = 0;
    look_.storyStep = 0;
    look_.storyOpen = false;
  }
}

}  // namespace inventatory
