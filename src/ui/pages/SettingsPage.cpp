// Inventatory
// Shows the settings as one list, where a change counts at once and bigger things open in place.
//
// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"

#include "core/text/Voice.h"
#include "platform/system/Environment.h"
#include "ui/shared/AppUiShared.h"

#include <ftxui/screen/string.hpp>

#include <algorithm>
#include <cstdlib>

namespace inventatory {

using namespace std;
using look::Ink;

namespace {

constexpr int kNames = 20;  // from the start of the text to the names

// Which buttons stand in which row: they go on in the next one when there are many.
vector<vector<size_t>> buttonLines(const vector<SettingButton>& buttons) {
  vector<vector<size_t>> lines(1);
  int used = 0;
  for (size_t each = 0; each < buttons.size(); ++each) {
    const int width = ftxui::string_width(buttons[each].label) + 3;
    if (used + width > look::kColumnWidth - kNames - 8 && !lines.back().empty()) {
      lines.emplace_back();
      used = 0;
    }
    lines.back().push_back(each);
    used += width;
  }
  return lines;
}

int openSettingRows(const SettingRow& setting, bool small) {
  const auto rows = 1 + setting.facts.size() + 1 + buttonLines(setting.buttons).size() * 2 - 1;
  return static_cast<int>(rows) + (small ? 0 : 2);
}

}  // namespace

// Saves one change. The scanner, the printer and the data folder are told by the same code as ever.
bool App::changeSetting(const function<void(AppSettings&)>& change, const string& said) {
  settingsDraft_ = settings_;
  settingsDraft_.printerQueue = printerService_.configuredPrinter();
  change(settingsDraft_);
  message_.clear();
  const bool saved = saveSettingsDraft();
  if (saved) {
    if (messageSeverity_ == UiMessageSeverity::Success) message_.clear();
    if (message_.empty()) sayDone(said, false);
  } else {
    dropSettingDraft();
  }
  dirty_ = true;
  return saved;
}

void App::dropSettingDraft() {
  settingsDraft_ = settings_;
  settingsDraft_.printerQueue = printerService_.configuredPrinter();
  question_.clear();
  pendingRestoreBackupPath_.clear();
  pendingLargeBackupParent_.clear();
}

bool App::saidYes(const string& question) {
  dirty_ = true;
  if (answeredYes_ && question_ == question) {
    question_.clear();
    answeredYes_ = false;
    return true;
  }
  question_ = question;
  answeredYes_ = false;
  return false;
}

void App::answerYes(const function<void()>& action) {
  answeredYes_ = true;
  action();
  answeredYes_ = false;
}

optional<SettingQuestion> App::settingQuestion() const {
  auto* self = const_cast<App*>(this);
  const auto& action = question_;
  const auto starts = [&](const char* words) { return action.rfind(words, 0) == 0; };
  if (settingsDraft_.dataDirectory != settings_.dataDirectory) {
    const bool empty = folderTrouble(settingsDraft_.dataDirectory) != FolderTrouble::None;
    return SettingQuestion{empty ? "There is no inventory in this folder. Start a new, empty one there?"
                                 : "Open the inventory in this folder?",
                           action == "switch-with-scans"  ? outstandingScansText()
                           : !waitingCountsText().empty() ? waitingCountsText() + "."
                                                          : look::fit(fromHome(settingsDraft_.dataDirectory), 80),
                           [self] {
                             if (self->saveSettingsDraft() || self->question_ == "switch-with-scans") return;
                             self->dropSettingDraft();
                           }};
  }
  if (action == "restore-backup") {
    const auto parts = inventatoryBackupParts(pendingRestoreBackupPath_);
    const auto scans = outstandingScansText();
    const auto counts = waitingCountsText();
    return SettingQuestion{"Replace everything you have with this backup?",
                           !scans.empty()
                               ? scans
                               : (parts < 0 ? string() : "It has " + voiceCount(parts, "part", "parts") + ". ") +
                                     "You have " +
                                     voiceCount(static_cast<int>(store_.items().size()), "part", "parts") + " now." +
                                     (counts.empty() ? string() : " " + counts + "."),
                           [self] { self->restoreData(); }};
  }
  if (action == "large-backup")
    return SettingQuestion{"This backup is big. Save it anyway?",
                           "It needs about " + formatBytes(pendingLargeBackupBytes_) + " and can take a while.",
                           [self] { self->backupData(); }};
  if (action == "regenerate-token") {
    return SettingQuestion{"Make a new token?", "The scanner stops working with this computer until you pair it again.",
                           [self] { self->regenerateInventatoryScanToken(); }};
  }
  if (action == "clear-device") {
    const auto scans = outstandingScansText();
    return SettingQuestion{"Forget this scanner?", scans.empty() ? "You can pair it again later." : scans,
                           [self] { self->clearInventatoryScanPairing(); }};
  }
  if (starts("discard-device-events:")) {
    return SettingQuestion{"Drop the scans that couldn't be saved?",
                           "They never get into your stock, and you can't undo it.",
                           [self] { self->discardFailedDeviceEvents(); }};
  }
  if (starts("drop-held-scans:")) {
    const auto which = action.substr(16);
    const bool all = which.empty() || which.back() == ',';
    return SettingQuestion{all ? "Drop all older scans?" : "Drop this scan?",
                           "Your stock stays as it is, and you can't undo it.",
                           [self, id = all ? string() : which] { self->dropHeldScans(id); }};
  }
  if (starts("reveal-key-")) {
    return SettingQuestion{"Show the keys on the screen?", "Everybody who sees your screen can read them.",
                           [self, vendor = static_cast<VendorSetupVendor>(atoi(action.c_str() + 11))] {
                             self->requestVendorKeyReveal(vendor);
                           }};
  }
  return nullopt;
}

void App::openSettingRow(const string& id) {
  ui_.settings = {};
  ui_.settings.id = id;
  ui_.settings.open = !id.empty();
  ui_.mode = PageState::Mode::Browse;
}

void App::handleSettingsKey(const KeyEvent& key) {
  dirty_ = true;
  auto& state = ui_.settings;
  if (const auto question = settingQuestion()) {
    answerSettingQuestion(*question, key);
    return;
  }
  if (state.typing) {
    typeSettingSearch(key);
    return;
  }
  const auto all = settingRows();
  if (all.empty()) {
    if (key.type == KeyType::Escape) state.query.clear();
    else if (key.type == KeyType::Character && key.ch == '/') state.typing = ui_.lineChosen = true;
    return;
  }
  auto at = find_if(all.begin(), all.end(), [&](const SettingRow& each) { return each.id == state.id; });
  if (at == all.end()) {
    at = all.begin();
    state.open = false;
    state.editing = false;
  }
  const auto& setting = *at;
  if (state.editing) {
    editSetting(setting, key);
    return;
  }
  if (state.open && !setting.buttons.empty() &&
      handleOpenSettingKey(setting, static_cast<size_t>(at - all.begin()), key))
    return;
  switch (key.type) {
    case KeyType::Left:
    case KeyType::Right:
      if (setting.change) setting.change(key.type == KeyType::Right ? 1 : -1);
      break;
    case KeyType::Up:
    case KeyType::Down: moveSetting(key.type == KeyType::Down ? 1 : -1); break;
    case KeyType::Enter: enterSetting(setting); break;
    case KeyType::Escape:
      if (!state.query.empty()) state.query.clear();
      else goToPage(0);
      break;
    case KeyType::Character:
      if (key.ch == '/') {
        state.typing = ui_.lineChosen = true;
        state.open = false;
        hideVendorKeys();
      }
      if ((key.ch == 'p' || key.ch == 'P') && !setting.print.empty()) printWireLabel(string(setting.print));
      break;
    default: break;
  }
}

void App::answerSettingQuestion(const SettingQuestion& question, const KeyEvent& key) {
  const char ch = key.type == KeyType::Character ? static_cast<char>(asciiToLower(static_cast<unsigned char>(key.ch)))
                                                 : '\0';
  if (ch == 'y') {
    answerYes(question.yes);
  } else if (ch == 'x' || key.type == KeyType::Escape) {
    dropSettingDraft();
    message_.clear();
  }
}

void App::typeSettingSearch(const KeyEvent& key) {
  auto& state = ui_.settings;
  if (key.type == KeyType::Escape) state.query.clear();
  if (key.type == KeyType::Escape || key.type == KeyType::Enter) state.typing = false;
  else if (key.type == KeyType::Up || key.type == KeyType::Down) moveSetting(key.type == KeyType::Down ? 1 : -1);
  else if (handleLine(key, state.query)) state.id.clear();
}

void App::editSetting(const SettingRow& setting, const KeyEvent& key) {
  auto& state = ui_.settings;
  if (key.type == KeyType::Escape) {
    state.editing = false;
  } else if (key.type == KeyType::Enter) {
    const auto typed = state.edit.text;
    const auto save = setting.save;
    state.problem = save ? save(typed) : string();
    state.editing = !state.problem.empty();
  } else if (look::editText(state.edit, key, 120)) {
    state.problem.clear();
  }
}

// False when the key does the same as in a closed setting.
bool App::handleOpenSettingKey(const SettingRow& setting, size_t row, const KeyEvent& key) {
  auto& state = ui_.settings;
  const auto last = static_cast<int>(setting.buttons.size()) - 1;
  state.button = clamp(state.button, 0, last);
  switch (key.type) {
    case KeyType::Left:
    case KeyType::Right:
      state.button = clamp(state.button + (key.type == KeyType::Right ? 1 : -1), 0, last);
      return true;
    case KeyType::Enter: {
      message_.clear();
      const auto run = setting.buttons[static_cast<size_t>(state.button)].run;
      const auto id = state.id;
      run();
      // A scan that was counted is gone from the list, and the next one is closed. Another Enter only opens it.
      const auto rows = settingRows();
      const bool gone = none_of(rows.begin(), rows.end(), [&](const SettingRow& each) { return each.id == id; });
      if (gone && state.id == id && !rows.empty()) {
        state.id = rows[min(row, rows.size() - 1)].id;
        state.open = false;
        state.button = 0;
      }
      return true;
    }
    case KeyType::Escape:
      state.open = false;
      hideVendorKeys();
      return true;
    default: return false;
  }
}

void App::enterSetting(const SettingRow& setting) {
  auto& state = ui_.settings;
  state.id = setting.id;
  if (setting.save) {
    state.editing = true;
    state.problem.clear();
    state.edit.set(setting.text, true);
  } else if (setting.change) {
    setting.change(1);
  } else if (setting.enter) {
    setting.enter();
  } else if (!setting.buttons.empty()) {
    state.open = true;
    state.button = 0;
  }
}

void App::moveSetting(int by) {
  const auto all = settingRows();
  auto& state = ui_.settings;
  if (all.empty() || state.editing) return;
  const auto at = find_if(all.begin(), all.end(), [&](const SettingRow& each) { return each.id == state.id; });
  const auto now = at == all.end() ? 0 : static_cast<int>(at - all.begin());
  state.id = all[static_cast<size_t>(clamp(now + by, 0, static_cast<int>(all.size()) - 1))].id;
  state.open = false;
  state.button = 0;
  hideVendorKeys();
  dirty_ = true;
}

void App::clickSetting(const string& id, bool chosen) {
  if (chosen) {
    handleSettingsKey({KeyType::Enter, '\0', {}});
    return;
  }
  ui_.settings.id = id;
  ui_.settings.open = false;
  ui_.settings.editing = false;
  hideVendorKeys();
  dirty_ = true;
}

vector<look::KeyHint> App::settingKeys(const SettingRow& chosen, bool open) const {
  const auto& state = ui_.settings;
  if (state.typing) return {{"Up/Down", "choose"}, {"Enter", "done"}, {"Esc", "all settings"}};
  if (state.editing) return {{"Enter", chosen.id == "wire" ? "print" : "save"}, {"Esc", "cancel"}};
  if (open) return {{"Left/Right", "choose"}, {"Enter", "do it"}, {"Esc", "close"}};
  vector<look::KeyHint> keys = {{"Up/Down", "choose"},
                                {"Enter", chosen.buttons.empty() || chosen.change ? "change" : "open"},
                                {"/", "search"}};
  if (!chosen.print.empty()) {
    keys.push_back({"p", "print it"});
    keys.push_back({"Left/Right", "move it"});
  }
  keys.push_back({"Esc", "close"});
  return keys;
}

// `first` is the first setting of its group, and `here` is the one that is chosen.
void App::drawSettingLine(look::PageCanvas& page, int y, const SettingRow& setting, bool first, bool here) const {
  auto& canvas = page.canvas;
  const auto& state = ui_.settings;
  if (first) canvas.put(page.text, y, setting.group, setting.group == "Needs you" ? Ink::Warn : Ink::Muted);
  const int names = page.text + kNames;
  canvas.put(names, y, look::fit(setting.name, 44), Ink::Text, here);
  if (here && state.editing) {
    const int width = setting.text.find_first_not_of("0123456789") == string::npos && !setting.text.empty() ? 10 : 30;
    const int from = names + 32;
    page.editField(from, y, width, state.edit, true);
    canvas.put(from + width + 1, y,
               look::fit(state.problem.empty() ? setting.hint : state.problem, page.right - from - width),
               state.problem.empty() ? Ink::Muted : Ink::Warn);
  } else {
    const int room = page.right - names - min(ftxui::string_width(setting.name), 44) - 2;
    canvas.putRight(page.right, y, look::fit(setting.value, max(8, room)), setting.ink);
  }
}

void App::drawSettingButtons(look::PageCanvas& page, int y, const SettingRow& setting) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  for (const auto& line : buttonLines(setting.buttons)) {
    int x = page.text + kNames;
    for (const auto each : line) {
      const auto& button = setting.buttons[each];
      const bool chosen = static_cast<int>(each) == ui_.settings.button;
      const string id = "do." + to_string(each);
      const int width = ftxui::string_width(button.label) + 2;
      canvas.fill(x, y, width, 1, chosen ? Ink::Lit : canvas.hovered(id) ? Ink::Selected : Ink::Raised);
      canvas.put(x + 1, y, button.label, chosen ? Ink::LitText : Ink::Text, chosen);
      canvas.click(x, y, width, 1, id, [self, each] {
        self->ui_.settings.button = static_cast<int>(each);
        self->handleSettingsKey({KeyType::Enter, '\0', {}});
      });
      x += width + 1;
    }
    y += 2;
  }
}

void App::drawOpenSetting(look::PageCanvas& page, int y, const SettingRow& setting, bool first) const {
  const int lead = page.small ? 0 : 1;
  page.opened(y, openSettingRows(setting, page.small));
  y += lead;
  drawSettingLine(page, y++, setting, first, true);
  const int names = page.text + kNames;
  for (const auto& [name, words] : setting.facts) {
    page.canvas.put(names, y, name, Ink::Muted);
    const int from = name.empty() ? names : names + 19;
    page.canvas.put(from, y, look::fit(words, page.right - from + 1), Ink::Second);
    ++y;
  }
  drawSettingButtons(page, y + 1, setting);
}

void App::drawSettings(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto& state = ui_.settings;
  about.text = state.query;
  about.typing = state.typing;
  about.hint = "Search a setting";
  if (const auto question = settingQuestion()) {
    about.keys = {{"y", "yes"}, {"x", "no"}};
    page.opened(page.top, 6, Ink::Warn);
    canvas.put(page.text, page.top + 1, look::fit(question->words, 86), Ink::Text, true);
    canvas.put(page.text, page.top + 2, look::fit(question->more, 86), Ink::Muted);
    page.buttons(page.text, page.top + 4, {{"Yes", "y", look::ButtonKind::Main}, {"No", "x"}});
    return;
  }
  const auto all = settingRows();
  if (all.empty()) {
    about.keys = {{"/", "search"}, {"Esc", "all settings"}};
    canvas.put(page.text, page.top, "No setting has this name.", Ink::Text, true);
    return;
  }
  const auto found = find_if(all.begin(), all.end(), [&](const SettingRow& each) { return each.id == state.id; });
  const size_t cursor = found == all.end() ? 0 : static_cast<size_t>(found - all.begin());
  const bool open = state.open && found != all.end() && !all[cursor].buttons.empty();
  about.keys = settingKeys(all[cursor], open);

  look::Flow flow;
  const int lead = page.small ? 0 : 1;
  for (size_t index = 0; index < all.size(); ++index) {
    const auto& setting = all[index];
    const bool first = index == 0 || all[index - 1].group != setting.group;
    const bool here = index == cursor;
    if (first && index > 0) flow.gap(1);
    if (here && open) {
      const int height = openSettingRows(setting, page.small);
      if (!first) flow.gap(lead);
      flow.cursorInNext(0, height - 1);
      flow.add(height, [this, &page, &setting, first](int y) { drawOpenSetting(page, y, setting, first); });
      if (index + 1 < all.size() && all[index + 1].group == setting.group) flow.gap(lead);
      continue;
    }
    if (here) flow.cursorInNext(0, 0);
    flow.add(
        1,
        [this, self, &page, &setting, first, here](int y) {
          auto& grid = page.canvas;
          const string id = "setting." + setting.id;
          if (here || grid.hovered(id)) grid.fill(page.left, y, look::kColumnWidth, 1, Ink::Panel);
          if (here) grid.fill(page.left, y, 1, 1, Ink::Accent);
          drawSettingLine(page, y, setting, first, here);
          grid.click(page.left, y, look::kColumnWidth, 1, id,
                     [self, id = setting.id, here] { self->clickSetting(id, here); });
        },
        true);
  }
  const int below = flow.draw(page, page.top, page.bottom - 1, state.scroll);
  if (below > 0) canvas.put(page.text, page.bottom, to_string(below) + " more", Ink::Dim);
}

}  // namespace inventatory
