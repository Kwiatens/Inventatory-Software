// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Reading and saving settings.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/FileFixtures.h"
#include "support/TestRegistry.h"

#include "App.h"
#include "app/shell/AppBootstrap.h"
#include "core/inventory/Inventory.h"
#include "core/scanner/InventatoryScanProtocol.h"
#include "core/transfer/InventoryTransfer.h"
#include "ui/pages/settings/SettingsPagePrivate.h"
#include "ui/shared/AppUiShared.h"

#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

void testSettingsBridgeNotice() {
  using settings_page_detail::settingsBridgeNotice;
  const auto restarted = settingsBridgeNotice(DeviceServiceRestart::Restarted);
  assert(string(restarted.text) == "Settings saved; device bridge restarted");
  assert(restarted.severity == UiMessageSeverity::Success);
  // A workspace without a usable pairing is not a failed restart.
  const auto unpaired = settingsBridgeNotice(DeviceServiceRestart::DisabledUntilPaired);
  assert(string(unpaired.text).find("could not restart") == string::npos);
  assert(string(unpaired.text).find("until this workspace is paired") != string::npos);
  assert(unpaired.severity == UiMessageSeverity::Info);
  const auto failed = settingsBridgeNotice(DeviceServiceRestart::Failed);
  assert(string(failed.text).find("could not restart") != string::npos);
  assert(failed.severity == UiMessageSeverity::Warning);
}

void testSharedVendorCurrencyPersists() {
  const auto path = testTempRoot() / "inventatory-shared-currency-test.conf";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  // Defaults differ (DigiKey USD, TME EUR), so no shared currency is chosen yet.
  AppSettings settings;
  assert(sharedVendorCurrency(settings).empty());

  // One currency, written into the existing keys only, so an older release still loads the file.
  setSharedVendorCurrency(settings, "PLN");
  assert(settings.digiKeyCurrency == "PLN");
  assert(settings.tmeCurrency == "PLN");
  assert(saveAppSettings(path, settings));
  AppSettings loaded;
  assert(loadAppSettings(path, loaded));
  assert(sharedVendorCurrency(loaded) == "PLN");

  // A file from before the currency was shared, with different values, has none.
  loaded.tmeCurrency = "EUR";
  assert(sharedVendorCurrency(loaded).empty());

  assert(isSupportedVendorCurrency("EUR"));
  assert(isSupportedVendorCurrency("PLN"));
  assert(isSupportedVendorCurrency("USD"));
  assert(!isSupportedVendorCurrency("eur"));
  assert(!isSupportedVendorCurrency("GBP"));
  assert(!isSupportedVendorCurrency(""));
  filesystem::remove(path, cleanupError);
}

void testSharedVendorRegionAndEnabledPersist() {
  const auto path = testTempRoot() / "inventatory-vendor-enabled-test.conf";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  // Defaults differ (DigiKey US, TME PL), so no shared region is chosen yet; every vendor is on.
  AppSettings settings;
  assert(sharedVendorRegion(settings).empty());
  assert(settings.digiKeyEnabled);
  assert(settings.tmeEnabled);
  assert(settings.mouserEnabled);

  setSharedVendorRegion(settings, "DE");
  settings.tmeEnabled = false;
  assert(saveAppSettings(path, settings));
  AppSettings loaded;
  assert(loadAppSettings(path, loaded));
  assert(sharedVendorRegion(loaded) == "DE");
  assert(loaded.digiKeyEnabled);
  assert(!loaded.tmeEnabled);
  assert(loaded.mouserEnabled);

  // An on vendor writes no key, so an older release still reads the file.
  settings.tmeEnabled = true;
  assert(saveAppSettings(path, settings));
  ifstream input(path);
  const string text((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
  assert(text.find("digikey_enabled") == string::npos);
  assert(text.find("tme_enabled") == string::npos);
  assert(text.find("mouser_enabled") == string::npos);

  assert(isValidVendorRegion("DE"));
  assert(isValidVendorRegion("PL"));
  assert(!isValidVendorRegion("de"));
  assert(!isValidVendorRegion("D"));
  assert(!isValidVendorRegion("DEU"));
  assert(!isValidVendorRegion(""));
  filesystem::remove(path, cleanupError);
}

void testParseIntegerInRange() {
  int parsed = 0;
  assert(parseIntegerInRange("42", 0, 100, parsed));
  assert(parsed == 42);
  assert(!parseIntegerInRange("42x", 0, 100, parsed));
  assert(!parseIntegerInRange(" 42", 0, 100, parsed));
  assert(!parseIntegerInRange("", 0, 100, parsed));
  assert(!parseIntegerInRange("2147483648", 0, (numeric_limits<int>::max)(), parsed));
  assert(!parseIntegerInRange("-1", 0, 100, parsed));
}

void testAppSettingsRoundTrip() {
  const auto path = testTempRoot() / "inventatory-app-settings-test.conf";
  AppSettings expected;
  expected.dataDirectory = testTempRoot() / "Inventatory test data";
  expected.printerQueue = "ZDesigner Test Queue";
  expected.autoPrintScannedLabels = false;
  expected.backgroundServiceEnabled = true;
  expected.backgroundConsentAsked = true;
  expected.completedOnboardingVersion = 1;
  expected.updateChecksEnabled = false;
  expected.lastUpdateCheckUnixSeconds = 123456789;
  expected.latestAvailableVersion = "0.1.1";
  expected.latestReleaseUrl = "https://example.invalid/Inventatory/releases/tag/v0.1.1";
  expected.deviceServicePort = 8181;
  expected.digiKeyClientId = "client-id";
  expected.digiKeyAccountId = "account-id";
  expected.digiKeySite = "PL";
  expected.digiKeyLanguage = "pl";
  expected.digiKeyCurrency = "PLN";
  expected.lowStockThreshold = 12;
  expected.appearance.theme = AppearanceTheme::Custom;
  expected.appearance.colors[static_cast<size_t>(AppearanceColorRole::CanvasBg)] = 0x123456;
  expected.appearance.colors[static_cast<size_t>(AppearanceColorRole::Interactive)] = 0xABCDEF;
  expected.appearance.colors[static_cast<size_t>(AppearanceColorRole::DangerBg)] = 0x000000;
  assert(saveAppSettings(path, expected));

  AppSettings loaded;
  assert(loadAppSettings(path, loaded));
  assert(loaded.schemaVersion == 1);
  assert(loaded.completedOnboardingVersion == 1);
  assert(loaded.dataDirectory == expected.dataDirectory);
  assert(loaded.printerQueue == expected.printerQueue);
  assert(!loaded.autoPrintScannedLabels);
  assert(loaded.backgroundServiceEnabled);
  assert(loaded.backgroundConsentAsked);
  assert(!loaded.updateChecksEnabled);
  assert(loaded.lastUpdateCheckUnixSeconds == 123456789);
  assert(loaded.latestAvailableVersion == "0.1.1");
  assert(loaded.latestReleaseUrl == expected.latestReleaseUrl);
  assert(loaded.deviceServicePort == 8181);
  assert(loaded.digiKeyClientId == "client-id");
  assert(loaded.digiKeyAccountId == "account-id");
  assert(loaded.digiKeySite == "PL");
  assert(loaded.digiKeyLanguage == "pl");
  assert(loaded.digiKeyCurrency == "PLN");
  assert(loaded.lowStockThreshold == 12);
  assert(loaded.appearance.theme == AppearanceTheme::Custom);
  assert(loaded.appearance.colors[static_cast<size_t>(AppearanceColorRole::CanvasBg)] == 0x123456);
  assert(loaded.appearance.colors[static_cast<size_t>(AppearanceColorRole::Interactive)] == 0xABCDEF);
  assert(loaded.appearance.colors[static_cast<size_t>(AppearanceColorRole::DangerBg)] == 0x000000);

  uint32_t parsedColor = 0;
  assert(parseAppearanceColorHex(" #aBcDeF ", parsedColor));
  assert(parsedColor == 0xABCDEF);
  assert(appearanceColorHex(parsedColor) == "#ABCDEF");
  assert(parseAppearanceColorHex("000000", parsedColor));
  assert(parsedColor == 0x000000);
  assert(parseAppearanceColorHex("#FFFFFF", parsedColor));
  assert(parsedColor == 0xFFFFFF);
  assert(!parseAppearanceColorHex("#12345", parsedColor));
  assert(!parseAppearanceColorHex("#12345G", parsedColor));

  applyUiAppearance(expected.appearance);
  assert(uiCanvasBg() == ftxui::Color::RGB(0x12, 0x34, 0x56));
  assert(uiAccentColor() == ftxui::Color::RGB(0xAB, 0xCD, 0xEF));
  assert(uiPanelLeftBg() == uiSurfaceBg());
  assert(uiRowSelectedBg() == uiSelectionBg());
  applyUiAppearance(AppearanceSettings{});

  ifstream persisted(path);
  const string text((istreambuf_iterator<char>(persisted)), istreambuf_iterator<char>());
  assert(text.find("client_secret") == string::npos);
  assert(text.find("secret") == string::npos);
  assert(text.find("device_service_port=8181") != string::npos);
  assert(text.find("low_stock_threshold=12") != string::npos);
  assert(text.find("theme=\"custom\"") != string::npos);
  assert(text.find("appearance_canvas_bg=#123456") != string::npos);
  assert(text.find("appearance_interactive=#ABCDEF") != string::npos);
  assert(text.find("quick_label") == string::npos);
  assert(text.find("tolerance_") == string::npos);
  persisted.close();
  error_code removeError;
  filesystem::remove(path, removeError);
  assert(!removeError);
}

void testDataPathSwitchRollsBackWhenSaveFails() {
  auto activePaths = makeInventatoryDataPaths(filesystem::path("C:/Inventatory/current"));
  const auto originalPaths = activePaths;
  int saveAttempts = 0;
  assert(!switchInventatoryDataPathsAfterSaving(activePaths, filesystem::path("C:/Inventatory/new"), [&] {
    ++saveAttempts;
    return false;
  }));
  assert(saveAttempts == 1);
  assert(activePaths.dataDirectory == originalPaths.dataDirectory);
  assert(activePaths.inventory == originalPaths.inventory);
  assert(activePaths.printer == originalPaths.printer);
  assert(activePaths.activity == originalPaths.activity);
  assert(activePaths.scanConfig == originalPaths.scanConfig);

  assert(switchInventatoryDataPathsAfterSaving(activePaths, filesystem::path("C:/Inventatory/new"), [] {
    return true;
  }));
  assert(activePaths.dataDirectory == filesystem::path("C:/Inventatory/new"));
  assert(activePaths.inventory == activePaths.dataDirectory / "inventory.db");
  assert(activePaths.printer == activePaths.dataDirectory / "printer.conf");
}

void testQuickLabelPresetPersistence() {
  // Quick label presets live in the data folder, not the machine-local settings file.
  const auto path = testTempRoot() / "inventatory-quick-labels-test.conf";
  error_code removeError;
  filesystem::remove(path, removeError);

  vector<string> missingPresets;
  uint32_t missingRevision = 1;
  assert(!loadQuickLabels(path, missingPresets, missingRevision));

  const vector<string> presets = {"5V", "GND", "12V"};
  assert(saveQuickLabels(path, presets, 9));

  vector<string> loadedPresets;
  uint32_t loadedRevision = 1;
  assert(loadQuickLabels(path, loadedPresets, loadedRevision));
  assert(loadedPresets == presets);
  assert(loadedRevision == 9);

  filesystem::remove(path, removeError);
  assert(!removeError);
}

void testAtomicAuxiliaryFiles() {
  // Small files validate before publication and keep the last good bytes on rejection.
  const auto root = testTempRoot() / "inventatory-atomic-auxiliary-test";
  error_code cleanupError;
  filesystem::remove_all(root, cleanupError);
  assert(!cleanupError);
  assert(filesystem::create_directories(root));

  const auto readBytes = [](const filesystem::path& path) {
    ifstream input(path, ios::binary);
    return string((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
  };

  AppSettings original;
  original.dataDirectory = root / "unicode-данные-测试";
  original.printerQueue = "Queue";
  const auto settingsPath = root / "settings.conf";
  assert(saveAppSettings(settingsPath, original));
  const auto settingsBytes = readBytes(settingsPath);

  auto oversizedSettings = original;
  oversizedSettings.printerQueue.assign(1025, 'x');
  assert(!saveAppSettings(settingsPath, oversizedSettings));
  assert(readBytes(settingsPath) == settingsBytes);

  const auto replacementTarget = root / "replacement-target";
  assert(filesystem::create_directory(replacementTarget));
  assert(!saveAppSettings(replacementTarget, original));
  assert(filesystem::is_directory(replacementTarget));

  const auto quickPath = quickLabelsPath(original.dataDirectory);
  const vector<string> labels = {"5V", "GND"};
  assert(saveQuickLabels(quickPath, labels, 4));
  const auto quickBytes = readBytes(quickPath);
  auto tooManyLabels = labels;
  tooManyLabels.resize(kQuickLabelPresetLimit + 1, "extra");
  assert(!saveQuickLabels(quickPath, tooManyLabels, 4));
  assert(readBytes(quickPath) == quickBytes);
  assert(!saveQuickLabels(quickPath, {string(kQuickLabelPresetTextLimit + 1, 'x')}, 4));
  assert(readBytes(quickPath) == quickBytes);

  const auto malformedQuickPath = root / "malformed-quick-labels.conf";
  {
    ofstream malformed(malformedQuickPath, ios::binary | ios::trunc);
    malformed << "quick_label=\"unterminated\n";
  }
  vector<string> preservedLabels = labels;
  uint32_t preservedRevision = 4;
  assert(!loadQuickLabels(malformedQuickPath, preservedLabels, preservedRevision));
  assert(preservedLabels == labels);
  assert(preservedRevision == 4);
  {
    ofstream oversized(malformedQuickPath, ios::binary | ios::trunc);
    oversized << string(16U * 1024U + 1U, 'x');
  }
  assert(!loadQuickLabels(malformedQuickPath, preservedLabels, preservedRevision));

  const auto activityPath = root / "activity.tsv";
  const vector<ActivityEntry> activities = {{123, "scan", "unicode-данные-测试"}};
  assert(saveActivities(activityPath, activities));
  const auto activityBytes = readBytes(activityPath);
  assert(!saveActivities(activityPath, {{123, "bad\nkind", "message"}}));
  assert(readBytes(activityPath) == activityBytes);
  const auto activityReplacementTarget = root / "activity-replacement-target";
  assert(filesystem::create_directory(activityReplacementTarget));
  assert(!saveActivities(activityReplacementTarget, activities));
  assert(filesystem::is_directory(activityReplacementTarget));

  AppSettings loadedSettings;
  assert(loadAppSettings(settingsPath, loadedSettings));
  assert(loadedSettings.dataDirectory == original.dataDirectory);
  vector<string> loadedLabels;
  uint32_t loadedRevision = 1;
  assert(loadQuickLabels(quickPath, loadedLabels, loadedRevision));
  assert(loadedLabels == labels);
  assert(loadedRevision == 4);
  vector<ActivityEntry> loadedActivities;
  assert(loadActivities(activityPath, loadedActivities));
  assert(loadedActivities.size() == activities.size());
  assert(loadedActivities[0].timestamp == activities[0].timestamp);
  assert(loadedActivities[0].kind == activities[0].kind);
  {
    ofstream trailingActivity(activityPath, ios::binary | ios::trunc);
    trailingActivity << "123 \"scan\" \"valid prefix\" trailing-garbage\n";
  }
  loadedActivities.clear();
  assert(!loadActivities(activityPath, loadedActivities));
  assert(saveActivities(activityPath, activities));
  assert(loadActivities(activityPath, loadedActivities));
  assert(loadedActivities[0].message == activities[0].message);
  {
    ofstream malformed(activityPath, ios::binary | ios::trunc);
    malformed << "123 \"scan\" \"unterminated\n";
  }
  const vector<ActivityEntry> preservedActivities = loadedActivities;
  assert(!loadActivities(activityPath, loadedActivities));
  assert(loadedActivities.size() == preservedActivities.size());
  assert(loadedActivities[0].message == preservedActivities[0].message);

  // Doubled quotes can push a valid message past the loader's line limit, so save cuts it.
  {
    const string quotes(64U * 1024U, '"');
    string multibyte;
    while (multibyte.size() < 64U * 1024U - 4U) multibyte += "\xC5\x82\"";
    const vector<ActivityEntry> oversized = {{1, "import", quotes}, {2, "import", multibyte}, {3, "scan", "short"}};
    assert(saveActivities(activityPath, oversized));
    vector<ActivityEntry> reloaded;
    assert(loadActivities(activityPath, reloaded));
    assert(reloaded.size() == 3);
    assert(reloaded[0].message.size() < quotes.size());
    assert(reloaded[0].message.size() > 1024U);
    assert(reloaded[0].message.substr(reloaded[0].message.size() - 3) == "...");
    assert(reloaded[1].message.size() < multibyte.size());
    assert(reloaded[1].message.substr(reloaded[1].message.size() - 3) == "...");
    // The cut never leaves half a two-byte character in front of the marker.
    const auto body = reloaded[1].message.substr(0, reloaded[1].message.size() - 3);
    assert(!body.empty());
    assert(body.back() == '"' || body.substr(body.size() - 2) == "\xC5\x82");
    assert(reloaded[2].message == "short");
  }

  filesystem::remove_all(root, cleanupError);
  assert(!cleanupError);
}

void testUnsupportedSettingsSchemaIsRejected() {
  const auto path = testTempRoot() / "inventatory-unsupported-settings-test.conf";
  ofstream unsupported(path, ios::trunc);
  unsupported << "schema_version=0\n";
  unsupported.close();
  AppSettings loaded;
  assert(!loadAppSettings(path, loaded));
  ifstream preserved(path);
  const string preservedText((istreambuf_iterator<char>(preserved)), istreambuf_iterator<char>());
  assert(preservedText.find("schema_version=0") != string::npos);
  preserved.close();
  error_code removeError;
  filesystem::remove(path, removeError);
  assert(!removeError);
}

void testLegacySettingsAppearanceFallback() {
  const auto path = testTempRoot() / "inventatory-legacy-settings-test.conf";
  ofstream legacy(path, ios::trunc);
  legacy << "schema_version=1\n";
  legacy << "data_directory=\"legacy\"\n";
  legacy << "appearance_canvas_bg=#1234G7\n";
  legacy << "tolerance_capacitance=0.02\n";
  legacy.close();
  AppSettings loaded;
  assert(loadAppSettings(path, loaded));
  // The malformed colour falls back to the default, so the file holds the Light palette and becomes Light.
  assert(loaded.appearance.theme == AppearanceTheme::Light);
  assert(loaded.appearance.colors == kLightAppearancePalette);
  error_code removeError;
  filesystem::remove(path, removeError);
  assert(!removeError);
}

void testLegacyWarningDangerColorsUpgradeToCurrentDefaults() {
  AppearanceSettings appearance;
  const auto at = [&](AppearanceColorRole role) -> uint32_t& { return appearance.colors[static_cast<size_t>(role)]; };
  const auto current = [&](AppearanceColorRole role) { return kSlateAppearancePalette[static_cast<size_t>(role)]; };
  // Old Slate values upgrade to the last Slate value, but a colour the user customised (DangerBg) is kept.
  at(AppearanceColorRole::WarningText) = 0xD8B56B;
  at(AppearanceColorRole::DangerText) = 0xE08C83;
  at(AppearanceColorRole::WarningBg) = 0x3A3327;
  at(AppearanceColorRole::DangerBg) = 0x112233;
  at(AppearanceColorRole::DangerFlashBg) = 0x70403B;
  assert(upgradeLegacyAppearanceDefaults(appearance));
  assert(at(AppearanceColorRole::WarningText) == current(AppearanceColorRole::WarningText));
  assert(at(AppearanceColorRole::DangerText) == current(AppearanceColorRole::DangerText));
  assert(at(AppearanceColorRole::WarningBg) == current(AppearanceColorRole::WarningBg));
  assert(at(AppearanceColorRole::DangerFlashBg) == current(AppearanceColorRole::DangerFlashBg));
  assert(at(AppearanceColorRole::DangerBg) == 0x112233);
  assert(!upgradeLegacyAppearanceDefaults(appearance));

  // Earlier palettes upgrade too; a customised colour is never touched.
  AppearanceSettings apricot;
  const auto role = [&](AppearanceColorRole r) -> uint32_t& { return apricot.colors[static_cast<size_t>(r)]; };
  role(AppearanceColorRole::PrimaryText) = 0xF1EEE5;
  role(AppearanceColorRole::SecondaryText) = 0xCAD0CA;
  role(AppearanceColorRole::Success) = 0xA5C9A5;
  role(AppearanceColorRole::WarningText) = 0xE5A77C;
  role(AppearanceColorRole::DangerText) = 0xE4707C;
  role(AppearanceColorRole::WarningBg) = 0x3B2F28;
  role(AppearanceColorRole::DangerBg) = 0x43262B;
  role(AppearanceColorRole::DangerFlashBg) = 0x123456;
  assert(upgradeLegacyAppearanceDefaults(apricot));
  for (const auto r : {AppearanceColorRole::PrimaryText, AppearanceColorRole::SecondaryText, AppearanceColorRole::Success,
                       AppearanceColorRole::WarningText, AppearanceColorRole::DangerText, AppearanceColorRole::WarningBg,
                       AppearanceColorRole::DangerBg}) {
    assert(role(r) == current(r));
  }
  assert(role(AppearanceColorRole::DangerFlashBg) == 0x123456);
  assert(!upgradeLegacyAppearanceDefaults(apricot));

  // A file from before themes: no theme line. An old Slate palette becomes Dark, custom colours stay Custom.
  const auto path = testTempRoot() / "inventatory-legacy-palette-settings-test.conf";
  const auto saveWithoutTheme = [&](const AppearancePalette& colors) {
    AppSettings settings;
    settings.dataDirectory = "legacy-palette";
    settings.appearance.theme = AppearanceTheme::Custom;
    settings.appearance.colors = colors;
    assert(saveAppSettings(path, settings));
    ifstream in(path);
    string line, kept;
    while (getline(in, line)) {
      if (line.rfind("theme=", 0) != 0) kept += line + "\n";
    }
    in.close();
    ofstream out(path, ios::trunc);
    out << kept;
  };
  auto slate = kSlateAppearancePalette;
  slate[static_cast<size_t>(AppearanceColorRole::WarningText)] = 0xD8B56B;
  saveWithoutTheme(slate);
  AppSettings loaded;
  assert(loadAppSettings(path, loaded));
  assert(loaded.appearance.theme == AppearanceTheme::Dark);
  assert(loaded.appearance.colors == kDarkAppearancePalette);

  auto custom = kSlateAppearancePalette;
  custom[static_cast<size_t>(AppearanceColorRole::CanvasBg)] = 0x101820;
  saveWithoutTheme(custom);
  assert(loadAppSettings(path, loaded));
  assert(loaded.appearance.theme == AppearanceTheme::Custom);
  assert(loaded.appearance.colors == custom);

  // A built-in theme always loads its current palette, whatever colours the file holds.
  AppSettings dark;
  dark.dataDirectory = "legacy-palette";
  selectAppearanceTheme(dark.appearance, AppearanceTheme::Dark);
  dark.appearance.colors[0] = 0x000000;
  assert(saveAppSettings(path, dark));
  assert(loadAppSettings(path, loaded));
  assert(loaded.appearance.theme == AppearanceTheme::Dark);
  assert(loaded.appearance.colors == kDarkAppearancePalette);

  error_code removeError;
  filesystem::remove(path, removeError);
  assert(!removeError);
}

void testInvalidLowStockThresholdIsRejected() {
  const auto path = testTempRoot() / "inventatory-invalid-threshold-settings-test.conf";
  ofstream invalid(path, ios::trunc);
  invalid << "schema_version=1\n";
  invalid << "low_stock_threshold=0\n";
  invalid.close();
  AppSettings loaded;
  assert(!loadAppSettings(path, loaded));
  error_code removeError;
  filesystem::remove(path, removeError);
  assert(!removeError);
}

void testDigiKeySettingsFieldLimits() {
  // Editor and validator share these limits, so any value accepted on screen saves.
  const auto path = testTempRoot() / "inventatory-digikey-field-limits-test.conf";
  AppSettings limits;
  limits.digiKeyClientId = string(kMaxDigiKeyFieldBytes, 'c');
  limits.digiKeyAccountId = string(kMaxDigiKeyFieldBytes, 'a');
  limits.digiKeySite = string(kMaxDigiKeyLocaleFieldBytes, 's');
  limits.digiKeyLanguage = string(kMaxDigiKeyLocaleFieldBytes, 'l');
  limits.digiKeyCurrency = string(kMaxDigiKeyLocaleFieldBytes, 'u');
  assert(saveAppSettings(path, limits));
  AppSettings loaded;
  assert(loadAppSettings(path, loaded));
  assert(loaded.digiKeySite == limits.digiKeySite);
  assert(loaded.digiKeyCurrency == limits.digiKeyCurrency);

  // One byte over each limit must be rejected, and the last good file must stay in place.
  const auto oneOver = [&](AppSettings candidate, auto mutate) {
    mutate(candidate);
    return !saveAppSettings(path, candidate);
  };
  assert(oneOver(limits, [](AppSettings& s) { s.digiKeyClientId.push_back('c'); }));
  assert(oneOver(limits, [](AppSettings& s) { s.digiKeyAccountId.push_back('a'); }));
  assert(oneOver(limits, [](AppSettings& s) { s.digiKeySite.push_back('s'); }));
  assert(oneOver(limits, [](AppSettings& s) { s.digiKeyLanguage.push_back('l'); }));
  assert(oneOver(limits, [](AppSettings& s) { s.digiKeyCurrency.push_back('u'); }));
  AppSettings afterRejects;
  assert(loadAppSettings(path, afterRejects));
  assert(afterRejects.digiKeySite == limits.digiKeySite);
  assert(afterRejects.digiKeyCurrency == limits.digiKeyCurrency);
  assert(afterRejects.digiKeyClientId == limits.digiKeyClientId);
  error_code removeError;
  filesystem::remove(path, removeError);
  assert(!removeError);
}

void testSymbolStandardPersistence() {
  // The EU default is not written, so older releases can still read the file.
  const auto path = testTempRoot() / "inventatory-symbol-standard-settings-test.conf";
  AppSettings defaults;
  defaults.dataDirectory = "data";
  assert(saveAppSettings(path, defaults));
  {
    ifstream saved(path);
    const string text((istreambuf_iterator<char>(saved)), istreambuf_iterator<char>());
    assert(text.find("symbol_standard") == string::npos);
  }
  AppSettings loaded;
  loaded.symbolStandard = SymbolStandard::Us;
  assert(loadAppSettings(path, loaded));
  assert(loaded.symbolStandard == SymbolStandard::Eu);

  defaults.symbolStandard = SymbolStandard::Us;
  assert(saveAppSettings(path, defaults));
  string savedText;
  {
    ifstream saved(path);
    savedText.assign((istreambuf_iterator<char>(saved)), istreambuf_iterator<char>());
  }
  assert(savedText.find("symbol_standard=\"us\"\n") != string::npos);
  AppSettings reloaded;
  assert(loadAppSettings(path, reloaded));
  assert(reloaded.symbolStandard == SymbolStandard::Us);

  // An unknown value and a repeated key both invalidate the file rather than silently falling back.
  const auto writeWith = [&](const string& extra) {
    ofstream out(path, ios::trunc);
    out << savedText.substr(0, savedText.find("symbol_standard=")) << extra;
  };
  writeWith("symbol_standard=\"iso\"\n");
  assert(!loadAppSettings(path, reloaded));
  writeWith("symbol_standard=\"us\"\nsymbol_standard=\"eu\"\n");
  assert(!loadAppSettings(path, reloaded));
  writeWith("symbol_standard=us\n");
  assert(!loadAppSettings(path, reloaded));
  error_code removeError;
  filesystem::remove(path, removeError);
  assert(!removeError);
}

// A file that is written in place is empty for a moment, and a power cut then loses every setting. A
// second name for the old file shows how it was done: only a new file leaves the old one as it was.
void testSettingsAreReplacedNotWrittenInPlace() {
  const auto root = testTempRoot() / "settings-replaced";
  filesystem::create_directories(root);
  AppSettings settings;
  settings.printerQueue = "Old";
  assert(saveAppSettings(root / "settings.conf", settings));
  const auto before = readTextFile(root / "settings.conf");
  filesystem::create_hard_link(root / "settings.conf", root / "old-file");
  settings.printerQueue = "New";
  assert(saveAppSettings(root / "settings.conf", settings));
  assert(readTextFile(root / "settings.conf") != before);
  assert(readTextFile(root / "old-file") == before);
}

// Half of the file is gone after a crash of the disk. Using the rest would save the loss for good.
void testSettingsWithAGarbledLineAreNotUsed() {
  const auto path = testTempRoot() / "settings-garbled.conf";
  assert(saveAppSettings(path, AppSettings()));
  AppSettings settings;
  assert(loadAppSettings(path, settings));
  ofstream(path, ios::binary | ios::app) << "\x01\x02 half a li\n";
  assert(!loadAppSettings(path, settings));
}

}  // namespace

void inventatory_test::registerSettingsTests(TestList& tests) {
  tests.add("settings", "ParseIntegerInRange", testParseIntegerInRange);
  tests.add("settings", "AppSettingsRoundTrip", testAppSettingsRoundTrip);
  tests.add("settings", "DataPathSwitchRollsBackWhenSaveFails", testDataPathSwitchRollsBackWhenSaveFails);
  tests.add("settings", "QuickLabelPresetPersistence", testQuickLabelPresetPersistence);
  tests.add("settings", "AtomicAuxiliaryFiles", testAtomicAuxiliaryFiles);
  tests.add("settings", "UnsupportedSettingsSchemaIsRejected", testUnsupportedSettingsSchemaIsRejected);
  tests.add("settings", "LegacySettingsAppearanceFallback", testLegacySettingsAppearanceFallback);
  tests.add("settings", "LegacyWarningDangerColorsUpgrade", testLegacyWarningDangerColorsUpgradeToCurrentDefaults);
  tests.add("settings", "InvalidLowStockThresholdIsRejected", testInvalidLowStockThresholdIsRejected);
  tests.add("settings", "DigiKeySettingsFieldLimits", testDigiKeySettingsFieldLimits);
  tests.add("settings", "SymbolStandardPersistence", testSymbolStandardPersistence);
  tests.add("settings", "SharedVendorCurrencyPersists", testSharedVendorCurrencyPersists);
  tests.add("settings", "SharedVendorRegionAndEnabledPersist", testSharedVendorRegionAndEnabledPersist);
  tests.add("settings", "SettingsBridgeNotice", testSettingsBridgeNotice);
  tests.add("settings", "SettingsAreReplacedNotWrittenInPlace", testSettingsAreReplacedNotWrittenInPlace);
  tests.add("settings", "SettingsWithAGarbledLineAreNotUsed", testSettingsWithAGarbledLineAreNotUsed);
}
