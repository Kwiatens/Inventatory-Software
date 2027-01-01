// Inventatory
// Lists every setting with its value and what Enter and the arrow keys do on it.
//
// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"

#include "core/inventory/SameNameParts.h"
#include "core/inventory/VendorBagCode.h"
#include "core/text/Voice.h"
#include "core/vendor/VendorRateLimits.h"
#include "label_printer/symbols/RackSymbols.h"
#include "platform/system/Environment.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <limits>

namespace inventatory {

using namespace std;
using look::Ink;

namespace {

constexpr size_t kListedScans = 8;

string onOff(bool on) { return on ? "On" : "Off"; }

string oneLine(const string& code) {
  string shown;
  for (const unsigned char ch : code) shown.push_back(ch < 0x20 || ch == 0x7f ? ' ' : static_cast<char>(ch));
  return trim(shown);
}

// The row is only valid until the next one is added.
SettingRow& addRow(vector<SettingRow>& rows, string group, string id, string name, string value,
                   Ink ink = Ink::Second) {
  SettingRow setting;
  setting.group = move(group);
  setting.id = move(id);
  setting.name = move(name);
  setting.value = move(value);
  setting.ink = ink;
  rows.push_back(move(setting));
  return rows.back();
}

}  // namespace

struct App::StoreSetting {
  const char* id;
  const char* name;
  Vendor vendor;
  VendorSetupVendor setup;
  bool AppSettings::* enabled;
  bool connected;
  bool busy;  // it is being tested
  bool (App::*test)();
};

vector<SettingRow> App::settingRows() const {
  vector<SettingRow> all;
  addHeldScans(all);
  addFailedScans(all);
  addLookSettings(all);
  addStoreSettings(all);
  addPriceSettings(all);
  addStoreRefresh(all);
  addScannerSettings(all);
  addPrinterSettings(all);
  addQuickLabelSettings(all);
  addDataSettings(all);
  addVersionSettings(all);

  const auto wanted = toLower(trim(ui_.settings.query));
  if (wanted.empty()) return all;
  vector<SettingRow> found;
  for (auto& setting : all) {
    if (toLower(setting.group + " " + setting.name + " " + setting.value).find(wanted) != string::npos)
      found.push_back(move(setting));
  }
  return found;
}

void App::addToggle(vector<SettingRow>& rows, const char* group, const char* id, const string& name,
                    bool AppSettings::* member) const {
  auto* self = const_cast<App*>(this);
  const bool on = settings_.*member;
  auto& setting = addRow(rows, group, id, name, onOff(on), on ? Ink::Text : Ink::Muted);
  setting.change = [self, member, name, on](int) {
    self->changeSetting(
        [member, on](AppSettings& draft) {
          draft.*member = !on;
          if (member == &AppSettings::backgroundServiceEnabled) draft.backgroundConsentAsked = true;
        },
        name + ": " + onOff(!on));
  };
}

string App::scanWords(const DeviceSyncEventRecord& record) const {
  string name = oneLine(record.event.code);
  if (const auto* item = store_.findByMachineCode(record.event.code)) {
    name = look::partFacts(*item).name();
  } else if (const auto bag = recognizeVendorBagCode(record.event.code)) {
    const auto& number = bag->manufacturerPartNumber.empty() ? bag->providerProductNumber : bag->manufacturerPartNumber;
    if (!number.empty()) name = number;
  }
  return (record.event.value > 0 ? "+" : "") + to_string(record.event.value) + " of " + look::fit(name, 34);
}

// Scans that wait for an answer. They change the stock, so each of them is opened before anything happens.
void App::addHeldScans(vector<SettingRow>& rows) const {
  auto* self = const_cast<App*>(this);
  const auto held = count_if(deviceEventRecords_.begin(), deviceEventRecords_.end(), deviceSyncEventHeld);
  if (held == 0) return;
  auto& every = addRow(rows, "Needs you", "held", "Older scans", to_string(held) + " to check", Ink::Warn);
  every.facts = {{"", "The scanner made them before it was paired here, or before a backup was restored."}};
  every.buttons = {{"Count all of them", [self] { self->applyHeldScans({}); }},
                   {"Drop all of them", [self] { self->dropHeldScans({}); }}};
  size_t listed = 0;
  for (auto entry = deviceEventRecords_.rbegin(); entry != deviceEventRecords_.rend() && listed < kListedScans;
       ++entry) {
    const auto& record = *entry;
    if (!deviceSyncEventHeld(record)) continue;
    ++listed;
    const auto* item = store_.findByMachineCode(record.event.code);
    auto& scan = addRow(rows, "Needs you", "held." + record.event.eventId, "  " + scanWords(record),
                        nowTimestampString(record.receivedAt).substr(5), item == nullptr ? Ink::Muted : Ink::Second);
    if (item != nullptr) {
      scan.facts = {{"In stock now", to_string(item->quantity)}};
      if (const auto detail = sameNameDetail(*item, store_.items(), store_.racks()); !detail.empty())
        scan.facts.push_back({"Which one", detail});
    }
    scan.buttons = {{"Count it", [self, id = record.event.eventId] { self->applyHeldScans(id); }},
                    {"Drop it", [self, id = record.event.eventId] { self->dropHeldScans(id); }}};
  }
}

void App::addFailedScans(vector<SettingRow>& rows) const {
  auto* self = const_cast<App*>(this);
  const auto failed = count_if(deviceEventRecords_.begin(), deviceEventRecords_.end(),
                               [](const DeviceSyncEventRecord& record) {
                                 return deviceSyncEventFailed(record) && !deviceSyncEventHeld(record);
                               });
  if (failed == 0) return;
  auto& setting = addRow(rows, "Needs you", "failed", "Scans that couldn't be saved", to_string(failed), Ink::Bad);
  for (auto entry = deviceEventRecords_.rbegin();
       entry != deviceEventRecords_.rend() && setting.facts.size() < kListedScans; ++entry) {
    if (!deviceSyncEventFailed(*entry) || deviceSyncEventHeld(*entry)) continue;
    const bool known = store_.findByMachineCode(entry->event.code) != nullptr;
    setting.facts.push_back({nowTimestampString(entry->receivedAt).substr(5, 11),
                             scanWords(*entry) + (known ? "" : ", not in your stock")});
  }
  setting.buttons = {{"Try again", [self] { self->retryFailedDeviceEvents(); }},
                     {"Drop them", [self] { self->discardFailedDeviceEvents(); }}};
}

void App::addLookSettings(vector<SettingRow>& rows) const {
  auto* self = const_cast<App*>(this);
  const auto theme = appearanceBaseTheme(settings_.appearance);
  auto& look = addRow(rows, "Look", "theme", "Theme", theme == AppearanceTheme::Dark ? "Dark" : "Light", Ink::Text);
  look.change = [self, theme](int) {
    const auto next = theme == AppearanceTheme::Dark ? AppearanceTheme::Light : AppearanceTheme::Dark;
    self->changeSetting([next](AppSettings& draft) { selectAppearanceTheme(draft.appearance, next); },
                        next == AppearanceTheme::Dark ? "The theme is dark" : "The theme is light");
  };
  auto& low = addRow(rows, "Look", "low", "Warn me when a part is low",
                     voiceCount(settings_.lowStockThreshold, "piece", "pieces") + " or less", Ink::Text);
  low.text = to_string(settings_.lowStockThreshold);
  low.hint = "For parts that have no number of their own";
  low.save = [self](const string& typed) -> string {
    int count = 0;
    if (!parseIntegerInRange(trim(typed), 1, (numeric_limits<int>::max)(), count)) return "A number from 1";
    self->changeSetting([count](AppSettings& draft) { draft.lowStockThreshold = count; },
                        "Low is " + to_string(count) + " or less");
    return {};
  };
}

void App::addStoreSettings(vector<SettingRow>& rows) const {
  addStore(rows, {"digikey", "DigiKey", Vendor::DigiKey, VendorSetupVendor::DigiKey, &AppSettings::digiKeyEnabled,
                  !trim(settings_.digiKeyClientId).empty() && hasStoredDigiKeySecret_, digiKeyTestFuture_.valid(),
                  &App::testStagedDigiKey});
  addStore(rows, {"tme", "TME", Vendor::Tme, VendorSetupVendor::Tme, &AppSettings::tmeEnabled,
                  hasStoredTmeToken_ && hasStoredTmeSecret_, tmeTestFuture_.valid(), &App::testStagedTme});
  addStore(rows, {"mouser", "Mouser", Vendor::Mouser, VendorSetupVendor::Mouser, &AppSettings::mouserEnabled,
                  hasStoredMouserKey_ || mouserKeyFromEnvironment_, mouserTestFuture_.valid(), &App::testStagedMouser});
}

void App::addStore(vector<SettingRow>& rows, const StoreSetting& store) const {
  auto* self = const_cast<App*>(this);
  const bool on = settings_.*store.enabled;
  // Without the keyring nobody knows if there is a key.
  const bool unread = store.connected && on && keyringRefused_ &&
                      !(store.vendor == Vendor::Mouser && mouserKeyFromEnvironment_);
  auto& setting = addRow(rows, "Stores", store.id, store.name,
                         !store.connected ? "Not set up"
                         : !on            ? "Turned off"
                         : unread         ? "Can't read the key"
                                          : "Connected",
                         unread                  ? Ink::Warn
                         : store.connected && on ? Ink::Text
                                                 : Ink::Muted);
  const auto edit = [self, setup = store.setup] { self->openVendorSetup(setup); };
  if (!store.connected) {
    setting.enter = edit;
    return;
  }
  if (unread) setting.facts.push_back({"", "The keyring of this computer is locked or isn't running."});
  const auto usage = VendorRateLimits::instance().snapshot(store.vendor);
  setting.facts.push_back({"Requests", VendorRateLimits::usageSummary(usage)});
  if (revealedVendor_ == store.setup) {
    for (const auto& [label, value] : revealedVendorValues_) setting.facts.push_back({label, value});
  }
  // It stays while the store is asked, so that the next Enter doesn't land on another button.
  if (on)
    setting.buttons.push_back({"Test it", [self, test = store.test, busy = store.busy, text = string(store.name)] {
                                 if (busy) {
                                   self->setMessage(text + " hasn't answered yet", 4);
                                   return;
                                 }
                                 self->settingsDraft_ = self->settings_;
                                 (self->*test)();
                               }});
  setting.buttons.push_back({"Change the keys", edit});
  setting.buttons.push_back({revealedVendor_ == store.setup ? "Hide the keys" : "Show the keys",
                             [self, setup = store.setup] { self->requestVendorKeyReveal(setup); }});
  setting.buttons.push_back(
      {on ? "Turn it off" : "Turn it on", [self, enabled = store.enabled, on, text = string(store.name)] {
         self->changeSetting([enabled, on](AppSettings& draft) { draft.*enabled = !on; },
                             text + (on ? " is off" : " is on"));
       }});
  setting.buttons.push_back({"Help \u2197", [self] { self->openHelp("vendors"); }});
}

void App::addPriceSettings(vector<SettingRow>& rows) const {
  auto* self = const_cast<App*>(this);
  static const vector<string> kCurrencies = {"EUR", "PLN", "USD"};
  const auto currency = sharedVendorCurrency(settings_);
  auto& prices = addRow(rows, "Stores", "currency", "Prices in", currency.empty() ? "Not set" : currency,
                        currency.empty() ? Ink::Warn : Ink::Text);
  prices.change = [self, currency](int by) {
    const auto at = find(kCurrencies.begin(), kCurrencies.end(), currency);
    const auto count = static_cast<int>(kCurrencies.size());
    const auto next = at == kCurrencies.end() ? 0 : (static_cast<int>(at - kCurrencies.begin()) + by + count) % count;
    const auto& chosen = kCurrencies[static_cast<size_t>(next)];
    self->changeSetting([&chosen](AppSettings& draft) { setSharedVendorCurrency(draft, chosen); },
                        "Prices are in " + chosen);
  };
  const auto region = sharedVendorRegion(settings_);
  auto& country = addRow(rows, "Stores", "region", "Your country", region.empty() ? "Not set" : region,
                         region.empty() ? Ink::Warn : Ink::Text);
  country.text = region;
  country.hint = "Two letters, like DE or PL";
  country.save = [self](const string& typed) -> string {
    const auto chosen = toUpper(trim(typed));
    if (!isValidVendorRegion(chosen)) return "Two letters, like DE or PL";
    self->changeSetting([&chosen](AppSettings& draft) { setSharedVendorRegion(draft, chosen); },
                        "Your country is " + chosen);
    return {};
  };
}

void App::addStoreRefresh(vector<SettingRow>& rows) const {
  auto* self = const_cast<App*>(this);
  const bool refreshing = digiKeyRefresh_.running() || tmeRefresh_.running() || mouserRefresh_.running();
  const auto done = digiKeyRefresh_.completed + tmeRefresh_.completed + mouserRefresh_.completed;
  const auto total = digiKeyRefresh_.total + tmeRefresh_.total + mouserRefresh_.total;
  const auto wentWell = [](const auto& run) { return run.all && run.succeeded > 0; };
  const bool updated = done >= total &&
                       (wentWell(digiKeyRefresh_) || wentWell(tmeRefresh_) || wentWell(mouserRefresh_));
  auto& refresh = addRow(rows, "Stores", "refresh", "Names and specs of all parts",
                         refreshing ? to_string(done) + " of " + to_string(total)
                         : updated  ? "Updated"
                                    : "Update them",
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
}

void App::addScannerSettings(vector<SettingRow>& rows) const {
  auto* self = const_cast<App*>(this);
  const bool paired = !inventatoryScanConfig_.deviceId.empty();
  const bool setUp = paired || inventatoryScanConfig_.setupComplete;
  const bool online = deviceLastSeen_ > 0 && time(nullptr) - deviceLastSeen_ <= 15;
  auto& scanner = addRow(rows, "Devices", "scanner", "Scanner",
                         scannerKeyringLocked_ ? "Keyring locked"
                         : !setUp              ? "Not set up"
                         : !paired             ? "Waiting for it"
                         : online              ? "Online"
                                               : "Offline",
                         online                           ? Ink::Good
                         : setUp || scannerKeyringLocked_ ? Ink::Warn
                                                          : Ink::Muted);
  if (scannerKeyringLocked_) {
    // Setting it up again would replace a pairing that still works.
    scanner.enter = [self] { self->setMessage(kScannerKeyringLocked, 8, UiMessageSeverity::Warning); };
  } else if (!setUp) {
    scanner.enter = [self] { self->openInventatoryScanSetup(); };
  } else {
    if (paired) scanner.facts.push_back({"Name", inventatoryScanConfig_.deviceId});
    if (!deviceFirmwareVersion_.empty()) {
      const bool newer = isVersionNewer(scanFirmwareLatestVersion_, deviceFirmwareVersion_);
      scanner.facts.push_back(
          {"Firmware", deviceFirmwareVersion_ + (newer ? ", " + scanFirmwareLatestVersion_ + " is out" : string())});
    }
    if (deviceLastSeen_ > 0)
      scanner.facts.push_back({"Last seen", nowTimestampString(deviceLastSeen_) +
                                                (online ? ", signal " + to_string(deviceRssi_) + " dBm" : string())});
    if (const auto update = scanFirmware_.packageVersion(); !update.empty())
      scanner.facts.push_back({"Update file", update});
    scanner.buttons = {{"Pair another one", [self] { self->openInventatoryScanSetup(); }},
                       {"Forget it", [self] { self->clearInventatoryScanPairing(); }},
                       {"Restart the link", [self] { self->restartDeviceService(); }},
                       {"Copy its token", [self] { self->copyInventatoryScanToken(); }},
                       {"New token", [self] { self->regenerateInventatoryScanToken(); }},
                       {"Load an update file", [self] { self->loadScanFirmwareFile(); }},
                       {"Help \u2197", [self] { self->openHelp("scanner"); }}};
  }
  auto& port = addRow(rows, "Devices", "port", "Port for the scanner", to_string(settings_.deviceServicePort));
  port.text = to_string(settings_.deviceServicePort);
  port.hint = "1 to 65535";
  port.save = [self](const string& typed) -> string {
    int number = 0;
    if (!parseIntegerInRange(trim(typed), 1, 65535, number)) return "1 to 65535";
    self->changeSetting([number](AppSettings& draft) { draft.deviceServicePort = static_cast<uint16_t>(number); },
                        "The scanner uses port " + to_string(number));
    return {};
  };
}

void App::addPrinterSettings(vector<SettingRow>& rows) const {
  auto* self = const_cast<App*>(this);
  const auto printerName = printerService_.configuredPrinter();
  const auto queue = find_if(printerQueues_.begin(), printerQueues_.end(),
                             [&](const PrinterQueueInfo& each) { return each.name == printerName; });
  auto& printer = addRow(rows, "Devices", "printer", "Label printer",
                         printerName.empty() ? "Not set up" : look::fit(printerName, 40),
                         printerName.empty() ? Ink::Muted : Ink::Text);
  if (!printerName.empty()) {
    printer.facts.push_back({"State", queue == printerQueues_.end()
                                          ? "It isn't connected to this computer"
                                          : "It is " + printerStatusWords(queue->statusText)});
    printer.buttons.push_back({"Print a test label", [self, printerName] {
                                 if (self->enqueuePrinterJob(PrinterJobKind::PrintTest, printerName))
                                   self->setMessage("Printing a test label...", 4);
                                 else self->setMessage("The printer is still busy, try again in a moment", 4);
                               }});
  } else {
    printer.facts.push_back({"", printerQueues_.empty()
                                     ? "No printer was found. Connect one to this computer, then look again."
                                     : "Which one prints your labels?"});
  }
  for (const auto& each : printerQueues_) {
    // Each keeps its place, or a second Enter would switch back to the one from before.
    const bool used = each.name == printerName;
    printer.buttons.push_back({(used ? "Using " : "Use ") + look::fit(each.name, 40),
                               [self, used, first = printerName.empty(), name = each.name] {
                                 if (used) return;
                                 self->changeSetting([&name](AppSettings& draft) { draft.printerQueue = name; },
                                                     "Labels go to " + name);
                                 // Now there is a button for a test label in front of them.
                                 if (first && self->settings_.printerQueue == name) ++self->ui_.settings.button;
                               }});
  }
  printer.buttons.push_back({"Look again", [self] { self->refreshPrinterState(); }});
  printer.buttons.push_back({"Help \u2197", [self] { self->openHelp("printer"); }});
  addToggle(rows, "Devices", "autolabel", "Print labels after scans and orders", &AppSettings::autoPrintScannedLabels);
  auto& symbols = addRow(rows, "Devices", "symbols", "Symbols on rack labels",
                         symbolStandardLabel(settings_.symbolStandard), Ink::Text);
  symbols.change = [self](int) {
    self->changeSetting(
        [](AppSettings& draft) {
          draft.symbolStandard = draft.symbolStandard == SymbolStandard::Eu ? SymbolStandard::Us : SymbolStandard::Eu;
        },
        "Rack labels use the other symbols now");
  };
}

void App::addQuickLabelSettings(vector<SettingRow>& rows) const {
  auto* self = const_cast<App*>(this);
  const auto& quick = settings_.quickLabelPresets;
  for (size_t index = 0; index < quick.size(); ++index) {
    auto& label = addRow(rows, "Quick labels", "quick." + to_string(index), "Label " + to_string(index + 1),
                         quick[index], Ink::Text);
    label.text = quick[index];
    label.hint = "Empty takes it away";
    label.save = [self, index](const string& typed) { return self->saveQuickLabel(index, typed); };
    label.print = quick[index];
    label.change = [self, index](int by) {
      const auto to = static_cast<long>(index) + by;
      if (to < 0 || to >= static_cast<long>(self->settings_.quickLabelPresets.size())) return;
      self->changeSetting(
          [index, to](AppSettings& draft) {
            swap(draft.quickLabelPresets[index], draft.quickLabelPresets[static_cast<size_t>(to)]);
          },
          "Moved the label");
      self->ui_.settings.id = "quick." + to_string(to);
    };
  }
  if (quick.size() < kQuickLabelPresetLimit) {
    auto& label = addRow(rows, "Quick labels", "quick.new", "Add a label",
                         quick.empty() ? "The scanner can print them" : "", Ink::Muted);
    label.hint = "Up to " + to_string(kQuickLabelPresetTextLimit) + " letters";
    label.save = [self, at = quick.size()](const string& typed) { return self->saveQuickLabel(at, typed); };
  }
  auto& wire = addRow(rows, "Quick labels", "wire", "Print one label", "", Ink::Muted);
  wire.text = wireLabelText_;
  wire.hint = "It is printed and not kept";
  wire.save = [self](const string& typed) -> string {
    if (trim(typed).empty()) return "Type what to print";
    self->wireLabelText_ = trim(typed);
    self->printWireLabel(self->wireLabelText_);
    return {};
  };
}

string App::saveQuickLabel(size_t index, const string& typed) {
  const auto text = trim(typed);
  // The limit counts bytes, on the scanner and in the file.
  if (text.size() > kQuickLabelPresetTextLimit) return "Too long";
  const bool isNew = index >= settings_.quickLabelPresets.size();
  if (text.empty() && isNew) return "Type what is on it";
  changeSetting(
      [&](AppSettings& draft) {
        auto& labels = draft.quickLabelPresets;
        if (isNew) labels.push_back(text);
        else if (text.empty()) labels.erase(labels.begin() + static_cast<ptrdiff_t>(index));
        else labels[index] = text;
      },
      text.empty() ? "The label is gone" : "Saved the label " + text);
  return {};
}

void App::addDataSettings(vector<SettingRow>& rows) const {
  auto* self = const_cast<App*>(this);
  addRow(rows, "Your data", "backup", "Back up now", "").enter = [self] { self->backupData(); };
  addRow(rows, "Your data", "restore", "Restore a backup", "").enter = [self] { self->restoreData(); };
  addRow(rows, "Your data", "export", "Save all parts as a spreadsheet", "").enter = [self] {
    self->exportInventory();
  };
  addRow(rows, "Your data", "folder", "Folder", look::fit(fromHome(settings_.dataDirectory), 44)).enter = [self] {
    self->settingsDraft_ = self->settings_;
    self->stageInventatoryFolder();
  };
}

void App::addVersionSettings(vector<SettingRow>& rows) const {
  auto* self = const_cast<App*>(this);
  const auto version = softwareVersion();
  const bool newer = isVersionNewer(settings_.latestAvailableVersion, version);
  const bool checking = updateCheckFuture_.valid();
  const string news = checking             ? ", looking for updates..."
                      : newer              ? ", " + settings_.latestAvailableVersion + " is out"
                      : updateCheckFailed_ ? ", looking for updates didn't work"
                                           : "";
  // A build from a branch has the branch in its version, and the news has to fit behind it.
  auto& app = addRow(rows, "The app", "version", "Version", (news.empty() ? version : look::fit(version, 23)) + news,
                     newer ? Ink::Warn : Ink::Text);
  app.facts.push_back(
      {"Last look", updateCheckFailed_ ? "It didn't work, so check your internet"
                    : settings_.lastUpdateCheckUnixSeconds > 0
                        ? nowTimestampString(static_cast<time_t>(settings_.lastUpdateCheckUnixSeconds)) +
                              (newer ? string() : ", this is the newest one")
                        : "Never"});
  if (newer)
    app.buttons.push_back({"Update to " + settings_.latestAvailableVersion, [self] { self->beginSoftwareUpdate(); }});
  app.buttons.push_back({"Look for updates", [self] { self->beginUpdateChecks(); }});
  addToggle(rows, "The app", "autocheck", "Look for updates every day", &AppSettings::updateChecksEnabled);
  addToggle(rows, "The app", "background", "Keep running when it's closed", &AppSettings::backgroundServiceEnabled);
}

}  // namespace inventatory
