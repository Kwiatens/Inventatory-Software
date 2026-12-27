// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// What the redesigned pages share: the frame, the keys that work everywhere, undo and the list of actions.

#include "App.h"

#include "core/inventory/VendorProvider.h"
#include "core/text/AsciiText.h"
#include "core/text/Voice.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/tme/TmeApi.h"
#include "ui/shared/AppUiShared.h"

#include <ftxui/component/screen_interactive.hpp>

#include <algorithm>
#include <ctime>

namespace inventatory {

using namespace std;
using look::Ink;

namespace {

constexpr int kLookSettingsPage = 4;
constexpr int kResultSeconds = 60;
constexpr int kScannerOnlineSeconds = 15;

// The old pages still say Ctrl+Z.
string withNewKeys(string words) {
  constexpr const char* kOld = "Ctrl+Z";
  for (auto at = words.find(kOld); at != string::npos; at = words.find(kOld)) words.replace(at, 6, "u");
  return words;
}

bool lightTheme() {
  const auto& appearance = activeUiAppearance();
  if (appearance.theme != AppearanceTheme::Custom) return appearance.theme == AppearanceTheme::Light;
  const auto page = appearance.colors[static_cast<size_t>(AppearanceColorRole::CanvasBg)];
  return ((page >> 16U) & 0xFFU) + ((page >> 8U) & 0xFFU) + (page & 0xFFU) > 3U * 128U;
}

}  // namespace

bool App::lookShown() const {
  if (lookGuide()) return true;
  if (!look_.on || inputMode_ != InputMode::None || inventoryRecoveryRequired_ || deleteConfirmationActive() ||
      rackDeleteConfirmationActive() || stocktake_.active) {
    return false;
  }
  switch (page_) {
    case Page::Stock:
    case Page::Racks:
    case Page::History:
    case Page::Import:
    case Page::Settings:
      return true;
    case Page::Projects:
      return !projects_.analysisValid || projects_.view == BomView::List || projects_.view == BomView::Overview ||
             projects_.view == BomView::Build || lookBuyingPage();
    default:
      return false;
  }
}

void App::resetLook() {
  const bool on = look_.on;
  look_ = {};
  look_.on = on;
}

ftxui::Element App::renderLook() const {
  auto* self = const_cast<App*>(this);
  const auto* active = ftxui::ScreenInteractive::Active();
  const auto guide = lookGuide();
  look::PageCanvas page(active != nullptr ? active->dimx() : 120, active != nullptr ? active->dimy() : 40, hoveredTargetId_,
                        [self, guided = guide.has_value()](const KeyEvent& key) {
                          if (guided) self->handleKey(key);
                          else self->handleLookKey(key);
                        },
                        [self](int number) {
                          if (!self->lookIsBusy()) self->openLookPage(number);
                        });
  look_.frameStamp = lookStamp();
  const int number = page_ == Page::Stock || page_ == Page::Import ? 0 : page_ == Page::Racks ? 1 : page_ == Page::Projects ? 2 : page_ == Page::Settings ? kLookSettingsPage : 3;
  auto about = lookFrameText(number);
  if (guide) drawLookGuide(page, about, *guide);
  else if (look_.mode == NewLook::Mode::Actions) drawLookActions(page, about);
  else if (look_.mode == NewLook::Mode::Form) drawLookForm(page, about);
  else if (page_ == Page::Import) drawLookImport(page, about);
  else if (page_ == Page::Settings) drawLookSettings(page, about);
  else if (look_.mode == NewLook::Mode::Counting) drawLookCount(page, about);
  else if (look_.mode == NewLook::Mode::Storage) drawLookStorage(page, about);
  else if (look_.mode == NewLook::Mode::Adding || (number == 0 && store_.items().empty())) drawLookAdd(page, about);
  else if (number == 0) drawLookParts(page, about);
  else if (number == 1) drawLookRacks(page, about);
  else if (number == 2) drawLookProjects(page, about);
  else drawLookHistory(page, about);
  page.frame(about);
  look_.frameStamp.clear();

  for (const auto& area : page.canvas.clickAreas()) {
    uiTargets_.push_back(UiTarget{area.id, UiTargetKind::Button,
                                  {area.x, area.x + area.width - 1, area.y, area.y + area.height - 1}, true, false, area.run});
  }
  return page.canvas.element(lightTheme());
}

look::FrameText App::lookFrameText(int number) const {
  look::FrameText about;
  about.page = number;
  if (!look_.result.empty() && time(nullptr) <= look_.resultUntil) {
    about.state = look_.result;
    about.stateInk = Ink::Good;
  } else if (!inventatoryScanConfig_.deviceId.empty()) {
    const bool online = deviceLastSeen_ > 0 && time(nullptr) - deviceLastSeen_ <= kScannerOnlineSeconds;
    about.state = online ? "Scanner online" : "Scanner offline";
  }

  if (inventorySaver_.status() != InventorySaveStatus::Quiet) {
    about.notice = "Your last change isn't saved yet. Press R to try again";
    about.noticeInk = Ink::Bad;
  } else if (!persistenceError_.empty()) {
    about.notice = persistenceError_;
    about.noticeInk = Ink::Bad;
  } else if (!message_.empty()) {
    about.notice = withNewKeys(message_);
    about.noticeInk = messageSeverity_ == UiMessageSeverity::Error     ? Ink::Bad
                      : messageSeverity_ == UiMessageSeverity::Warning ? Ink::Warn
                      : messageSeverity_ == UiMessageSeverity::Success ? Ink::Good
                                                                       : Ink::Muted;
  }
  return about;
}

// Something that another page would end.
bool App::lookIsBusy() {
  if (lookGuide()) return true;
  if (lookFormOpen()) {
    if (!lookFormChanged()) {
      closeLookForm();
      return false;
    }
    look_.form.asking = true;
    dirty_ = true;
    return true;
  }
  if (look_.mode == NewLook::Mode::Counting) {
    leaveLookCount();
    return false;
  }
  if (page_ == Page::Import) {
    setMessage("Add the parts first, or press Esc to leave them out", 5, UiMessageSeverity::Warning);
    dirty_ = true;
    return true;
  }
  if (page_ == Page::Settings) {
    dropLookSettingDraft();
    return false;
  }
  if (page_ != Page::Projects || projects_.view != BomView::Build) return false;
  setMessage("You are still collecting. Press Esc if you want to stop", 5, UiMessageSeverity::Warning);
  dirty_ = true;
  return true;
}

void App::processLook() {
  if (!look_.on) return;
  const auto now = time(nullptr);
  if (!look_.result.empty() && now > look_.resultUntil) {
    look_.result.clear();
    look_.resultCommit.clear();
    dirty_ = true;
  }
  // The old page asks by saying "press again". Here the question is on the page itself.
  if (page_ == Page::Settings && !message_.empty() && lookSettingQuestion()) {
    message_.clear();
    dirty_ = true;
  }
  const bool online = deviceLastSeen_ > 0 && now - deviceLastSeen_ <= kScannerOnlineSeconds;
  if (online != look_.scannerOnline) {
    look_.scannerOnline = online;
    dirty_ = true;
  }
}

void App::openLookPage(int number) {
  if (number == kLookSettingsPage) {
    look_.mode = NewLook::Mode::Browse;
    if (page_ != Page::Settings) openSettings();
    return;
  }
  static constexpr Page kPages[] = {Page::Stock, Page::Racks, Page::Projects, Page::History};
  const auto next = kPages[clamp(number, 0, 3)];
  look_.mode = NewLook::Mode::Browse;
  look_.cameFromRacks = false;
  changePage(next);
  if (page_ != next) return;
  // Ordering and receiving are still on the old page, one step inside the project.
  if (next == Page::Projects && !lookShown() && inputMode_ == InputMode::None) openBomOverview();
  if (next == Page::Racks) {
    rackFilter_.clear();
    syncRackSelection();
    if (!look_.query.empty()) jumpToFirstLookHit();
  }
}

void App::lookSaid(const string& words, bool canUndo) {
  constexpr int kColumns = 38;  // beside the pages
  constexpr const char* kUndo = "   u undo";
  const int room = canUndo ? kColumns - static_cast<int>(displayWidth(kUndo)) : kColumns;
  // With a long name, what happened matters more than how many are left.
  const auto comma = words.rfind(", ");
  const bool shorten = static_cast<int>(displayWidth(words)) > room && comma != string::npos;
  look_.result = look::fit(shorten ? words.substr(0, comma) : words, room) + (canUndo ? kUndo : "");
  look_.resultUntil = time(nullptr) + kResultSeconds;
  look_.resultCommit = canUndo && !inventoryCommits_.empty() ? inventoryCommits_.front().id : string();
  look_.undoAsked.clear();
  message_.clear();
}

void App::lookUndo() {
  const auto* latest = latestUndoableInventoryCommit(inventoryCommits_);
  const bool shown = !look_.resultCommit.empty() && time(nullptr) <= look_.resultUntil;
  // A scan can come in while "u undo" is on the screen, and that isn't the change the user wants to undo.
  if (shown && latest != nullptr && latest->id != look_.resultCommit && look_.undoAsked != latest->id) {
    look_.undoAsked = latest->id;
    setMessage("Something else has changed since then. Press u again to undo that", 8, UiMessageSeverity::Warning);
    return;
  }
  look_.undoAsked.clear();
  if (!undoLastInventoryChange()) return;
  look_.resultCommit.clear();
  look_.result.clear();
  // A long one stays where it is, above the keys.
  if (displayWidth(message_) <= 38) lookSaid(string(message_), false);
}

bool App::handleLookLine(const KeyEvent& key, string& typed) {
  if (key.type == KeyType::Backspace) {
    if (typed.empty()) return false;
    eraseLastCharacter(typed);
    return true;
  }
  if (key.type != KeyType::Character || typed.size() >= 80) return false;
  appendKeyText(typed, key);
  return true;
}

void App::handleLookKey(const KeyEvent& key) {
  dirty_ = true;
  using Mode = NewLook::Mode;
  switch (look_.mode) {
    case Mode::Actions: handleLookActionKey(key); return;
    case Mode::Adding: handleLookAddKey(key); return;
    case Mode::Form: handleLookFormKey(key); return;
    case Mode::Counting: handleLookCountKey(key); return;
    case Mode::Storage: handleLookStorageKey(key); return;
    case Mode::Deleting: handleLookDeleteKey(key); return;
    case Mode::Buying: handleLookBuyingAnswer(key); return;
    default: break;
  }
  if (page_ == Page::Import) {
    handleLookImportKey(key);
    return;
  }
  if (page_ == Page::Settings) {
    const bool text = look_.settings.typing || look_.settings.editing;
    const bool asked = lookSettingQuestion().has_value();
    const bool number = key.type == KeyType::Character && key.ch >= '1' && key.ch <= '5';
    if (!text && !asked && number) {
      if (!lookIsBusy()) openLookPage(key.ch - '1');
    } else if (!text && !asked && key.type == KeyType::Character && key.ch == 'R' && hasPendingPersistence()) {
      retrySaveState();
    } else {
      handleLookSettingsKey(key);
    }
    return;
  }
  switch (look_.mode) {
    case Mode::Amount: handleLookAmountKey(key); return;
    case Mode::Typing: {
      const bool parts = page_ == Page::Stock || page_ == Page::Racks;
      auto& typed = parts ? look_.query : page_ == Page::Projects ? look_.projectQuery : look_.historyQuery;
      const auto changed = [&] {
        look_.open = false;
        look_.partScroll = 0;
        look_.historyScroll = 0;
        look_.storyCursor = 0;
        look_.storyOpen = false;
        if (parts) {
          const auto& found = lookFound();
          look_.partId = found.parts.empty() ? string() : store_.items()[found.parts.front()].id;
        } else if (page_ == Page::Projects) {
          const auto order = lookProjectOrder();
          if (!order.empty()) projects_.projectSelection = order.front();
        }
      };
      if (key.type == KeyType::Up || key.type == KeyType::Down) {
        moveLookCursor(key.type == KeyType::Down ? 1 : -1);
      } else if (key.type == KeyType::Escape) {
        typed.clear();
        look_.mode = Mode::Browse;
        changed();
      } else if (key.type == KeyType::Enter) {
        look_.mode = Mode::Browse;
        if (page_ == Page::Racks) {
          jumpToFirstLookHit();
        } else if (page_ == Page::Stock && !typed.empty()) {
          if (const auto* part = lookPart()) selectLookPart(string(part->id), true);
          else beginLookAdd();
        }
      } else if (handleLookLine(key, typed)) {
        changed();
      }
      return;
    }
    default:
      break;
  }

  if (key.type == KeyType::CtrlZ) {
    lookUndo();
    return;
  }
  const bool moving = look_.mode == Mode::Moving;
  if (key.type == KeyType::Character && key.ch != '\0') {
    if (key.ch >= '1' && key.ch <= '5') {
      if (!lookIsBusy()) openLookPage(key.ch - '1');
      return;
    }
    if (key.ch == 'R' && hasPendingPersistence()) {
      retrySaveState();
      return;
    }
    if (!moving && !(page_ == Page::Projects && projects_.view == BomView::Build)) {
      const auto ch = asciiToLower(static_cast<unsigned char>(key.ch));
      if (ch == ' ') {
        look_.mode = Mode::Actions;
        look_.actionText.clear();
        look_.actionCursor = 0;
        return;
      }
      if (ch == '/') {
        const bool projectOpen = page_ == Page::Projects && projects_.analysisValid && projects_.view == BomView::Overview;
        if (projectOpen) return;
        if (lookBuyingPage()) {
          if (projects_.view == BomView::Choose) askLookBuying(NewLook::Buying::Asking::Words);
          return;
        }
        look_.mode = Mode::Typing;
        look_.open = false;
        return;
      }
      if (ch == 'u') {
        lookUndo();
        return;
      }
      if (ch == ',') {
        openSettings();
        return;
      }
      if (ch == 'q') {
        const auto counts = static_cast<int>(look_.counting.counts.size());
        if (counts > 0 && !look_.quitAsked) {
          look_.quitAsked = true;
          setMessage("You have " + voiceCount(counts, "count", "counts") + " that " + (counts == 1 ? "isn't" : "aren't") +
                         " saved. Press q again to drop " + (counts == 1 ? "it" : "them") + " and close",
                     8, UiMessageSeverity::Warning);
          return;
        }
        requestUserExit();
        return;
      }
      look_.quitAsked = false;
    }
  }
  switch (page_) {
    case Page::Stock: handleLookPartsKey(key); break;
    case Page::Racks: handleLookRacksKey(key); break;
    case Page::Projects: handleLookProjectsKey(key); break;
    case Page::History: handleLookHistoryKey(key); break;
    default: break;
  }
}

void App::moveLookCursor(int delta) {
  dirty_ = true;
  if (lookGuide()) {
    KeyEvent key;
    key.type = delta > 0 ? KeyType::Down : KeyType::Up;
    handleKey(key);
    return;
  }
  if (look_.mode == NewLook::Mode::Actions) {
    KeyEvent key;
    key.type = delta > 0 ? KeyType::Down : KeyType::Up;
    handleLookActionKey(key);
    return;
  }
  if (look_.mode == NewLook::Mode::Amount || look_.mode == NewLook::Mode::Adding || look_.mode == NewLook::Mode::Form ||
      look_.mode == NewLook::Mode::Storage || look_.mode == NewLook::Mode::Deleting) {
    return;
  }
  const auto step = [delta](size_t current, size_t count) {
    if (count == 0) return size_t{0};
    const auto next = static_cast<long long>(min(current, count - 1)) + delta;
    return static_cast<size_t>(clamp<long long>(next, 0, static_cast<long long>(count) - 1));
  };
  if (look_.mode == NewLook::Mode::Counting) {
    KeyEvent key;
    key.type = delta > 0 ? KeyType::Down : KeyType::Up;
    handleLookCountKey(key);
    return;
  }
  if (page_ == Page::Import) {
    KeyEvent key;
    key.type = delta > 0 ? KeyType::Down : KeyType::Up;
    handleLookImportKey(key);
    return;
  }
  if (page_ == Page::Settings) {
    moveLookSetting(delta);
  } else if (page_ == Page::Racks) {
    moveRackSlot(0, delta);
  } else if (page_ == Page::Projects) {
    KeyEvent key;
    key.type = delta > 0 ? KeyType::Down : KeyType::Up;
    if (look_.mode == NewLook::Mode::Buying) {
      handleLookBuyingAnswer(key);
      return;
    }
    if (look_.mode == NewLook::Mode::Browse) {
      handleLookProjectsKey(key);
      return;
    }
    const auto order = lookProjectOrder();
    if (order.empty()) return;
    const auto at = find(order.begin(), order.end(), projects_.projectSelection);
    projects_.projectSelection = order[step(at == order.end() ? 0 : static_cast<size_t>(at - order.begin()), order.size())];
  } else if (page_ == Page::History) {
    const auto& stories = lookStories();
    if (look_.storyOpen && look_.storyCursor < stories.size()) {
      // The row after the last change is the count before all of them.
      look_.storyStep = step(look_.storyStep, stories[look_.storyCursor].steps.size() + 1);
    } else {
      look_.storyCursor = step(look_.storyCursor, stories.size());
    }
  } else {
    const auto order = lookPartOrder();
    if (order.empty()) return;
    const auto at = find_if(order.begin(), order.end(), [&](size_t index) { return store_.items()[index].id == look_.partId; });
    const auto next = at == order.end() ? 0 : step(static_cast<size_t>(at - order.begin()), order.size());
    const auto itemId = store_.items()[order[next]].id;
    if (look_.open) selectLookPart(itemId, true);
    else look_.partId = itemId;
  }
}

vector<App::LookAction> App::lookActions() const {
  auto* self = const_cast<App*>(this);
  vector<LookAction> actions;
  const auto press = [self](const char* key) { return [self, key] { self->lookPress(key); }; };
  const auto* item = page_ == Page::Stock || page_ == Page::Racks ? lookPart() : nullptr;
  if (item != nullptr) {
    const auto facts = look::partFacts(*item);
    const auto name = look::fit(trim(facts.name() + " " + facts.rating), 18);
    actions.push_back({name, "Take", "t", press("t")});
    actions.push_back({name, "Set count", "a", press("a")});
    actions.push_back({name, "Move to another slot", "m", press("m")});
    actions.push_back({name, "Print a label", "p", press("p")});
    actions.push_back({name, "Edit", "e", press("e")});
    actions.push_back({name, "Copy it as a new part", {}, [self, id = item->id] {
                         self->selectStockItemById(id);
                         self->beginCopyCurrentItem();
                         self->beginLookPartForm();
                       }});
    const auto link = [&](const string& label, const string& url, const string& what) {
      if (!url.empty()) actions.push_back({name, label, {}, [self, url, what] { self->openCurrentUrl(url, what); }});
    };
    link("Open the datasheet", item->datasheetUrl, "datasheet");
    link("Open the product page", item->productUrl, "product");
    actions.push_back({name, "Delete", "Del", press("Del")});
  }
  if (page_ == Page::Stock) actions.push_back({"All parts", "Add parts", "n", press("n")});
  if (page_ == Page::Racks) {
    const string group = "Racks";
    actions.push_back({group, "Add a rack or organizer", "n", press("n")});
    if (const auto* rack = selectedRack()) {
      actions.push_back({group, "Print the label of " + rackTitle(*rack), {}, [self] { self->printSelectedRackLabel(); }});
      actions.push_back({group, "Change " + rackTitle(*rack), {}, [self] {
                           if (const auto* chosen = self->selectedRack()) self->beginLookStorage(chosen);
                         }});
      actions.push_back({group, "Delete " + rackTitle(*rack), {}, [self] { self->askLookRackDelete(); }});
    }
  }
  if (page_ == Page::Projects) {
    const bool open = projects_.analysisValid && projects_.view == BomView::Overview;
    const bool buying = lookBuyingPage();
    const string group = open || buying ? "This project" : "Projects";
    if (buying) actions.push_back({group, "Back to the project", "Esc", press("Esc")});
    if (!open && !buying && !bomProjects_.empty()) actions.push_back({group, "Open", "Enter", press("Enter")});
    if (!buying && !bomProjects_.empty()) actions.push_back({group, "Collect what you have", "c", press("c")});
    if (open) {
      actions.push_back({group, "One more board", "+", press("+")});
      actions.push_back({group, "One board less", "-", press("-")});
      actions.push_back({group, "Order the chosen parts", "o", press("o")});
      actions.push_back({group, "See every line", {}, [self] {
                           self->projects_.view = BomView::Lines;
                           self->dirty_ = true;
                         }});
      actions.push_back({group, "Save the shopping list as a file", {}, [self] { self->exportBomShortages(); }});
    } else if (!buying) {
      actions.push_back({group, "Add a project", "n", press("n")});
    }
  }
  actions.push_back({"Anywhere", "Undo the last change", "u", press("u")});
  actions.push_back({"Anywhere", "Search", "/", press("/")});
  const auto& items = store_.items();
  const auto placed = count_if(items.begin(), items.end(), [&](const InventoryItem& each) { return lookHasSlot(each); });
  const auto counts = static_cast<int>(look_.counting.counts.size());
  if (counts > 0) {
    actions.push_back({"Counting", "Save " + voiceCount(counts, "count", "counts"), {}, [self] {
                         self->look_.mode = NewLook::Mode::Counting;
                         self->look_.counting.review = true;
                         self->look_.counting.cursor = 0;
                       }});
    actions.push_back({"Counting", "Drop " + voiceCount(counts, "count", "counts"), {}, [self] {
                         self->look_.counting = {};
                         self->setMessage("The counts are gone. Your stock is as it was", 5);
                       }});
  }
  if (placed > 0) {
    const auto* rack = page_ == Page::Racks ? selectedRack() : nullptr;
    actions.push_back({"Counting", "Count what is in " + (rack == nullptr ? string("the racks") : rackTitle(*rack)), {}, [self] { self->beginLookCount(true); }});
  }
  if (placed < static_cast<long>(items.size())) {
    actions.push_back({"Counting", placed == 0 ? "Count all parts" : "Count the parts outside racks", {}, [self] { self->beginLookCount(false); }});
  }
  actions.push_back({"Now and then", "Save the list as a file", {}, [self] { self->exportInventory(); }});
  actions.push_back({"Now and then", "Back up everything", {}, [self] { self->backupData(); }});
  actions.push_back({"Now and then", "Settings", ",", press(",")});
  actions.push_back({"Now and then", "Close Inventatory", "q", press("q")});

  if (look_.actionText.empty()) return actions;
  vector<LookAction> wanted;
  for (auto& action : actions) {
    if (containsInsensitive(action.label, trim(look_.actionText))) wanted.push_back(move(action));
  }
  return wanted;
}

void App::lookPress(const string& name) {
  look_.mode = NewLook::Mode::Browse;
  KeyEvent key;
  key.type = KeyType::Character;
  if (name == "Enter") key.type = KeyType::Enter;
  else if (name == "Del") key.type = KeyType::Delete;
  else {
    key.ch = name.front();
    key.text = name;
  }
  handleLookKey(key);
}

void App::drawLookActions(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  about.text = look_.actionText;
  about.hint = "Type to find an action";
  about.typing = true;
  about.keys = {{"Up/Down", "choose"}, {"Enter", "do it"}, {"Esc", "close"}};
  const auto actions = lookActions();
  if (actions.empty()) {
    page.canvas.put(page.text, page.top + 1, "Nothing here is called that.", Ink::Muted);
    return;
  }
  const auto cursor = min(look_.actionCursor, actions.size() - 1);
  look::Flow flow;
  string group;
  for (size_t index = 0; index < actions.size(); ++index) {
    const auto& action = actions[index];
    const bool first = action.group != group;
    if (first && index > 0) flow.add(1, [](int) {});
    group = action.group;
    if (index == cursor) flow.cursorInNext(index == 0 ? 0 : -1, 1);
    flow.add(1, [&page, &action, first, index, cursor, self](int y) {
      const string id = "do." + to_string(index);
      if (index == cursor || page.canvas.hovered(id)) page.canvas.fill(page.left, y, look::kColumnWidth, 1, Ink::Panel);
      if (index == cursor) page.canvas.fill(page.left, y, 1, 1, Ink::Accent);
      if (first) page.canvas.put(page.text, y, action.group, Ink::Muted);
      page.canvas.put(page.text + 20, y, action.label, Ink::Text, index == cursor);
      page.canvas.putRight(page.right, y, action.key, Ink::Accent, true);
      page.canvas.click(page.left, y, look::kColumnWidth, 1, id, [self, index] {
        self->look_.actionCursor = index;
        KeyEvent key;
        key.type = KeyType::Enter;
        self->handleLookActionKey(key);
      });
    });
  }
  int scroll = 0;
  flow.draw(page, page.top, page.bottom, scroll);
}

void App::handleLookActionKey(const KeyEvent& key) {
  dirty_ = true;
  const auto actions = lookActions();
  if (key.type == KeyType::Escape) {
    look_.mode = NewLook::Mode::Browse;
  } else if (key.type == KeyType::Enter) {
    if (actions.empty()) return;
    const auto run = actions[min(look_.actionCursor, actions.size() - 1)].run;
    look_.mode = NewLook::Mode::Browse;
    run();
  } else if (key.type == KeyType::Up || key.type == KeyType::Down) {
    if (actions.empty()) return;
    const auto last = actions.size() - 1;
    const auto at = min(look_.actionCursor, last);
    look_.actionCursor = key.type == KeyType::Down ? min(at + 1, last) : at == 0 ? 0 : at - 1;
  } else if (handleLookLine(key, look_.actionText)) {
    look_.actionCursor = 0;
  }
}

}  // namespace inventatory
