// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// One question at a time: the first start, setting up a store or the scanner, an update, a typed path, and an inventory
// that can't be opened. The pages behind them handle the keys, and here they all get the same look.

#include "App.h"

#include "app/UpdateWizardPresentation.h"
#include "core/text/Voice.h"
#include "ui/shared/AppUiShared.h"

#include <ftxui/screen/string.hpp>

#include <algorithm>
#include <mutex>

namespace inventatory {

using namespace std;
using look::Ink;

namespace {

using Main = look::ButtonKind;

string stepOf(int step, int count) { return to_string(step) + " of " + to_string(count); }

// The end of a path says more than its start.
string fitPath(const string& path, int columns) {
  if (ftxui::string_width(path) <= columns) return path;
  const auto glyphs = ftxui::Utf8ToGlyphs(path);
  string end;
  for (size_t at = glyphs.size() - static_cast<size_t>(columns - 1); at < glyphs.size(); ++at) end += glyphs[at];
  return "…" + end;
}

}  // namespace

optional<App::GuidePage> App::guidePage() const {
  GuidePage guide;
  if (inventoryRecoveryRequired_) return recoveryGuide();
  if (inputMode_ == InputMode::PathEntry) {
    guide.job = "Choose a file or folder";
    guide.title = pathPrompt_.label;
    guide.lines = {{"The file window of your computer can't open here, so type the whole path.", Ink::Muted}};
    if (!pathPromptConfirm_.empty()) {
      guide.lines.push_back({pathPrompt_.kind == PathKind::SaveFile
                                 ? "There is a file with this name already. Press Enter again to replace it."
                                 : "That folder doesn't exist yet. Press Enter again to make it.",
                             Ink::Warn});
    }
    guide.label = "Path";
    guide.typed = inputBuffer_;
    guide.typing = true;
    guide.buttons = {{"Use it", "Enter", Main::Main}, {"Cancel", "Esc"}};
    return guide;
  }
  if (inputMode_ == InputMode::ExitConfirmation) {
    guide.job = "Close Inventatory";
    guide.title = "Your last change isn't saved yet";
    guide.warns = true;
    guide.lines = {{persistenceError_.empty() ? string("The disk didn't take it.") : persistenceError_, Ink::Second}};
    if (inventorySaver_.status() == InventorySaveStatus::Conflict)
      guide.lines = {{"Another program changed your inventory, so it can't be saved any more.", Ink::Second}};
    else guide.buttons = {{"Try to save it again", "s", Main::Main}};
    guide.buttons.push_back({"Close without it", "d"});
    guide.buttons.push_back({"Stay here", "Esc"});
    return guide;
  }
  switch (page_) {
    case Page::Onboarding: return firstStartGuide();
    case Page::ScanSetup: return scannerGuide();
    case Page::VendorSetup: return storeGuide();
    case Page::Update: return updateGuide();
    default: return nullopt;
  }
}

App::GuidePage App::firstStartGuide() const {
  GuidePage guide;
  guide.job = "First start";
  guide.leave = "skip the rest";
  constexpr int kSteps = 4;
  switch (onboardingStep_) {
    case OnboardingStep::Welcome:
      guide.title = "Welcome to Inventatory";
      guide.lines = {{"It knows which parts you have and where they are. Four questions and you can start.",
                      Ink::Second},
                     {"Once a day it asks GitHub for a new version. You can turn that off in the settings.",
                      Ink::Muted}};
      guide.buttons = {{"Start", "Enter", Main::Main}};
      break;
    case OnboardingStep::DataFolder:
      guide.note = stepOf(1, kSteps);
      guide.title = "Where should your inventory be kept?";
      guide.lines = {{fitPath(dataPath_.u8string(), 86), Ink::Text},
                     {"Everything you add is in this folder, on this computer.", Ink::Muted}};
      guide.buttons = {{"Use this folder", "Enter", Main::Main}, {"Choose another one", "b"}};
      break;
    case OnboardingStep::Currency: {
      guide.note = stepOf(2, kSteps);
      guide.title = "Which currency do you pay in?";
      guide.lines = {{"Prices from DigiKey, TME and Mouser are shown in it.", Ink::Muted}};
      const auto current = sharedVendorCurrency(settings_);
      guide.buttons = {{"EUR", "e"}, {"PLN", "p"}, {"USD", "u"}};
      for (auto& button : guide.buttons) {
        if (button.label != (current.empty() ? "EUR" : current)) continue;
        button.kind = Main::Main;
        button.key = "Enter";
      }
      break;
    }
    case OnboardingStep::BackgroundService:
      guide.note = stepOf(3, kSteps);
      guide.title = "Should Inventatory keep running when you close it?";
      guide.lines = {{"Then the scanner can count parts and print labels while the window is closed.", Ink::Second},
                     {"It starts together with your computer.", Ink::Muted}};
      guide.buttons = {{"Yes", "y", Main::Main}, {"No", "x"}};
      break;
    case OnboardingStep::ScanR1:
      guide.note = stepOf(4, kSteps);
      guide.title = "Do you have the Inventatory scanner?";
      guide.lines = {{"Turn it on and keep it close. You also need the name and password of your Wi-Fi.", Ink::Muted}};
      guide.buttons = {{"Yes, set it up", "y", Main::Main}, {"No", "x"}};
      break;
  }
  return guide;
}

App::GuidePage App::scannerGuide() const {
  GuidePage guide;
  guide.job = "Setting up the scanner";
  guide.leave = "stop";
  constexpr int kSteps = 5;
  const auto field = [&](int step, const char* title, const char* words, const char* label, bool secret) {
    guide.note = stepOf(step, kSteps);
    guide.title = title;
    guide.lines = {{ui_.lineChosen ? "Press Enter to keep it, or type a new one." : words, Ink::Muted}};
    guide.label = label;
    guide.typed = secret ? string(ftxui::Utf8ToGlyphs(inputBuffer_).size(), '*') : inputBuffer_;
    guide.typing = true;
    guide.buttons = {{"Next", "Enter", Main::Main}};
  };
  switch (scanSetupStep_) {
    case ScanSetupStep::Introduction:
      guide.title = "Turn on the scanner and keep it close";
      guide.lines = {{"It gets your Wi-Fi over Bluetooth, so turn on Bluetooth on this computer too.", Ink::Second},
                     {"You need the name and password of your Wi-Fi, and the code on the scanner's screen.",
                      Ink::Muted}};
      guide.buttons = {{"Start", "Enter", Main::Main}};
      break;
    case ScanSetupStep::WifiName:
      field(1, "What is the name of your Wi-Fi?", "It has to be the network that this computer is in.", "Wi-Fi", false);
      break;
    case ScanSetupStep::WifiPassword:
      field(2, "And the password?", "Leave it empty if the network has none.", "Password", true);
      break;
    case ScanSetupStep::PairingCode:
      field(3, "Which code does the scanner show?", "Six digits on its screen.", "Code", false);
      break;
    case ScanSetupStep::FindScanner: {
      guide.note = stepOf(4, kSteps);
      const auto devices = bleProvisioning_.devices();
      guide.title = devices.empty() ? "Looking for the scanner..." : "Is this your scanner?";
      guide.lines = {{devices.empty() ? "It has to be on, close to you, and not set up yet."
                                      : "Choose it with Up and Down if there are more.",
                      Ink::Muted}};
      for (const auto& device : devices)
        guide.rows.push_back({device.name, device.rssi == 0 ? string() : "signal " + to_string(device.rssi) + " dBm"});
      guide.row = static_cast<int>(bleSetupSelection_);
      if (!devices.empty()) guide.buttons.push_back({"Yes, this one", "Enter", Main::Main});
      guide.buttons.push_back({"Look again", "r"});
      break;
    }
    case ScanSetupStep::Confirm: {
      guide.note = stepOf(5, kSteps);
      const auto devices = bleProvisioning_.devices();
      guide.rows = {{"Scanner",
                     bleSetupSelection_ < devices.size() ? devices[bleSetupSelection_].name : string("None chosen")},
                    {"Wi-Fi", bleWifiSsid_},
                    {"Password", bleWifiPassword_.empty() ? string("None") : string("********")},
                    {"Code", blePairingCode_}};
      const bool saving = scannerPairingUnsaved_ || scannerConfigSavePending_ || scannerCredentialSavePending_;
      if (bleProvisionRunning()) {
        guide.title = "Sending it to the scanner...";
        guide.lines = {{"This can take a minute. Keep the scanner close.", Ink::Muted}};
      } else if (saving) {
        guide.title = "The scanner has it, but this computer couldn't save it";
        guide.warns = true;
        guide.buttons = {{"Try to save it again", "R", Main::Main}};
      } else {
        const bool asks = question_ == "pair-with-scans";
        const bool failed = !asks && !bleSetupMessage_.empty();
        guide.title = asks ? "Pair it anyway?" : failed ? "That didn't work" : "Send this to the scanner?";
        guide.warns = asks || failed;
        if (failed) guide.lines = {{bleSetupMessage_, Ink::Second}};
        if (asks) guide.lines = {{outstandingScansText() + ".", Ink::Warn}};
        if (asks) guide.buttons = {{"Yes, pair it", "y", Main::Main}, {"No", "x"}};
        else guide.buttons = {{failed ? "Send it again" : "Send it", "Enter", Main::Main}, {"Change something", "e"}};
      }
      break;
    }
    case ScanSetupStep::Complete:
      if (bleSetupOutcomeUncertain_) {
        guide.title = "The scanner didn't answer at the end";
        guide.warns = true;
        guide.lines = {{"It may be set up all the same. If it isn't online in a minute, start again.", Ink::Second}};
      } else {
        guide.title = "The scanner is joining your Wi-Fi";
        guide.lines = {{"It connects by itself. The top right corner says when it's online.", Ink::Second}};
      }
      guide.buttons = {{"Done", "Enter", Main::Main}};
      break;
  }
  return guide;
}

App::GuidePage App::storeGuide() const {
  struct Field {
    const char* name;
    const char* title;
    const char* words;
    bool secret;
  };
  static const vector<Field> kDigiKey = {
      {"Client ID", "Paste the client ID", "DigiKey shows it on the page of your application.", false},
      {"Client secret", "Paste the client secret", "It is next to the client ID.", true},
      {"Account ID", "Do you have an account ID?", "Only if DigiKey gave you one. Leave it empty if not.", false}};
  static const vector<Field> kTme = {{"Token", "Paste the token", "TME shows it on the page of your application.",
                                      true},
                                     {"Application secret", "Paste the application secret", "It is next to the token.",
                                      true}};
  static const vector<Field> kMouser = {
      {"API key", "Paste the API key", "Mouser sends you the key for its Search API.", true}};
  const bool digiKey = vendorSetupVendor_ == VendorSetupVendor::DigiKey;
  const auto& fields = digiKey ? kDigiKey : vendorSetupVendor_ == VendorSetupVendor::Tme ? kTme : kMouser;
  const string name = digiKey ? "DigiKey" : vendorSetupVendor_ == VendorSetupVendor::Tme ? "TME" : "Mouser";
  const int count = static_cast<int>(fields.size());

  GuidePage guide;
  guide.job = "Connecting " + name;
  guide.leave = "cancel";
  if (vendorSetupStep_ == 0) {
    guide.title = "You need a key from " + name;
    guide.lines = {{digiKey ? "Make an application on developer.digikey.com and copy its client ID and secret."
                    : vendorSetupVendor_ == VendorSetupVendor::Tme
                        ? "Make an application on developers.tme.eu and copy its token and secret."
                        : "Ask for a Search API key in your Mouser account and copy it.",
                    Ink::Second},
                   {"It is free. The key stays on this computer, in its password store.", Ink::Muted}};
    guide.buttons = {{"I have it", "Enter", Main::Main}, {"How to get it \u2197", "h"}};
    return guide;
  }
  if (vendorSetupStep_ <= count) {
    const auto& field = fields[static_cast<size_t>(vendorSetupStep_ - 1)];
    guide.note = stepOf(vendorSetupStep_, count);
    guide.title = field.title;
    guide.lines = {{ui_.lineChosen ? "Press Enter to keep it, or type a new one." : field.words, Ink::Muted}};
    guide.label = field.name;
    guide.typed = field.secret ? string(min<size_t>(inputBuffer_.size(), 60), '*') : inputBuffer_;
    guide.typing = true;
    guide.buttons = {{"Next", "Enter", Main::Main}};
    return guide;
  }
  guide.title = "Connect " + name + " with this?";
  for (size_t index = 0; index < fields.size(); ++index) {
    string value = "********";
    if (!fields[index].secret) value = index == 0 ? settingsDraft_.digiKeyClientId : settingsDraft_.digiKeyAccountId;
    guide.rows.push_back({fields[index].name, value.empty() ? string("None") : value});
  }
  guide.buttons = {{"Connect " + name, "Enter", Main::Main}};
  return guide;
}

App::GuidePage App::updateGuide() const {
  GuidePage guide;
  guide.job = "Update";
  guide.leave = "cancel";
  const string next = updatePackage_.has_value() ? updatePackage_->release.latestVersion : string();
  switch (updateStep_) {
    case UpdateWizardStep::Preparing:
      guide.title = "Looking for the newest version...";
      guide.buttons = {{"Cancel", "Esc"}};
      break;
    case UpdateWizardStep::Preview:
      guide.title = "Update to " + next + "?";
      guide.lines = {
          {"You have " + softwareVersion() + ". Inventatory closes for a moment and opens again.", Ink::Muted}};
      if (updatePackage_.has_value()) guide.notes = previewNotes(updatePackage_->release.releaseNotes);
      guide.buttons = {{"Update", "Enter", Main::Main}, {"Not now", "Esc"}};
      break;
    case UpdateWizardStep::Downloading: {
      guide.title = "Downloading " + next;
      if (updateDownloadState_ != nullptr) {
        lock_guard<mutex> lock(updateDownloadState_->mutex);
        const auto done = updateDownloadState_->downloadedBytes;
        const auto total = updateDownloadState_->totalBytes;
        const auto speed = updateDownloadState_->bytesPerSecond;
        guide.lines = {
            {formatBytes(done) + (total == 0 ? string() : " of " + formatBytes(total)) +
                 (speed > 0.0 && total > 0 ? ", " + formatEta(updateEtaSeconds(done, total, speed)) : string()),
             Ink::Second}};
        if (total > 0) guide.progress = min(1.0, static_cast<double>(done) / static_cast<double>(total));
      }
      guide.buttons = {{"Cancel", "Esc"}};
      break;
    }
    case UpdateWizardStep::Verifying:
      guide.leave.clear();
      guide.title = "Checking the download...";
      guide.lines = {{"It has to be exactly the file that was released.", Ink::Muted}};
      break;
    case UpdateWizardStep::HandingOff:
      guide.leave.clear();
      guide.title = "Installing...";
      guide.lines = {{"Inventatory closes now and opens again with the new version.", Ink::Muted}};
      break;
    case UpdateWizardStep::Complete:
      guide.leave = "close";
      guide.title = "You have " + (updateCompletionVersion_.empty() ? softwareVersion() : updateCompletionVersion_) +
                    " now";
      guide.notes = updateCompletionNotes_;
      guide.buttons = {{"Continue", "Enter", Main::Main}};
      break;
    case UpdateWizardStep::Failed:
      guide.leave = "back";
      guide.title = "The update didn't work";
      guide.warns = true;
      guide.lines = {
          {updateError_.empty() ? string("You still have the version from before.") : updateError_, Ink::Second}};
      guide.buttons = {{"Try again", "r", Main::Main}, {"Back", "Esc"}};
      break;
  }
  return guide;
}

App::GuidePage App::recoveryGuide() const {
  GuidePage guide;
  guide.job = "Inventatory";
  guide.leave = "close Inventatory";
  guide.warns = true;
  if (inputMode_ == InputMode::PathEntry) {
    guide.title = pathPrompt_.label;
    guide.lines = {{"The file window of your computer can't open here, so type the whole path.", Ink::Muted}};
    guide.label = "Path";
    guide.typed = inputBuffer_;
    guide.typing = true;
    guide.leave = "cancel";
    guide.buttons = {{"Use it", "Enter", Main::Main}};
    return guide;
  }
  if (recoveryQuestion_) {
    guide.leave = "no";
    const auto parts = recoveryQuestion_->parts;
    if (recoveryQuestion_->target.empty()) {
      guide.title = "There is no inventory in this folder. Start a new, empty one there?";
      guide.lines = {{fitPath(recoveryQuestion_->folder.u8string(), 86), Ink::Text}};
      guide.buttons = {{"Yes, start a new one", "y", Main::Main}, {"No", "x"}};
    } else {
      guide.title = (parts < 0 ? string("This is a backup.")
                               : "This is a backup with " + voiceCount(parts, "part", "parts") + ".") +
                    " Bring it back into a new folder?";
      guide.lines = {{fitPath(recoveryQuestion_->target.u8string(), 86), Ink::Text},
                     {"The old folder stays as it is.", Ink::Muted}};
      guide.buttons = {{"Yes, bring it back", "y", Main::Main}, {"No", "x"}};
    }
    return guide;
  }
  // After a restore the message ends with what to do, and the other ones with "It wasn't changed".
  string hint = persistenceError_ == inventoryRecoveryDetail_
                    ? "Inventatory stays closed so that nothing gets lost."
                    : "Nothing was changed. Inventatory stays closed so that nothing gets lost.";
  switch (folderTrouble_) {
    case FolderTrouble::Missing:
    case FolderTrouble::NoInventory:
      guide.title = folderTrouble_ == FolderTrouble::Missing ? "Your inventory folder is gone"
                                                             : "There is no inventory in your folder";
      hint = "Is it on a drive? Plug the drive in, and Inventatory opens it by itself.";
      break;
    case FolderTrouble::NoAccess:
      guide.title = "You aren't allowed to open this inventory";
      hint = "It may belong to another user of this computer.";
      break;
    case FolderTrouble::Unreachable:
      guide.title = "Your inventory folder doesn't answer";
      hint = "Is it on a drive or in the network? Inventatory opens it as soon as it answers.";
      break;
    case FolderTrouble::None: guide.title = "Your inventory can't be opened"; break;
  }
  guide.lines = {{inventoryRecoveryDetail_, Ink::Second}, {hint, Ink::Muted}};
  guide.buttons = {{"Open another folder or a backup", "d", Main::Main}};
  return guide;
}

void App::drawGuide(look::PageCanvas& page, look::FrameText& about, const GuidePage& guide) const {
  auto& canvas = page.canvas;
  about.pages = false;
  about.state.clear();
  about.searchable = false;
  about.text = guide.job;
  about.note = guide.note;
  about.keys.clear();
  for (const auto& button : guide.buttons) {
    // "Use it" is "use it" in a sentence, but "EUR" and "I have it" stay as they are.
    const bool word = button.label.size() > 1 && button.label[1] >= 'a' && button.label[1] <= 'z';
    if (button.key != "Esc")
      about.keys.push_back(
          {button.key, word ? toLower(button.label.substr(0, 1)) + button.label.substr(1) : button.label});
  }
  if (!guide.leave.empty()) about.keys.push_back({"Esc", guide.leave});

  // The long ones wrap: a message can name a file with its whole path.
  constexpr int kRoom = 86;
  vector<pair<string, Ink>> lines;
  for (const auto& [words, ink] : guide.lines) {
    for (const auto& line : wrapText(words, kRoom)) lines.emplace_back(line, ink);
  }
  const int lead = page.small ? 0 : 1;
  const int rows = static_cast<int>(guide.rows.size());
  const bool field = !guide.label.empty();
  int height = lead * 2 + 1 + static_cast<int>(lines.size());
  if (rows > 0) height += 1 + rows;
  if (field) height += 2;
  if (guide.progress) height += 2;
  if (!guide.buttons.empty()) height += 2;
  page.opened(page.top, height, guide.warns ? Ink::Warn : Ink::Accent);
  int y = page.top + lead;
  canvas.put(page.text, y++, look::fit(guide.title, 86), Ink::Text, true);
  for (const auto& [words, ink] : lines) canvas.put(page.text, y++, words, ink);
  if (rows > 0) {
    ++y;
    for (int row = 0; row < rows; ++row, ++y) {
      const auto& [name, value] = guide.rows[static_cast<size_t>(row)];
      const bool here = row == guide.row;
      if (here) canvas.fill(page.text - 1, y, 60, 1, Ink::Selected);
      canvas.put(page.text, y, look::fit(name, 30), here ? Ink::Text : guide.row < 0 ? Ink::Muted : Ink::Second, here);
      canvas.put(page.text + (guide.row < 0 ? 14 : 34), y, look::fit(value, 56), Ink::Second);
    }
  }
  if (field) {
    ++y;
    canvas.put(page.text, y, guide.label, Ink::Text, true);
    const int from = page.text + max(14, ftxui::string_width(guide.label) + 2);
    look::TextEdit edit;
    edit.set(guide.typed);
    page.editField(from, y++, page.right - from + 1, edit, guide.typing);
  }
  if (guide.progress) {
    ++y;
    const int full = page.right - page.text + 1;
    canvas.fill(page.text, y, full, 1, Ink::Raised);
    canvas.fill(page.text, y++, max(1, static_cast<int>(full * *guide.progress)), 1, Ink::Lit);
  }
  if (!guide.buttons.empty()) page.buttons(page.text, y + 1, guide.buttons);

  if (guide.notes.empty()) return;
  const int top = page.top + height + 1;
  page.heading(top, "What is new");
  const auto notes = formatUpdateNotes(guide.notes, 82);
  const int room = page.bottom - top - 1;
  const int count = static_cast<int>(notes.size());
  updateNotesEnd_ = static_cast<size_t>(max(0, count - room));
  const int from = static_cast<int>(min(updateNotesScroll_, updateNotesEnd_));
  for (int row = 0; row < room && from + row < count; ++row) {
    const auto& note = notes[static_cast<size_t>(from + row)];
    const bool head = note.kind == UpdateNoteLineKind::Heading;
    const int indent = note.kind == UpdateNoteLineKind::BulletStart          ? 2
                       : note.kind == UpdateNoteLineKind::BulletContinuation ? 4
                                                                             : 0;
    canvas.put(page.text + indent, top + 2 + row, look::fit(note.text, 86 - indent), head ? Ink::Text : Ink::Second,
               head);
  }
  if (count > room) about.keys.insert(about.keys.begin() + 1, {"Up/Down", "read"});
}

}  // namespace inventatory
