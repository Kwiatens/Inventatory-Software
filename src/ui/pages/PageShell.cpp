// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// What the pages share: the frame, the keys that work everywhere, undo and the list of actions.

#include "App.h"

#include "app/UpdateWizardPresentation.h"
#include "app/workspace/FolderAccess.h"
#include "core/inventory/VendorProvider.h"
#include "core/vendor/VendorPurchase.h"
#include "core/text/AsciiText.h"
#include "core/text/Voice.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/tme/TmeApi.h"
#include "ui/shared/AppUiShared.h"

#include <ftxui/component/screen_interactive.hpp>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <future>
#include <tuple>
#include <utility>

namespace inventatory {

using namespace std;
using look::Ink;

namespace {

constexpr int kSettingsPage = 4;
constexpr int kResultSeconds = 60;
constexpr int kScannerOnlineSeconds = 15;
constexpr int kSmallestColumns = 100;
constexpr int kSmallestRows = 30;

}  // namespace

bool App::lightTheme() const { return appearanceBaseTheme(settings_.appearance) == AppearanceTheme::Light; }

// The pages are drawn on a grid that needs this much room. On less there is only a notice, and no key does anything.
bool App::workspaceBlockedByTerminalSize() const {
  const auto* active = ftxui::ScreenInteractive::Active();
  return active != nullptr && (active->dimx() < kSmallestColumns || active->dimy() < kSmallestRows);
}

ftxui::Element App::renderUi() const {
  uiTargets_.clear();
  const auto* active = ftxui::ScreenInteractive::Active();
  if (workspaceBlockedByTerminalSize()) {
    look::Canvas canvas(active->dimx(), active->dimy());
    const auto line = [&](int y, const string& words, Ink ink) {
      canvas.put(max(0, (active->dimx() - static_cast<int>(displayWidth(words))) / 2), y, words, ink);
    };
    const int middle = active->dimy() / 2;
    line(middle - 1, "Inventatory needs a window of " + to_string(kSmallestColumns) + " by " + to_string(kSmallestRows), Ink::Text);
    line(middle, "This one is " + to_string(active->dimx()) + " by " + to_string(active->dimy()), Ink::Muted);
    return canvas.element(lightTheme());
  }

  auto* self = const_cast<App*>(this);
  const auto guide = guidePage();
  look::PageCanvas page(active != nullptr ? active->dimx() : 120, active != nullptr ? active->dimy() : 40, hoveredTargetId_,
                        [self](const KeyEvent& key) { self->handleKey(key); },
                        [self](int number) { self->openPage(number); });
  ui_.frameStamp = contentStamp();
  const int number = page_ == Page::Stock || page_ == Page::Import ? 0 : page_ == Page::Racks ? 1 : page_ == Page::Projects ? 2 : page_ == Page::Settings ? kSettingsPage : 3;
  auto about = frameText(number);
  // A list ends one row earlier then, so that the message doesn't look like its last row.
  const bool list = guide || ui_.mode == PageState::Mode::Actions || page_ == Page::Settings || (ui_.mode != PageState::Mode::Form && (number == 0 || number == 2 || number == 3) && page_ != Page::Import);
  if (list && !about.notice.empty()) --page.bottom;
  if (guide) drawGuide(page, about, *guide);
  else if (ui_.mode == PageState::Mode::Actions) drawActions(page, about);
  else if (ui_.mode == PageState::Mode::Form) drawForm(page, about);
  else if (page_ == Page::Import) drawImport(page, about);
  else if (page_ == Page::Settings) drawSettings(page, about);
  else if (ui_.mode == PageState::Mode::Counting) drawCount(page, about);
  else if (ui_.mode == PageState::Mode::Storage) drawStorage(page, about);
  else if (ui_.mode == PageState::Mode::Adding || (number == 0 && store_.items().empty())) drawAdd(page, about);
  else if (number == 0) drawParts(page, about);
  else if (number == 1) drawRacks(page, about);
  else if (number == 2) drawProjects(page, about);
  else drawHistory(page, about);
  about.chosen = ui_.lineChosen;
  page.frame(about);
  ui_.frameStamp.clear();

  for (const auto& area : page.canvas.clickAreas()) {
    uiTargets_.push_back({area.id, {area.x, area.x + area.width - 1, area.y, area.y + area.height - 1}, area.run});
  }
  return page.canvas.element(lightTheme());
}

look::FrameText App::frameText(int number) const {
  look::FrameText about;
  about.page = number;
  if (!ui_.result.empty() && time(nullptr) <= ui_.resultUntil) {
    about.state = ui_.result;
    about.stateInk = Ink::Good;
  } else if (!inventatoryScanConfig_.deviceId.empty()) {
    const bool online = deviceLastSeen_ > 0 && time(nullptr) - deviceLastSeen_ <= kScannerOnlineSeconds;
    about.state = online ? "Scanner online" : "Scanner offline";
  }

  tie(about.notice, about.noticeInk) = noticeWords();
  // A guide takes the letters itself, and what can be done is on its buttons.
  if (guidePage()) about.notice.resize(min(about.notice.size(), about.notice.find(". Press R")));
  return about;
}

// The line above the keys. What isn't saved comes first, then the answer to the last key, then work in the background.
pair<string, Ink> App::noticeWords() const {
  constexpr const char* kRetry = ". Press R to try again";
  // The page says already that the inventory is closed. Below it is only what the last key did.
  if (inventoryRecoveryRequired_ && message_.empty()) return {};
  if (!inventoryRecoveryRequired_ && inventorySaver_.status() == InventorySaveStatus::Conflict) {
    return {ui_.loadAskedUntil != 0 ? "This drops everything that isn't saved. Press R again to load the file as it is now"
                                    : "Another program changed your inventory, so this isn't saved. Press R to load it again", Ink::Bad};
  }
  if (!inventoryRecoveryRequired_ && inventorySaver_.status() != InventorySaveStatus::Quiet) {
    const auto problem = folderSaveProblem(dataPath_);
    return {"Not saved yet" + (problem.empty() ? string() : ", " + problem) +
                (inventorySaver_.scansHeld() ? ", and scans are waiting" : "") + kRetry, Ink::Bad};
  }
  if (!inventoryRecoveryRequired_ && !persistenceError_.empty()) {
    auto what = persistenceError_;
    while (!what.empty() && what.back() == '.') what.pop_back();
    return {what + kRetry, Ink::Bad};
  }
  if (!message_.empty()) {
    const auto ink = messageSeverity_ == UiMessageSeverity::Error     ? Ink::Bad
                     : messageSeverity_ == UiMessageSeverity::Warning ? Ink::Warn
                     : messageSeverity_ == UiMessageSeverity::Success ? Ink::Good
                                                                      : Ink::Muted;
    return {message_, ink};
  }
  return {backgroundWork(), Ink::Muted};
}

string App::backgroundWork() const {
  using namespace chrono;
  constexpr auto kStalledAfter = seconds(30);
  const auto part = [](uint64_t done, uint64_t total) {
    return formatBytes(done) + (total > 0 ? " of " + formatBytes(total) : string());
  };
  const auto& download = scanFirmwareDownloadProgress_;
  if (download != nullptr && scanFirmwareDownloadFuture_.valid() &&
      scanFirmwareDownloadFuture_.wait_for(seconds(0)) != future_status::ready) {
    return "Downloading " + scanFirmwareDownloadVersion_ + " for the scanner, " + part(download->downloaded.load(), download->total.load());
  }
  const auto transfer = scanFirmware_.transfer();
  if (!transfer.version.empty() && transfer.sentBytes > 0) {
    if (transfer.sentBytes < transfer.imageBytes) {
      const auto words = "The scanner is getting " + transfer.version + ", " + part(transfer.sentBytes, transfer.imageBytes);
      if (!transfer.lastChunkAt || steady_clock::now() - *transfer.lastChunkAt < kStalledAfter) return words;
      const auto quiet = duration_cast<seconds>(steady_clock::now() - *transfer.lastChunkAt).count();
      return words + ". It has been quiet for " + to_string(quiet) + " s";
    }
    if (transfer.status.state == "installing") return "The scanner is installing " + transfer.version + ". Leave it on";
  }
  const auto asking = [](const auto& run, const char* store) {
    return string("Asking ") + store + " about your parts, " + to_string(min(run.completed, run.total)) + " of " + to_string(run.total);
  };
  if (digiKeyRefresh_.total > 0 && digiKeyRefresh_.running()) return asking(digiKeyRefresh_, "DigiKey");
  if (tmeRefresh_.total > 0 && tmeRefresh_.running()) return asking(tmeRefresh_, "TME");
  if (mouserRefresh_.total > 0 && mouserRefresh_.running()) return asking(mouserRefresh_, "Mouser");
  if (importSyncRunning_) {
    return "DigiKey is filling in the new parts, " + to_string(min(import_.syncCompleted, import_.syncTotal)) + " of " + to_string(import_.syncTotal);
  }
  return {};
}

// Something that another page would end.
bool App::pagesAreBusy() {
  if (guidePage()) return true;
  if (formOpen()) {
    if (!formChanged()) {
      closeForm();
      return false;
    }
    ui_.form.answers = false;
    ui_.form.asking = true;
    dirty_ = true;
    return true;
  }
  if (ui_.mode == PageState::Mode::Counting) {
    leaveCount();
    return false;
  }
  if (page_ == Page::Import && importSyncRunning_) {
    setMessage("DigiKey is still filling in the details. Press Esc to stop it", 5, UiMessageSeverity::Warning);
    dirty_ = true;
    return true;
  }
  if (page_ == Page::Import && import_.syncPrompt) {
    endImport();  // they are in stock already
    return page_ == Page::Import;
  }
  if (page_ == Page::Import) {
    setMessage("Add the parts first, or press Esc to leave them out", 5, UiMessageSeverity::Warning);
    dirty_ = true;
    return true;
  }
  if (page_ == Page::Settings) {
    dropSettingDraft();
    return false;
  }
  if (page_ != Page::Projects || projects_.view != BomView::Build) return false;
  setMessage("You are still collecting. Press Esc if you want to stop", 5, UiMessageSeverity::Warning);
  dirty_ = true;
  return true;
}

void App::quitOrAsk() {
  const auto counts = static_cast<int>(ui_.counting.counts.size());
  constexpr int kAskedSeconds = 8;
  if (counts > 0 && time(nullptr) > ui_.quitAskedUntil) {
    ui_.quitAskedUntil = time(nullptr) + kAskedSeconds;
    setMessage("You have " + voiceCount(counts, "count", "counts") + " that " + (counts == 1 ? "isn't" : "aren't") + " saved. Press q again to drop " +
                   (counts == 1 ? "it" : "them") + " and close", kAskedSeconds, UiMessageSeverity::Warning);
    return;
  }
  requestUserExit();
}

void App::updatePages() {
  const auto now = time(nullptr);
  if (!ui_.result.empty() && now > ui_.resultUntil) {
    ui_.result.clear();
    ui_.resultCommit.clear();
    dirty_ = true;
  }
  // A scan has changed the stock while the user reads what would be taken back.
  if (ui_.mode == PageState::Mode::TakingBack && ui_.takingBack.stamp != contentStamp()) {
    askTakeBack(string(ui_.takingBack.commitId), string(ui_.takingBack.what), ui_.takingBack.everything);
  }
  keepProjectCursor();
  if (ui_.open && page_ == Page::Stock && store_.findById(ui_.partId) == nullptr) {
    ui_.open = false;  // or the next part in the list would be open, and Enter would take from that one
    dirty_ = true;
  }
  const auto fills = [&](const InventoryItem& item) { return item.rackId == ui_.deleting; };
  if (ui_.mode == PageState::Mode::Deleting && page_ == Page::Racks && any_of(store_.items().begin(), store_.items().end(), fills)) {
    ui_.mode = PageState::Mode::Browse;
    setMessage("There is a part in it now, so it stays", 6, UiMessageSeverity::Warning);
    dirty_ = true;
  }
  if (ui_.loadAskedUntil != 0 && now > ui_.loadAskedUntil) {
    ui_.loadAskedUntil = 0;
    dirty_ = true;
  }
  const bool online = deviceLastSeen_ > 0 && now - deviceLastSeen_ <= kScannerOnlineSeconds;
  if (online != ui_.scannerOnline) {
    ui_.scannerOnline = online;
    dirty_ = true;
  }
}

void App::openPage(int number) {
  // A result was about the page before. A warning stays, it can be the only hint that something is wrong.
  if (messageSeverity_ == UiMessageSeverity::Info || messageSeverity_ == UiMessageSeverity::Success) message_.clear();
  if (!pagesAreBusy()) goToPage(number);
}

void App::goToPage(int number) {
  if (number == kSettingsPage) {
    ui_.mode = PageState::Mode::Browse;
    if (page_ != Page::Settings) openSettings();
    return;
  }
  static constexpr Page kPages[] = {Page::Stock, Page::Racks, Page::Projects, Page::History};
  const auto next = kPages[clamp(number, 0, 3)];
  ui_.mode = PageState::Mode::Browse;
  ui_.cameFromRacks = false;
  changePage(next);
  if (page_ != next) return;
  if (next == Page::Racks) {
    syncRackSelection();
    if (!ui_.query.empty()) jumpToFirstHit();
  }
}

void App::sayDone(const string& words, bool canUndo) {
  constexpr int kColumns = 38;  // beside the pages
  constexpr const char* kUndo = "   u undo";
  const int room = canUndo ? kColumns - static_cast<int>(displayWidth(kUndo)) : kColumns;
  // With a long name, what happened matters more than how many are left.
  const auto comma = words.rfind(", ");
  const bool shorten = static_cast<int>(displayWidth(words)) > room && comma != string::npos;
  ui_.result = look::fit(shorten ? words.substr(0, comma) : words, room) + (canUndo ? kUndo : "");
  ui_.resultUntil = time(nullptr) + kResultSeconds;
  ui_.resultCommit = canUndo && !inventoryCommits_.empty() ? inventoryCommits_.front().id : string();
  ui_.undoAsked.clear();
  message_.clear();
}

void App::undoLast() {
  const auto* latest = latestUndoableInventoryCommit(inventoryCommits_);
  const bool shown = !ui_.resultCommit.empty() && time(nullptr) <= ui_.resultUntil;
  // A scan can come in while "u undo" is on the screen, and that isn't the change the user wants to undo.
  if (shown && latest != nullptr && latest->id != ui_.resultCommit && ui_.undoAsked != latest->id) {
    ui_.undoAsked = latest->id;
    setMessage("Something else has changed since then. Press u again to undo that", 8, UiMessageSeverity::Warning);
    return;
  }
  ui_.undoAsked.clear();
  if (!undoLastInventoryChange()) return;
  ui_.resultCommit.clear();
  ui_.result.clear();
  showResult();
}

// A long one stays where it is, above the keys.
void App::showResult() {
  if (displayWidth(message_) <= 38) sayDone(string(message_), false);
}

bool App::handleLine(const KeyEvent& key, string& typed) {
  // Any other key keeps the old text, so Right goes on typing at its end.
  const bool chosen = exchange(ui_.lineChosen, false);
  if (key.type == KeyType::Backspace) {
    if (typed.empty()) return false;
    if (chosen) typed.clear();
    else eraseLastCharacter(typed);
    return true;
  }
  if (key.type != KeyType::Character) return false;
  if (chosen) typed.clear();
  if (typed.size() >= 80) return false;
  appendKeyText(typed, key);
  return true;
}

void App::handlePageKey(const KeyEvent& key) {
  dirty_ = true;
  using Mode = PageState::Mode;
  if (key.type != KeyType::Character || (key.ch != 'q' && key.ch != 'Q')) ui_.quitAskedUntil = 0;
  if (key.type != KeyType::Character || key.ch != 'R') ui_.loadAskedUntil = 0;
  const bool retry = key.type == KeyType::Character && key.ch == 'R' && hasPendingPersistence();
  if (retry && ui_.mode == Mode::Counting) {
    retrySaveState();
    return;
  }
  switch (ui_.mode) {
    case Mode::Actions: handleActionKey(key); return;
    case Mode::Adding: handleAddKey(key); return;
    case Mode::Form: handleFormKey(key); return;
    case Mode::Counting: handleCountKey(key); return;
    case Mode::Storage: handleStorageKey(key); return;
    case Mode::Deleting: handleDeleteKey(key); return;
    case Mode::Buying: handleBuyingAnswer(key); return;
    case Mode::TakingBack: handleTakeBackKey(key); return;
    case Mode::Naming: handleCheckpointKey(key); return;
    default: break;
  }
  if (page_ == Page::Import) {
    if (retry && !import_.commitPending && !importSyncRunning_) retrySaveState();
    else handleImportKey(key);
    return;
  }
  if (page_ == Page::Settings) {
    const bool text = ui_.settings.typing || ui_.settings.editing;
    const bool asked = settingQuestion().has_value();
    const bool number = key.type == KeyType::Character && key.ch >= '1' && key.ch <= '5';
    if (!text && !asked && number) {
      openPage(key.ch - '1');
    } else if (!text && !asked && retry) {
      retrySaveState();
    } else if (!text && !asked && key.type == KeyType::Character && (key.ch == 'q' || key.ch == 'Q')) {
      quitOrAsk();
    } else {
      handleSettingsKey(key);
    }
    return;
  }
  switch (ui_.mode) {
    case Mode::Amount: handleAmountKey(key); return;
    case Mode::Typing: {
      const bool parts = page_ == Page::Stock || page_ == Page::Racks;
      auto& typed = parts ? ui_.query : page_ == Page::Projects ? ui_.projectQuery : ui_.historyQuery;
      const auto changed = [&] {
        ui_.open = false;
        ui_.partScroll = 0;
        ui_.historyScroll = 0;
        ui_.storyKey.clear();
        ui_.storyOpen = false;
        if (parts) {
          const auto& found = searchResult();
          ui_.partId = found.parts.empty() ? string() : store_.items()[found.parts.front()].id;
        } else if (page_ == Page::Projects) {
          const auto order = projectOrder();
          if (!order.empty()) projects_.projectSelection = order.front();
        }
      };
      if (key.type == KeyType::Up || key.type == KeyType::Down) {
        moveCursor(key.type == KeyType::Down ? 1 : -1);
      } else if (key.type == KeyType::Escape) {
        typed.clear();
        ui_.mode = Mode::Browse;
        changed();
      } else if (key.type == KeyType::Enter) {
        ui_.mode = Mode::Browse;
        if (page_ == Page::Racks) {
          jumpToFirstHit();
        } else if (page_ == Page::Stock && !typed.empty()) {
          if (const auto* part = chosenPart()) selectPart(string(part->id), true);
          else beginAdd();
        }
      } else if (handleLine(key, typed)) {
        changed();
      }
      return;
    }
    default:
      break;
  }

  if (key.type == KeyType::CtrlZ) {
    undoLast();
    return;
  }
  const bool moving = ui_.mode == Mode::Moving;
  if (key.type == KeyType::Character && key.ch != '\0') {
    if (key.ch >= '1' && key.ch <= '5') {
      openPage(key.ch - '1');
      return;
    }
    if (retry) {
      retrySaveState();
      return;
    }
    if (!moving && !(page_ == Page::Projects && projects_.view == BomView::Build)) {
      const auto ch = asciiToLower(static_cast<unsigned char>(key.ch));
      if (ch == ' ' || ch == '?') {
        ui_.mode = Mode::Actions;
        ui_.actionText.clear();
        ui_.lineChosen = false;
        ui_.actionCursor = 0;
        return;
      }
      if (ch == '/') {
        const bool projectOpen = page_ == Page::Projects && projects_.analysisValid && projects_.view == BomView::Overview;
        if (projectOpen) return;
        if (buyingPage()) {
          if (projects_.view == BomView::Choose) {
            askBuying(PageState::Buying::Asking::Words);
            ui_.buying.words = projects_.picker.query;
            ui_.lineChosen = true;
          }
          return;
        }
        if (page_ == Page::Stock && store_.items().empty()) {
          beginAdd();
          return;
        }
        ui_.mode = Mode::Typing;
        ui_.lineChosen = true;
        ui_.open = false;
        return;
      }
      if (ch == 'u') {
        undoLast();
        return;
      }
      if (ch == ',') {
        openSettings();
        return;
      }
      if (ch == 'q') {
        quitOrAsk();
        return;
      }
    }
  }
  switch (page_) {
    case Page::Stock: handlePartsKey(key); break;
    case Page::Racks: handleRacksKey(key); break;
    case Page::Projects: handleProjectsKey(key); break;
    case Page::History: handleHistoryKey(key); break;
    default: break;
  }
}

void App::moveCursor(int delta) {
  dirty_ = true;
  if (guidePage()) {
    KeyEvent key;
    key.type = delta > 0 ? KeyType::Down : KeyType::Up;
    handleKey(key);
    return;
  }
  if (ui_.mode == PageState::Mode::Actions) {
    KeyEvent key;
    key.type = delta > 0 ? KeyType::Down : KeyType::Up;
    handleActionKey(key);
    return;
  }
  if (ui_.mode == PageState::Mode::Amount || ui_.mode == PageState::Mode::Adding || ui_.mode == PageState::Mode::Form ||
      ui_.mode == PageState::Mode::Storage || ui_.mode == PageState::Mode::Deleting || ui_.mode == PageState::Mode::Naming) {
    return;
  }
  const auto step = [delta](size_t current, size_t count) {
    if (count == 0) return size_t{0};
    const auto next = static_cast<long long>(min(current, count - 1)) + delta;
    return static_cast<size_t>(clamp<long long>(next, 0, static_cast<long long>(count) - 1));
  };
  if (ui_.mode == PageState::Mode::Counting) {
    KeyEvent key;
    key.type = delta > 0 ? KeyType::Down : KeyType::Up;
    handleCountKey(key);
    return;
  }
  if (page_ == Page::Import) {
    KeyEvent key;
    key.type = delta > 0 ? KeyType::Down : KeyType::Up;
    handleImportKey(key);
    return;
  }
  if (ui_.mode == PageState::Mode::TakingBack) {
    KeyEvent key;
    key.type = delta > 0 ? KeyType::Down : KeyType::Up;
    handleTakeBackKey(key);
    return;
  }
  if (page_ == Page::Settings) {
    moveSetting(delta);
  } else if (page_ == Page::Racks) {
    moveRackSlot(0, delta);
  } else if (page_ == Page::Projects) {
    KeyEvent key;
    key.type = delta > 0 ? KeyType::Down : KeyType::Up;
    if (ui_.mode == PageState::Mode::Buying) {
      handleBuyingAnswer(key);
      return;
    }
    if (ui_.mode == PageState::Mode::Browse) {
      handleProjectsKey(key);
      return;
    }
    const auto order = projectOrder();
    if (order.empty()) return;
    const auto at = find(order.begin(), order.end(), projects_.projectSelection);
    projects_.projectSelection = order[step(at == order.end() ? 0 : static_cast<size_t>(at - order.begin()), order.size())];
  } else if (page_ == Page::History) {
    const auto& stories = partStories();
    if (stories.empty()) return;
    const auto at = storyAt();
    // The row after the last change is the count before all of them.
    if (ui_.storyOpen) chooseStep(stories[at], step(stepAt(stories[at]), stories[at].steps.size() + 1));
    else chooseStory(step(at, stories.size()));
  } else {
    const auto order = partOrder();
    if (order.empty()) return;
    const auto at = find_if(order.begin(), order.end(), [&](size_t index) { return store_.items()[index].id == ui_.partId; });
    const auto next = at == order.end() ? 0 : step(static_cast<size_t>(at - order.begin()), order.size());
    const auto itemId = store_.items()[order[next]].id;
    if (ui_.open) selectPart(itemId, true);
    else ui_.partId = itemId;
  }
}

vector<App::PageAction> App::pageActions() const {
  auto* self = const_cast<App*>(this);
  vector<PageAction> actions;
  const auto press = [self](const char* key) { return [self, key] { self->pressKey(key); }; };
  const auto* item = page_ == Page::Stock || page_ == Page::Racks ? chosenPart() : nullptr;
  if (item != nullptr) {
    const auto facts = look::partFacts(*item);
    const auto name = look::fit(trim(facts.name() + " " + facts.rating), 18);
    actions.push_back({name, "Take", "t", press("t")});
    actions.push_back({name, "Set count", "a", press("a")});
    actions.push_back({name, "Move it somewhere else", "m", press("m")});
    actions.push_back({name, "Print a label", "p", press("p")});
    actions.push_back({name, "Edit", "e", press("e")});
    actions.push_back({name, "Copy it as a new part", {}, [self, id = item->id] {
                         if (const auto* part = self->store_.findById(id)) self->beginCopyOfPart(*part);
                       }});
    const auto link = [&](const string& label, const string& url, const string& what) {
      if (!url.empty()) actions.push_back({name, label, {}, [self, url, what] { self->openCurrentUrl(url, what); }});
    };
    link("Open the datasheet", item->datasheetUrl, "datasheet");
    link("Open the product page", item->productUrl, "product");
    for (const auto& source : item->vendorSources) {
      if (trim(source.productUrl) != trim(item->productUrl)) link("Open its page at " + vendorDisplayName(source.provider), trim(source.productUrl), "shop");
    }
    if (item->productUrl.empty() && !facts.number.empty()) link("Look for it at DigiKey", digiKeySearchUrl(facts.number), "shop");
    if (anyStoreConnected()) {
      actions.push_back({name, "Check the prices again", {}, [self, id = item->id] {
                           if (const auto* part = self->store_.findById(id)) self->beginOfferRefresh(*part);
                         }});
    }
    actions.push_back({name, "Delete", "Del", press("Del")});
  }
  if (page_ == Page::Stock) actions.push_back({"All parts", "Add parts", "n", press("n")});
  if (page_ == Page::Racks) {
    const string group = "Racks";
    actions.push_back({group, "Add a rack or organizer", "n", press("n")});
    if (const auto* rack = selectedRack()) {
      actions.push_back({group, "Print the label of " + rackTitle(*rack), {}, [self] { self->printSelectedRackLabel(); }});
      actions.push_back({group, "Change " + rackTitle(*rack), {}, [self] {
                           if (const auto* chosen = self->selectedRack()) self->beginStorage(chosen);
                         }});
      actions.push_back({group, "Delete " + rackTitle(*rack), {}, [self] { self->askRackDelete(); }});
    }
  }
  if (page_ == Page::Projects) {
    const bool open = projects_.analysisValid && projects_.view == BomView::Overview;
    const bool buying = buyingPage();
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
    const auto* project = open ? activeBomProject() : chosenProject();
    if (!buying && project != nullptr) {
      actions.push_back({group, "Delete " + look::fit(project->name, 30), {}, [self, id = project->id] { self->askProjectDelete(id); }});
    }
  }
  if (page_ == Page::History) addWholeChange(actions);
  actions.push_back({"Anywhere", "Undo the last change", "u", press("u")});
  const bool projectOpen = page_ == Page::Projects && projects_.analysisValid && projects_.view != BomView::List;
  if (!projectOpen || projects_.view == BomView::Choose) actions.push_back({"Anywhere", "Search", "/", press("/")});
  const auto& items = store_.items();
  const auto placed = count_if(items.begin(), items.end(), [&](const InventoryItem& each) { return isInSlot(each); });
  const auto counts = static_cast<int>(ui_.counting.counts.size());
  if (counts > 0) {
    actions.push_back({"Counting", "Save " + voiceCount(counts, "count", "counts"), {}, [self] { self->reviewCounts(); }});
    actions.push_back({"Counting", "Drop " + voiceCount(counts, "count", "counts"), {}, [self] {
                         self->ui_.counting = {};
                         self->setMessage("The counts are gone. Your stock is as it was", 5);
                       }});
  }
  if (placed > 0) {
    const auto* rack = page_ == Page::Racks ? selectedRack() : nullptr;
    actions.push_back({"Counting", "Count what is in " + (rack == nullptr ? string("the racks") : rackTitle(*rack)), {}, [self] { self->beginCount(true); }});
  }
  if (placed < static_cast<long>(items.size())) {
    actions.push_back({"Counting", placed == 0 ? "Count all parts" : "Count the parts outside racks", {}, [self] { self->beginCount(false); }});
  }
  if (!items.empty()) actions.push_back({"Now and then", "Save a checkpoint", {}, [self] { self->beginCheckpoint(); }});
  actions.push_back({"Now and then", "Save the list as a file", {}, [self] { self->exportInventory(); }});
  actions.push_back({"Now and then", "Back up everything", {}, [self] { self->backupData(); }});
  actions.push_back({"Now and then", "Settings", ",", press(",")});
  actions.push_back({"Now and then", "Close Inventatory", "q", press("q")});

  if (ui_.actionText.empty()) return actions;
  vector<PageAction> wanted;
  for (auto& action : actions) {
    if (containsInsensitive(action.label, trim(ui_.actionText))) wanted.push_back(move(action));
  }
  return wanted;
}

void App::pressKey(const string& name) {
  ui_.mode = PageState::Mode::Browse;
  KeyEvent key;
  key.type = KeyType::Character;
  if (name == "Enter") key.type = KeyType::Enter;
  else if (name == "Del") key.type = KeyType::Delete;
  else if (name == "Esc") key.type = KeyType::Escape;
  else {
    key.ch = name.front();
    key.text = name;
  }
  handlePageKey(key);
}

void App::drawActions(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  about.text = ui_.actionText;
  about.hint = "Type to find an action";
  about.typing = true;
  about.keys = {{"Up/Down", "choose"}, {"Enter", "do it"}, {"Esc", "close"}};
  const auto actions = pageActions();
  if (actions.empty()) {
    page.canvas.put(page.text, page.top + 1, "Nothing here is called that.", Ink::Muted);
    return;
  }
  const auto cursor = min(ui_.actionCursor, actions.size() - 1);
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
        self->ui_.actionCursor = index;
        KeyEvent key;
        key.type = KeyType::Enter;
        self->handleActionKey(key);
      });
    });
  }
  int scroll = 0;
  flow.draw(page, page.top, page.bottom, scroll);
}

void App::handleActionKey(const KeyEvent& key) {
  dirty_ = true;
  const auto actions = pageActions();
  if (key.type == KeyType::Escape) {
    ui_.mode = PageState::Mode::Browse;
  } else if (key.type == KeyType::Enter) {
    if (actions.empty()) return;
    const auto run = actions[min(ui_.actionCursor, actions.size() - 1)].run;
    ui_.mode = PageState::Mode::Browse;
    run();
  } else if (key.type == KeyType::Up || key.type == KeyType::Down) {
    if (actions.empty()) return;
    const auto last = actions.size() - 1;
    const auto at = min(ui_.actionCursor, last);
    ui_.actionCursor = key.type == KeyType::Down ? min(at + 1, last) : at == 0 ? 0 : at - 1;
  } else if (handleLine(key, ui_.actionText)) {
    ui_.actionCursor = 0;
  }
}

}  // namespace inventatory
