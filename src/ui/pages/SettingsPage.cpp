// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The settings: one list, where a change counts at once and bigger things open in place.

#include "App.h"

#include "core/inventory/SameNameParts.h"
#include "core/inventory/VendorBagCode.h"
#include "core/text/Voice.h"
#include "core/vendor/VendorRateLimits.h"
#include "label_printer/symbols/RackSymbols.h"
#include "platform/system/Environment.h"
#include "app/settings/SettingsNotice.h"
#include "ui/shared/AppUiShared.h"

#include <ftxui/screen/string.hpp>

#include <algorithm>
#include <cstdlib>
#include <limits>

namespace inventatory {

using namespace std;
using look::Ink;

namespace {

constexpr int kNames = 20;  // from the start of the text to the names

string onOff(bool on) { return on ? "On" : "Off"; }

string fromHome(const filesystem::path& path) {
  auto text = path.u8string();
  const auto prefix = environmentValue("HOME").value_or("");
  if (!prefix.empty() && text.rfind(prefix, 0) == 0 && (text.size() == prefix.size() || text[prefix.size()] == '/')) {
    text = "~" + text.substr(prefix.size());
  }
  return text;
}

string oneLine(const string& code) {
  string shown;
  for (const unsigned char ch : code) shown.push_back(ch < 0x20 || ch == 0x7f ? ' ' : static_cast<char>(ch));
  return trim(shown);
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

vector<App::SettingRow> App::settingRows() const {
  auto* self = const_cast<App*>(this);
  vector<SettingRow> all;
  const auto add = [&](const char* group, const char* id, string name, string value, Ink ink = Ink::Second) -> SettingRow& {
    SettingRow setting;
    setting.group = group;
    setting.id = id;
    setting.name = move(name);
    setting.value = move(value);
    setting.ink = ink;
    all.push_back(move(setting));
    return all.back();
  };
  const auto toggle = [&](const char* group, const char* id, string name, bool AppSettings::*member) {
    const bool on = settings_.*member;
    auto& setting = add(group, id, name, onOff(on), on ? Ink::Text : Ink::Muted);
    setting.change = [self, member, name, on](int) {
      self->changeSetting([member, on](AppSettings& draft) {
        draft.*member = !on;
        if (member == &AppSettings::backgroundServiceEnabled) draft.backgroundConsentAsked = true;
      }, name + ": " + onOff(!on));
    };
  };

  // Scans that wait for an answer. They change the stock, so each of them is opened before anything happens.
  size_t held = 0;
  size_t failed = 0;
  for (const auto& record : deviceEventRecords_) {
    if (deviceSyncEventFailed(record)) ++(deviceSyncEventHeld(record) ? held : failed);
  }
  const auto whatWasScanned = [this](const DeviceSyncEventRecord& record) {
    string name = oneLine(record.event.code);
    if (const auto* item = store_.findByMachineCode(record.event.code)) {
      name = look::partFacts(*item).name();
    } else if (const auto bag = recognizeVendorBagCode(record.event.code)) {
      const auto& number = bag->manufacturerPartNumber.empty() ? bag->providerProductNumber : bag->manufacturerPartNumber;
      if (!number.empty()) name = number;
    }
    return (record.event.value > 0 ? "+" : "") + to_string(record.event.value) + " of " + look::fit(name, 34);
  };
  constexpr size_t kListed = 8;
  if (held > 0) {
    auto& every = add("Needs you", "held", "Older scans", to_string(held) + " to check", Ink::Warn);
    every.facts = {{"", "The scanner made them before it was paired here, or before a backup was restored."}};
    every.buttons = {{"Count all of them", [self] { self->applyHeldScans({}); }}, {"Drop all of them", [self] { self->dropHeldScans({}); }}};
    size_t listed = 0;
    for (auto entry = deviceEventRecords_.rbegin(); entry != deviceEventRecords_.rend() && listed < kListed; ++entry) {
      const auto& record = *entry;
      if (!deviceSyncEventHeld(record)) continue;
      ++listed;
      const auto* item = store_.findByMachineCode(record.event.code);
      auto& scan = add("Needs you", ("held." + record.event.eventId).c_str(), "  " + whatWasScanned(record),
                       nowTimestampString(record.receivedAt).substr(5), item == nullptr ? Ink::Muted : Ink::Second);
      if (item != nullptr) {
        scan.facts = {{"In stock now", to_string(item->quantity)}};
        if (const auto detail = sameNameDetail(*item, store_.items(), store_.racks()); !detail.empty()) scan.facts.push_back({"Which one", detail});
      }
      scan.buttons = {{"Count it", [self, id = record.event.eventId] { self->applyHeldScans(id); }},
                      {"Drop it", [self, id = record.event.eventId] { self->dropHeldScans(id); }}};
    }
  }
  if (failed > 0) {
    auto& setting = add("Needs you", "failed", "Scans that couldn't be saved", to_string(failed), Ink::Bad);
    for (auto entry = deviceEventRecords_.rbegin(); entry != deviceEventRecords_.rend() && setting.facts.size() < kListed; ++entry) {
      if (!deviceSyncEventFailed(*entry) || deviceSyncEventHeld(*entry)) continue;
      const bool known = store_.findByMachineCode(entry->event.code) != nullptr;
      setting.facts.push_back({nowTimestampString(entry->receivedAt).substr(5, 11), whatWasScanned(*entry) + (known ? "" : ", not in your stock")});
    }
    setting.buttons = {{"Try again", [self] { self->retryFailedDeviceEvents(); }}, {"Drop them", [self] { self->discardFailedDeviceEvents(); }}};
  }

  const auto theme = appearanceBaseTheme(settings_.appearance);
  auto& look = add("Look", "theme", "Theme", theme == AppearanceTheme::Dark ? "Dark" : "Light", Ink::Text);
  look.change = [self, theme](int) {
    const auto next = theme == AppearanceTheme::Dark ? AppearanceTheme::Light : AppearanceTheme::Dark;
    self->changeSetting([next](AppSettings& draft) { selectAppearanceTheme(draft.appearance, next); },
                            next == AppearanceTheme::Dark ? "The theme is dark" : "The theme is light");
  };
  auto& low = add("Look", "low", "Warn me when a part is low", voiceCount(settings_.lowStockThreshold, "piece", "pieces") + " or less", Ink::Text);
  low.text = to_string(settings_.lowStockThreshold);
  low.hint = "For parts that have no number of their own";
  low.save = [self](const string& typed) -> string {
    int count = 0;
    if (!parseIntegerInRange(trim(typed), 1, (numeric_limits<int>::max)(), count)) return "A number from 1";
    self->changeSetting([count](AppSettings& draft) { draft.lowStockThreshold = count; }, "Low is " + to_string(count) + " or less");
    return {};
  };

  const auto testDigiKey = [](App* app) { app->testStagedDigiKey(); };
  const auto testTme = [](App* app) { app->testStagedTme(); };
  const auto testMouser = [](App* app) { app->testStagedMouser(); };
  const auto addStore = [&](const char* id, const char* name, Vendor vendor, VendorSetupVendor setup, bool AppSettings::*enabled,
                            bool connected, bool busy, function<void(App*)> test) {
    const bool on = settings_.*enabled;
    // Without the keyring nobody knows if there is a key.
    const bool unread = connected && on && keyringRefused_ && !(vendor == Vendor::Mouser && mouserKeyFromEnvironment_);
    auto& setting = add("Stores", id, name, !connected ? "Not set up" : !on ? "Turned off" : unread ? "Can't read the key" : "Connected",
                        unread ? Ink::Warn : connected && on ? Ink::Text : Ink::Muted);
    const auto edit = [self, setup] { self->openVendorSetup(setup); };
    if (!connected) {
      setting.enter = edit;
      return;
    }
    if (unread) setting.facts.push_back({"", "The keyring of this computer is locked or isn't running."});
    const auto usage = VendorRateLimits::instance().snapshot(vendor);
    setting.facts.push_back({"Requests", VendorRateLimits::usageSummary(usage)});
    if (revealedVendor_ == setup) {
      for (const auto& [label, value] : revealedVendorValues_) setting.facts.push_back({label, value});
    }
    // It stays while the store is asked, so that the next Enter doesn't land on another button.
    if (on) setting.buttons.push_back({"Test it", [self, test, busy, text = string(name)] {
                                                  if (busy) {
                                                    self->setMessage(text + " hasn't answered yet", 4);
                                                    return;
                                                  }
                                                  self->settingsDraft_ = self->settings_;
                                                  test(self);
                                                }});
    setting.buttons.push_back({"Change the keys", edit});
    setting.buttons.push_back({revealedVendor_ == setup ? "Hide the keys" : "Show the keys", [self, setup] { self->requestVendorKeyReveal(setup); }});
    setting.buttons.push_back({on ? "Turn it off" : "Turn it on", [self, enabled, on, text = string(name)] {
                                 self->changeSetting([enabled, on](AppSettings& draft) { draft.*enabled = !on; }, text + (on ? " is off" : " is on"));
                               }});
  };
  addStore("digikey", "DigiKey", Vendor::DigiKey, VendorSetupVendor::DigiKey, &AppSettings::digiKeyEnabled,
           !trim(settings_.digiKeyClientId).empty() && hasStoredDigiKeySecret_, digiKeyTestFuture_.valid(), testDigiKey);
  addStore("tme", "TME", Vendor::Tme, VendorSetupVendor::Tme, &AppSettings::tmeEnabled, hasStoredTmeToken_ && hasStoredTmeSecret_,
           tmeTestFuture_.valid(), testTme);
  addStore("mouser", "Mouser", Vendor::Mouser, VendorSetupVendor::Mouser, &AppSettings::mouserEnabled,
           hasStoredMouserKey_ || mouserKeyFromEnvironment_, mouserTestFuture_.valid(), testMouser);

  static const vector<string> kCurrencies = {"EUR", "PLN", "USD"};
  const auto currency = sharedVendorCurrency(settings_);
  auto& prices = add("Stores", "currency", "Prices in", currency.empty() ? "Not set" : currency, currency.empty() ? Ink::Warn : Ink::Text);
  prices.change = [self, currency](int by) {
    const auto at = find(kCurrencies.begin(), kCurrencies.end(), currency);
    const auto count = static_cast<int>(kCurrencies.size());
    const auto next = at == kCurrencies.end() ? 0 : (static_cast<int>(at - kCurrencies.begin()) + by + count) % count;
    const auto& chosen = kCurrencies[static_cast<size_t>(next)];
    self->changeSetting([&chosen](AppSettings& draft) { setSharedVendorCurrency(draft, chosen); }, "Prices are in " + chosen);
  };
  const auto region = sharedVendorRegion(settings_);
  auto& country = add("Stores", "region", "Your country", region.empty() ? "Not set" : region, region.empty() ? Ink::Warn : Ink::Text);
  country.text = region;
  country.hint = "Two letters, like DE or PL";
  country.save = [self](const string& typed) -> string {
    const auto chosen = toUpper(trim(typed));
    if (!isValidVendorRegion(chosen)) return "Two letters, like DE or PL";
    self->changeSetting([&chosen](AppSettings& draft) { setSharedVendorRegion(draft, chosen); }, "Your country is " + chosen);
    return {};
  };
  const bool refreshing = digiKeyRefresh_.running() || tmeRefresh_.running() || mouserRefresh_.running();
  const auto done = digiKeyRefresh_.completed + tmeRefresh_.completed + mouserRefresh_.completed;
  const auto total = digiKeyRefresh_.total + tmeRefresh_.total + mouserRefresh_.total;
  const auto wentWell = [](const auto& run) { return run.all && run.succeeded > 0; };
  const bool updated = done >= total && (wentWell(digiKeyRefresh_) || wentWell(tmeRefresh_) || wentWell(mouserRefresh_));
  auto& refresh = add("Stores", "refresh", "Names and specs of all parts", refreshing ? to_string(done) + " of " + to_string(total) : updated ? "Updated" : "Update them",
                      refreshing ? Ink::Text : Ink::Second);
  if (!refreshing) {
    refresh.enter = [self] { self->beginAllVendorRefresh(); };
  } else {
    refresh.buttons = {{"Stop", [self] {
                          // The request that is out still comes back, and what is filled in already is saved.
                          self->digiKeyRefresh_.queue.clear();
                          self->tmeRefresh_.queue.clear();
                          self->mouserRefresh_.queue.clear();
                          self->setMessage("Stopped. What the stores have sent so far is saved", 5);
                        }}};
  }

  const bool paired = !inventatoryScanConfig_.deviceId.empty();
  const bool setUp = paired || inventatoryScanConfig_.setupComplete;
  const bool online = deviceLastSeen_ > 0 && time(nullptr) - deviceLastSeen_ <= 15;
  auto& scanner = add("Devices", "scanner", "Scanner", scannerKeyringLocked_ ? "Keyring locked" : !setUp ? "Not set up" : !paired ? "Waiting for it" : online ? "Online" : "Offline",
                      online ? Ink::Good : setUp || scannerKeyringLocked_ ? Ink::Warn : Ink::Muted);
  if (scannerKeyringLocked_) {
    // Setting it up again would replace a pairing that still works.
    scanner.enter = [self] { self->setMessage(kScannerKeyringLocked, 8, UiMessageSeverity::Warning); };
  } else if (!setUp) {
    scanner.enter = [self] { self->openInventatoryScanSetup(); };
  } else {
    if (paired) scanner.facts.push_back({"Name", inventatoryScanConfig_.deviceId});
    if (!deviceFirmwareVersion_.empty()) {
      const bool newer = isVersionNewer(scanFirmwareLatestVersion_, deviceFirmwareVersion_);
      scanner.facts.push_back({"Firmware", deviceFirmwareVersion_ + (newer ? ", " + scanFirmwareLatestVersion_ + " is out" : string())});
    }
    if (deviceLastSeen_ > 0) scanner.facts.push_back({"Last seen", nowTimestampString(deviceLastSeen_) + (online ? ", signal " + to_string(deviceRssi_) + " dBm" : string())});
    if (const auto update = scanFirmware_.packageVersion(); !update.empty()) scanner.facts.push_back({"Update file", update});
    scanner.buttons = {{"Pair another one", [self] { self->openInventatoryScanSetup(); }},
                       {"Forget it", [self] { self->clearInventatoryScanPairing(); }},
                       {"Restart the link", [self] { self->restartDeviceService(); }},
                       {"Copy its token", [self] { self->copyInventatoryScanToken(); }},
                       {"New token", [self] { self->regenerateInventatoryScanToken(); }},
                       {"Load an update file", [self] { self->loadScanFirmwareFile(); }}};
  }
  auto& port = add("Devices", "port", "Port for the scanner", to_string(settings_.deviceServicePort));
  port.text = to_string(settings_.deviceServicePort);
  port.hint = "1 to 65535";
  port.save = [self](const string& typed) -> string {
    int number = 0;
    if (!parseIntegerInRange(trim(typed), 1, 65535, number)) return "1 to 65535";
    self->changeSetting([number](AppSettings& draft) { draft.deviceServicePort = static_cast<uint16_t>(number); }, "The scanner uses port " + to_string(number));
    return {};
  };

  const auto printerName = printerService_.configuredPrinter();
  const auto queue = find_if(printerQueues_.begin(), printerQueues_.end(), [&](const PrinterQueueInfo& each) { return each.name == printerName; });
  auto& printer = add("Devices", "printer", "Label printer", printerName.empty() ? "Not set up" : look::fit(printerName, 40), printerName.empty() ? Ink::Muted : Ink::Text);
  if (!printerName.empty()) {
    printer.facts.push_back({"State", queue == printerQueues_.end() ? "It isn't connected to this computer" : "It is " + printerStatusWords(queue->statusText)});
    printer.buttons.push_back({"Print a test label", [self, printerName] {
                                 if (self->enqueuePrinterJob(PrinterJobKind::PrintTest, printerName)) self->setMessage("Printing a test label...", 4);
                                 else self->setMessage("The printer is still busy, try again in a moment", 4);
                               }});
  } else {
    printer.facts.push_back({"", printerQueues_.empty() ? "No printer was found. Connect one to this computer, then look again." : "Which one prints your labels?"});
  }
  for (const auto& each : printerQueues_) {
    // Each keeps its place, or a second Enter would switch back to the one from before.
    const bool used = each.name == printerName;
    printer.buttons.push_back({(used ? "Using " : "Use ") + look::fit(each.name, 40), [self, used, first = printerName.empty(), name = each.name] {
                                 if (used) return;
                                 self->changeSetting([&name](AppSettings& draft) { draft.printerQueue = name; }, "Labels go to " + name);
                                 // Now there is a button for a test label in front of them.
                                 if (first && self->settings_.printerQueue == name) ++self->ui_.settings.button;
                               }});
  }
  printer.buttons.push_back({"Look again", [self] { self->refreshPrinterState(); }});
  toggle("Devices", "autolabel", "Print a label after each scan", &AppSettings::autoPrintScannedLabels);
  auto& symbols = add("Devices", "symbols", "Symbols on rack labels", symbolStandardLabel(settings_.symbolStandard), Ink::Text);
  symbols.change = [self](int) {
    self->changeSetting([](AppSettings& draft) { draft.symbolStandard = draft.symbolStandard == SymbolStandard::Eu ? SymbolStandard::Us : SymbolStandard::Eu; },
                            "Rack labels use the other symbols now");
  };

  const auto& quick = settings_.quickLabelPresets;
  for (size_t index = 0; index < quick.size(); ++index) {
    auto& label = add("Quick labels", ("quick." + to_string(index)).c_str(), "Label " + to_string(index + 1), quick[index], Ink::Text);
    label.text = quick[index];
    label.hint = "Empty takes it away";
    label.save = [self, index](const string& typed) { return self->saveQuickLabel(index, typed); };
    label.print = quick[index];
    label.change = [self, index](int by) {
      const auto to = static_cast<long>(index) + by;
      if (to < 0 || to >= static_cast<long>(self->settings_.quickLabelPresets.size())) return;
      self->changeSetting([index, to](AppSettings& draft) { swap(draft.quickLabelPresets[index], draft.quickLabelPresets[static_cast<size_t>(to)]); }, "Moved the label");
      self->ui_.settings.id = "quick." + to_string(to);
    };
  }
  if (quick.size() < kQuickLabelPresetLimit) {
    auto& label = add("Quick labels", "quick.new", "Add a label", quick.empty() ? "The scanner can print them" : "", Ink::Muted);
    label.hint = "Up to " + to_string(kQuickLabelPresetTextLimit) + " letters";
    label.save = [self, at = quick.size()](const string& typed) { return self->saveQuickLabel(at, typed); };
  }
  auto& wire = add("Quick labels", "wire", "Print one label", "", Ink::Muted);
  wire.text = wireLabelText_;
  wire.hint = "It is printed and not kept";
  wire.save = [self](const string& typed) -> string {
    if (trim(typed).empty()) return "Type what to print";
    self->wireLabelText_ = trim(typed);
    self->printWireLabel(self->wireLabelText_);
    return {};
  };

  add("Your data", "backup", "Back up now", "").enter = [self] { self->backupData(); };
  add("Your data", "restore", "Restore a backup", "").enter = [self] { self->restoreData(); };
  add("Your data", "export", "Save all parts as a spreadsheet", "").enter = [self] { self->exportInventory(); };
  add("Your data", "folder", "Folder", look::fit(fromHome(settings_.dataDirectory), 44)).enter = [self] {
    self->settingsDraft_ = self->settings_;
    self->stageInventatoryFolder();
  };

  const auto version = softwareVersion();
  const bool newer = isVersionNewer(settings_.latestAvailableVersion, version);
  const bool checking = updateCheckFuture_.valid();
  const string news = checking ? ", looking for updates..." : newer ? ", " + settings_.latestAvailableVersion + " is out" : updateCheckFailed_ ? ", looking for updates didn't work" : "";
  // A build from a branch has the branch in its version, and the news has to fit behind it.
  auto& app = add("The app", "version", "Version", (news.empty() ? version : look::fit(version, 23)) + news, newer ? Ink::Warn : Ink::Text);
  app.facts.push_back({"Last look", updateCheckFailed_ ? "It didn't work, so check your internet" : settings_.lastUpdateCheckUnixSeconds > 0
                                        ? nowTimestampString(static_cast<time_t>(settings_.lastUpdateCheckUnixSeconds)) + (newer ? string() : ", this is the newest one") : "Never"});
  if (newer) app.buttons.push_back({"Update to " + settings_.latestAvailableVersion, [self] { self->beginSoftwareUpdate(); }});
  app.buttons.push_back({"Look for updates", [self] { self->beginUpdateChecks(); }});
  toggle("The app", "autocheck", "Look for updates every day", &AppSettings::updateChecksEnabled);
  toggle("The app", "background", "Keep running when it's closed", &AppSettings::backgroundServiceEnabled);

  const auto wanted = toLower(trim(ui_.settings.query));
  if (wanted.empty()) return all;
  vector<SettingRow> found;
  for (auto& setting : all) {
    if (toLower(setting.group + " " + setting.name + " " + setting.value).find(wanted) != string::npos) found.push_back(move(setting));
  }
  return found;
}

string App::saveQuickLabel(size_t index, const string& typed) {
  const auto text = trim(typed);
  // The limit counts bytes, on the scanner and in the file.
  if (text.size() > kQuickLabelPresetTextLimit) return "Too long";
  const bool isNew = index >= settings_.quickLabelPresets.size();
  if (text.empty() && isNew) return "Type what is on it";
  changeSetting([&](AppSettings& draft) {
    auto& labels = draft.quickLabelPresets;
    if (isNew) labels.push_back(text);
    else if (text.empty()) labels.erase(labels.begin() + static_cast<ptrdiff_t>(index));
    else labels[index] = text;
  }, text.empty() ? "The label is gone" : "Saved the label " + text);
  return {};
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

optional<App::SettingQuestion> App::settingQuestion() const {
  auto* self = const_cast<App*>(this);
  const auto& action = question_;
  const auto starts = [&](const char* words) { return action.rfind(words, 0) == 0; };
  if (settingsDraft_.dataDirectory != settings_.dataDirectory) {
    const bool empty = folderTrouble(settingsDraft_.dataDirectory) != FolderTrouble::None;
    return SettingQuestion{empty ? "There is no inventory in this folder. Start a new, empty one there?" : "Open the inventory in this folder?",
                        action == "switch-with-scans" ? outstandingScansText()
                        : !waitingCountsText().empty() ? waitingCountsText() + "."
                                                       : look::fit(fromHome(settingsDraft_.dataDirectory), 80), [self] {
                          if (self->saveSettingsDraft() || self->question_ == "switch-with-scans") return;
                          self->dropSettingDraft();
                        }};
  }
  if (action == "restore-backup") {
    const auto parts = inventatoryBackupParts(pendingRestoreBackupPath_);
    const auto scans = outstandingScansText();
    const auto counts = waitingCountsText();
    return SettingQuestion{"Replace everything you have with this backup?",
                        !scans.empty() ? scans : (parts < 0 ? string() : "It has " + voiceCount(parts, "part", "parts") + ". ") + "You have " +
                                                     voiceCount(static_cast<int>(store_.items().size()), "part", "parts") + " now." +
                                                     (counts.empty() ? string() : " " + counts + "."),
                        [self] { self->restoreData(); }};
  }
  if (action == "large-backup") return SettingQuestion{"This backup is big. Save it anyway?", "It needs about " + formatBytes(pendingLargeBackupBytes_) + " and can take a while.", [self] { self->backupData(); }};
  if (action == "regenerate-token") {
    return SettingQuestion{"Make a new token?", "The scanner stops working with this computer until you pair it again.", [self] { self->regenerateInventatoryScanToken(); }};
  }
  if (action == "clear-device") {
    const auto scans = outstandingScansText();
    return SettingQuestion{"Forget this scanner?", scans.empty() ? "You can pair it again later." : scans, [self] { self->clearInventatoryScanPairing(); }};
  }
  if (starts("discard-device-events:")) {
    return SettingQuestion{"Drop the scans that couldn't be saved?", "They never get into your stock, and you can't undo it.", [self] { self->discardFailedDeviceEvents(); }};
  }
  if (starts("drop-held-scans:")) {
    const auto which = action.substr(16);
    const bool all = which.empty() || which.back() == ',';
    return SettingQuestion{all ? "Drop all older scans?" : "Drop this scan?", "Your stock stays as it is, and you can't undo it.", [self, id = all ? string() : which] { self->dropHeldScans(id); }};
  }
  if (starts("reveal-key-")) {
    return SettingQuestion{"Show the keys on the screen?", "Everybody who sees your screen can read them.", [self, vendor = static_cast<VendorSetupVendor>(atoi(action.c_str() + 11))] { self->requestVendorKeyReveal(vendor); }};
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
    const char ch = key.type == KeyType::Character ? static_cast<char>(asciiToLower(static_cast<unsigned char>(key.ch))) : '\0';
    if (ch == 'y') {
      answerYes(question->yes);
    } else if (ch == 'x' || key.type == KeyType::Escape) {
      dropSettingDraft();
      message_.clear();
    }
    return;
  }
  if (state.typing) {
    if (key.type == KeyType::Escape) state.query.clear();
    if (key.type == KeyType::Escape || key.type == KeyType::Enter) state.typing = false;
    else if (key.type == KeyType::Up || key.type == KeyType::Down) moveSetting(key.type == KeyType::Down ? 1 : -1);
    else if (handleLine(key, state.query)) state.id.clear();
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
    return;
  }
  const int side = key.type == KeyType::Right ? 1 : key.type == KeyType::Left ? -1 : 0;
  if (state.open && !setting.buttons.empty()) {
    const auto last = static_cast<int>(setting.buttons.size()) - 1;
    state.button = clamp(state.button, 0, last);
    if (side != 0) {
      state.button = clamp(state.button + side, 0, last);
      return;
    }
    if (key.type == KeyType::Enter) {
      message_.clear();
      const auto run = setting.buttons[static_cast<size_t>(state.button)].run;
      const auto id = state.id;
      const auto row = static_cast<size_t>(at - all.begin());
      run();
      // A scan that was counted is gone from the list, and the next one is closed. Another Enter only opens it.
      const auto rows = settingRows();
      const bool gone = none_of(rows.begin(), rows.end(), [&](const SettingRow& each) { return each.id == id; });
      if (gone && state.id == id && !rows.empty()) {
        state.id = rows[min(row, rows.size() - 1)].id;
        state.open = false;
        state.button = 0;
      }
      return;
    }
    if (key.type == KeyType::Escape) {
      state.open = false;
      hideVendorKeys();
      return;
    }
  }
  if (side != 0) {
    if (setting.change) setting.change(side);
  } else if (key.type == KeyType::Up || key.type == KeyType::Down) {
    moveSetting(key.type == KeyType::Down ? 1 : -1);
  } else if (key.type == KeyType::Enter) {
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
  } else if (key.type == KeyType::Escape) {
    if (!state.query.empty()) state.query.clear();
    else goToPage(0);
  } else if (key.type == KeyType::Character) {
    if (key.ch == '/') {
      state.typing = ui_.lineChosen = true;
      state.open = false;
      hideVendorKeys();
    }
    if ((key.ch == 'p' || key.ch == 'P') && !setting.print.empty()) printWireLabel(string(setting.print));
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

void App::drawSettings(look::PageCanvas& page, look::FrameText& about) const {
  auto* self = const_cast<App*>(this);
  auto& canvas = page.canvas;
  const auto& state = ui_.settings;
  const auto all = settingRows();
  const auto question = settingQuestion();
  about.text = state.query;
  about.typing = state.typing;
  about.hint = "Search a setting";
  const auto found = find_if(all.begin(), all.end(), [&](const SettingRow& each) { return each.id == state.id; });
  const size_t cursor = found == all.end() ? 0 : static_cast<size_t>(found - all.begin());
  if (question) {
    about.keys = {{"y", "yes"}, {"x", "no"}};
    page.opened(page.top, 6, Ink::Warn);
    canvas.put(page.text, page.top + 1, look::fit(question->words, 86), Ink::Text, true);
    canvas.put(page.text, page.top + 2, look::fit(question->more, 86), Ink::Muted);
    page.buttons(page.text, page.top + 4, {{"Yes", "y", look::ButtonKind::Main}, {"No", "x"}});
    return;
  }
  if (all.empty()) {
    about.keys = {{"/", "search"}, {"Esc", "all settings"}};
    canvas.put(page.text, page.top, "No setting has this name.", Ink::Text, true);
    return;
  }
  const auto& chosen = all[cursor];
  const bool open = state.open && found != all.end() && !chosen.buttons.empty();
  if (state.typing) about.keys = {{"Up/Down", "choose"}, {"Enter", "done"}, {"Esc", "all settings"}};
  else if (state.editing) about.keys = {{"Enter", chosen.id == "wire" ? "print" : "save"}, {"Esc", "cancel"}};
  else if (open) about.keys = {{"Left/Right", "choose"}, {"Enter", "do it"}, {"Esc", "close"}};
  else {
    about.keys = {{"Up/Down", "choose"}, {"Enter", chosen.buttons.empty() || chosen.change ? "change" : "open"}, {"/", "search"}};
    if (!chosen.print.empty()) {
      about.keys.push_back({"p", "print it"});
      about.keys.push_back({"Left/Right", "move it"});
    }
    about.keys.push_back({"Esc", "close"});
  }

  look::Flow flow;
  const int lead = page.small ? 0 : 1;
  for (size_t index = 0; index < all.size(); ++index) {
    const auto& setting = all[index];
    const bool first = index == 0 || all[index - 1].group != setting.group;
    const bool here = index == cursor;
    if (first && index > 0) flow.gap(1);
    const auto row = [&page, &setting, first, here, &state](int y) {
      auto& grid = page.canvas;
      if (first) grid.put(page.text, y, setting.group, setting.group == "Needs you" ? Ink::Warn : Ink::Muted);
      const int names = page.text + kNames;
      grid.put(names, y, look::fit(setting.name, 44), Ink::Text, here);
      if (here && state.editing) {
        const int width = setting.text.find_first_not_of("0123456789") == string::npos && !setting.text.empty() ? 10 : 30;
        const int from = names + 32;
        page.editField(from, y, width, state.edit, true);
        grid.put(from + width + 1, y, look::fit(state.problem.empty() ? setting.hint : state.problem, page.right - from - width), state.problem.empty() ? Ink::Muted : Ink::Warn);
      } else {
        const int room = page.right - names - min(ftxui::string_width(setting.name), 44) - 2;
        grid.putRight(page.right, y, look::fit(setting.value, max(8, room)), setting.ink);
      }
    };
    const auto choose = [self, id = setting.id, here] {
      if (here) {
        self->handleSettingsKey({KeyType::Enter, '\0', {}});
        return;
      }
      self->ui_.settings.id = id;
      self->ui_.settings.open = false;
      self->ui_.settings.editing = false;
      self->hideVendorKeys();
      self->dirty_ = true;
    };
    if (!here || !open) {
      if (here) flow.cursorInNext(0, 0);
      flow.add(1, [&page, row, here, choose, id = "setting." + setting.id](int y) {
        auto& grid = page.canvas;
        if (here || grid.hovered(id)) grid.fill(page.left, y, look::kColumnWidth, 1, Ink::Panel);
        if (here) grid.fill(page.left, y, 1, 1, Ink::Accent);
        row(y);
        grid.click(page.left, y, look::kColumnWidth, 1, id, choose);
      }, true);
      continue;
    }
    // The buttons of an opened setting go on in the next row when there are many.
    vector<vector<size_t>> lines(1);
    int used = 0;
    for (size_t each = 0; each < setting.buttons.size(); ++each) {
      const int width = ftxui::string_width(setting.buttons[each].label) + 3;
      if (used + width > look::kColumnWidth - kNames - 8 && !lines.back().empty()) {
        lines.emplace_back();
        used = 0;
      }
      lines.back().push_back(each);
      used += width;
    }
    const int facts = static_cast<int>(setting.facts.size());
    const int height = lead * 2 + 1 + facts + 1 + static_cast<int>(lines.size()) * 2 - 1;
    if (!first) flow.gap(lead);
    flow.cursorInNext(0, height - 1);
    flow.add(height, [self, &page, &setting, &state, row, lines, height, lead, facts](int y) {
      auto& grid = page.canvas;
      page.opened(y, height);
      row(y + lead);
      const int names = page.text + kNames;
      for (int fact = 0; fact < facts; ++fact) {
        const auto& [name, words] = setting.facts[static_cast<size_t>(fact)];
        grid.put(names, y + lead + 1 + fact, name, Ink::Muted);
        const int from = name.empty() ? names : names + 19;
        grid.put(from, y + lead + 1 + fact, look::fit(words, page.right - from + 1), Ink::Second);
      }
      int line = y + lead + facts + 2;
      for (const auto& buttons : lines) {
        int x = names;
        for (const auto each : buttons) {
          const auto& button = setting.buttons[each];
          const bool chosenButton = static_cast<int>(each) == state.button;
          const string id = "do." + to_string(each);
          const int width = ftxui::string_width(button.label) + 2;
          grid.fill(x, line, width, 1, chosenButton ? Ink::Lit : grid.hovered(id) ? Ink::Selected : Ink::Raised);
          grid.put(x + 1, line, button.label, chosenButton ? Ink::LitText : Ink::Text, chosenButton);
          grid.click(x, line, width, 1, id, [self, each] {
            self->ui_.settings.button = static_cast<int>(each);
            self->handleSettingsKey({KeyType::Enter, '\0', {}});
          });
          x += width + 1;
        }
        line += 2;
      }
    });
    if (index + 1 < all.size() && all[index + 1].group == setting.group) flow.gap(lead);
  }
  const int below = flow.draw(page, page.top, page.bottom - 1, state.scroll);
  if (below > 0) canvas.put(page.text, page.bottom, to_string(below) + " more", Ink::Dim);
}

}  // namespace inventatory
