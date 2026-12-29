// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/settings/AppSettings.h"

#include "core/storage/AtomicFile.h"
#include "core/scanner/InventatoryScanProtocol.h"
#include "platform/system/Environment.h"

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>

namespace inventatory {

using namespace std;

namespace {

// Larger than the app ever writes. A file beyond these limits is damaged, and is refused instead of loaded.
constexpr size_t kMaxSettingsFileBytes = 64U * 1024U;
constexpr size_t kMaxQuickLabelsFileBytes = 16U * 1024U;
constexpr size_t kMaxDataDirectoryBytes = 32767U;  // the longest path Windows accepts
constexpr size_t kMaxPrinterQueueBytes = 1024U;
constexpr size_t kMaxVersionBytes = 128U;
constexpr size_t kMaxUrlBytes = 4096U;

// A setting kept as one line of text, with the longest value the file may hold.
struct TextSetting {
  const char* key;
  string AppSettings::* value;
  size_t maximum;
};

constexpr TextSetting kTextSettings[] = {
    {"printer_queue", &AppSettings::printerQueue, kMaxPrinterQueueBytes},
    {"latest_available_version", &AppSettings::latestAvailableVersion, kMaxVersionBytes},
    {"latest_release_url", &AppSettings::latestReleaseUrl, kMaxUrlBytes},
    {"digikey_client_id", &AppSettings::digiKeyClientId, kMaxDigiKeyFieldBytes},
    {"digikey_account_id", &AppSettings::digiKeyAccountId, kMaxDigiKeyFieldBytes},
    {"digikey_site", &AppSettings::digiKeySite, kMaxDigiKeyLocaleFieldBytes},
    {"digikey_language", &AppSettings::digiKeyLanguage, kMaxDigiKeyLocaleFieldBytes},
    {"digikey_currency", &AppSettings::digiKeyCurrency, kMaxDigiKeyLocaleFieldBytes},
    {"tme_country", &AppSettings::tmeCountry, kMaxTmeLocaleFieldBytes},
    {"tme_language", &AppSettings::tmeLanguage, kMaxTmeLocaleFieldBytes},
    {"tme_currency", &AppSettings::tmeCurrency, kMaxTmeLocaleFieldBytes},
};

struct SwitchSetting {
  const char* key;
  bool AppSettings::* value;
};

constexpr SwitchSetting kSwitchSettings[] = {
    {"auto_print_scanned_labels", &AppSettings::autoPrintScannedLabels},
    {"background_service_enabled", &AppSettings::backgroundServiceEnabled},
    {"background_consent_asked", &AppSettings::backgroundConsentAsked},
    {"update_checks_enabled", &AppSettings::updateChecksEnabled},
    {"digikey_enabled", &AppSettings::digiKeyEnabled},
    {"tme_enabled", &AppSettings::tmeEnabled},
    {"mouser_enabled", &AppSettings::mouserEnabled},
};

template <typename Setting, size_t Count>
const Setting* findSetting(const Setting (&settings)[Count], const string& key) {
  const auto found = find_if(begin(settings), end(settings),
                             [&](const Setting& setting) { return key == setting.key; });
  return found == end(settings) ? nullptr : found;
}

// One line of the file: short enough and with no line break or NUL in it.
bool validSettingText(const string& value, size_t maximum) {
  return value.size() <= maximum && value.find_first_of(string("\r\n\0", 3)) == string::npos;
}

// The path as it is written to the file, or nothing when it has no UTF-8 form.
optional<string> settingPathText(const filesystem::path& path) {
  try {
    return path.u8string();
  } catch (...) {
    return nullopt;
  }
}

bool validSettingTexts(const AppSettings& settings) {
  const auto dataDirectory = settingPathText(settings.dataDirectory);
  return dataDirectory && validSettingText(*dataDirectory, kMaxDataDirectoryBytes) &&
         all_of(begin(kTextSettings), end(kTextSettings),
                [&](const TextSetting& setting) { return validSettingText(settings.*setting.value, setting.maximum); });
}

bool validQuickLabel(const string& value) {
  return !value.empty() && validSettingText(value, kQuickLabelPresetTextLimit);
}

bool validQuickLabels(const vector<string>& presets, uint32_t revision) {
  if (revision == 0 || presets.size() > kQuickLabelPresetLimit) return false;
  return all_of(presets.begin(), presets.end(), validQuickLabel);
}

bool validAppSettings(const AppSettings& settings) {
  return settings.schemaVersion == 1 && settings.completedOnboardingVersion >= 0 && settings.deviceServicePort != 0 &&
         settings.lowStockThreshold > 0 && settings.appearance.colors.size() == kAppearanceColorCount &&
         validSettingTexts(settings) && validQuickLabels(settings.quickLabelPresets, settings.quickLabelRevision);
}

bool fileWithinLimit(const filesystem::path& path, size_t maximum) {
  error_code error;
  const auto size = filesystem::file_size(path, error);
  return !error && size <= maximum;
}

bool parseQuotedValue(istringstream& input, string& value) {
  if (!(input >> quoted(value))) return false;
  string trailing;
  return !(input >> trailing);
}

bool parseUnsignedValue(istringstream& input, uint64_t& value) {
  string encoded;
  if (!(input >> encoded) || encoded.empty()) return false;
  size_t consumed = 0;
  try {
    value = stoull(encoded, &consumed, 10);
  } catch (...) {
    return false;
  }
  string trailing;
  return consumed == encoded.size() && !(input >> trailing);
}

bool parseBoolValue(istringstream& input, bool& value) {
  string encoded;
  string trailing;
  if (!(input >> encoded) || (input >> trailing)) return false;
  value = encoded == "1" || encoded == "true";
  return value || encoded == "0" || encoded == "false";
}

// Keys a file may leave out; the setting then keeps its default. A new setting goes here, or every
// settings file written before it is refused.
bool isOptionalSettingsKey(const string& key) {
  static const set<string> keys = {"tme_country", "tme_language",   "tme_currency",    "digikey_enabled",
                                   "tme_enabled", "mouser_enabled", "symbol_standard", "theme"};
  return keys.count(key) != 0;
}

// Keys every current file has. One that is missing means the file is damaged.
const set<string>& requiredSettingsKeys() {
  static const set<string> keys = [] {
    set<string> result = {"schema_version",
                          "completed_onboarding_version",
                          "data_directory",
                          "printer_queue",
                          "auto_print_scanned_labels",
                          "background_service_enabled",
                          "background_consent_asked",
                          "update_checks_enabled",
                          "last_update_check_unix_seconds",
                          "latest_available_version",
                          "latest_release_url",
                          "device_service_port",
                          "digikey_client_id",
                          "digikey_account_id",
                          "digikey_site",
                          "digikey_language",
                          "digikey_currency",
                          "low_stock_threshold"};
    for (size_t index = 0; index < kAppearanceColorCount; ++index) {
      result.insert(string("appearance_") + appearanceColorKey(static_cast<AppearanceColorRole>(index)));
    }
    return result;
  }();
  return keys;
}

}  // namespace

string sharedVendorCurrency(const AppSettings& settings) {
  if (settings.digiKeyCurrency != settings.tmeCurrency) return {};
  return settings.digiKeyCurrency;
}

void setSharedVendorCurrency(AppSettings& settings, const string& currency) {
  settings.digiKeyCurrency = currency;
  settings.tmeCurrency = currency;
}

string sharedVendorRegion(const AppSettings& settings) {
  if (settings.digiKeySite != settings.tmeCountry) return {};
  return settings.digiKeySite;
}

void setSharedVendorRegion(AppSettings& settings, const string& region) {
  settings.digiKeySite = region;
  settings.tmeCountry = region;
}

bool isValidVendorRegion(const string& region) {
  return region.size() == 2 &&
         all_of(region.begin(), region.end(), [](unsigned char c) { return c >= 'A' && c <= 'Z'; });
}

// TME prices in EUR, PLN and USD; DigiKey answers in each where the site sells in it.
const vector<string>& supportedVendorCurrencies() {
  static const vector<string> currencies = {"EUR", "PLN", "USD"};
  return currencies;
}

bool isSupportedVendorCurrency(const string& currency) {
  const auto& currencies = supportedVendorCurrencies();
  return find(currencies.begin(), currencies.end(), currency) != currencies.end();
}

filesystem::path appSettingsDirectory() {
#ifdef _WIN32
  if (const auto value = environmentValue("LOCALAPPDATA"); value.has_value() && !value->empty()) {
    return filesystem::u8path(*value) / "Inventatory";
  }
  if (const auto value = environmentValue("USERPROFILE"); value.has_value() && !value->empty()) {
    return filesystem::u8path(*value) / "AppData" / "Local" / "Inventatory";
  }
  return filesystem::current_path() / ".inventatory";
#else
  return xdgConfigHome() / "Inventatory";
#endif
}

filesystem::path appSettingsPath() { return appSettingsDirectory() / "settings.conf"; }

bool loadAppSettings(const filesystem::path& path, AppSettings& settings) {
  if (!fileWithinLimit(path, kMaxSettingsFileBytes)) return false;
  ifstream input(path);
  if (!input) return false;

  AppSettings loaded;
  set<string> seenRequiredKeys;
  set<string> seenOptionalKeys;
  bool legacyFormat = false;
  bool malformedLine = false;
  bool malformedAppearance = false;
  string line;
  while (getline(input, line)) {
    const auto equals = line.find('=');
    if (equals == string::npos) {
      malformedLine = true;
      continue;
    }
    auto key = line.substr(0, equals);
    if (key == "bridge_port") {
      // The older name of device_service_port.
      legacyFormat = true;
      key = "device_service_port";
    } else if (key == "quick_label" || key == "quick_label_revision" || key.rfind("tolerance_", 0) == 0) {
      // From older files, and ignored. Quick labels now have their own file.
      legacyFormat = true;
      continue;
    }
    if (requiredSettingsKeys().count(key) != 0) {
      if (!seenRequiredKeys.insert(key).second) return false;
    } else if (!isOptionalSettingsKey(key) || !seenOptionalKeys.insert(key).second) {
      return false;
    }
    istringstream value(line.substr(equals + 1));
    if (const auto* text = findSetting(kTextSettings, key)) {
      if (!parseQuotedValue(value, loaded.*text->value)) return false;
    } else if (const auto* onOff = findSetting(kSwitchSettings, key)) {
      if (!parseBoolValue(value, loaded.*onOff->value)) return false;
    } else if (key == "schema_version") {
      uint64_t parsed = 0;
      if (!parseUnsignedValue(value, parsed) || parsed < 1 || parsed > 2) return false;
      // A version 2 file is read like the older ones, and saved as version 1 again.
      if (parsed == 2) legacyFormat = true;
    } else if (key == "completed_onboarding_version") {
      uint64_t parsed = 0;
      if (!parseUnsignedValue(value, parsed) || parsed > numeric_limits<int>::max()) return false;
      loaded.completedOnboardingVersion = static_cast<int>(parsed);
    } else if (key == "data_directory") {
      string decoded;
      if (!parseQuotedValue(value, decoded) || decoded.size() > kMaxDataDirectoryBytes) return false;
      try {
        loaded.dataDirectory = filesystem::u8path(decoded);
      } catch (...) {
        return false;
      }
    } else if (key == "last_update_check_unix_seconds") {
      uint64_t parsed = 0;
      if (!parseUnsignedValue(value, parsed) || parsed > static_cast<uint64_t>((numeric_limits<int64_t>::max)()))
        return false;
      loaded.lastUpdateCheckUnixSeconds = static_cast<int64_t>(parsed);
    } else if (key == "device_service_port") {
      uint64_t port = 0;
      if (!parseUnsignedValue(value, port) || port < 1 || port > 65535) return false;
      loaded.deviceServicePort = static_cast<uint16_t>(port);
    } else if (key == "theme") {
      string text;
      if (!parseQuotedValue(value, text) || !parseAppearanceTheme(text, loaded.appearance.theme)) return false;
    } else if (key == "symbol_standard") {
      string text;
      if (!parseQuotedValue(value, text) || !parseSymbolStandard(text, loaded.symbolStandard)) return false;
    } else if (key == "low_stock_threshold") {
      uint64_t threshold = 0;
      if (!parseUnsignedValue(value, threshold) || threshold == 0 || threshold > numeric_limits<int>::max())
        return false;
      loaded.lowStockThreshold = static_cast<int>(threshold);
    } else {
      // What is left are the appearance_ colours.
      for (size_t index = 0; index < kAppearanceColorCount; ++index) {
        if (key != string("appearance_") + appearanceColorKey(static_cast<AppearanceColorRole>(index))) continue;
        string encoded;
        string trailing;
        if (!(value >> encoded) || (value >> trailing)) return false;
        if (!parseAppearanceColorHex(encoded, loaded.appearance.colors[index])) malformedAppearance = true;
        break;
      }
    }
  }
  if (!input.eof() || malformedLine || (malformedAppearance && !legacyFormat) || !validSettingTexts(loaded))
    return false;
  if (!legacyFormat && seenRequiredKeys != requiredSettingsKeys()) return false;
  // Files from before themes have no theme line; their colours decide it. A built-in theme always shows its
  // current palette, so a palette change in an update reaches everyone who did not pick their own colours.
  if (seenOptionalKeys.count("theme") == 0) {
    migrateAppearanceWithoutTheme(loaded.appearance);
  } else {
    selectAppearanceTheme(loaded.appearance, loaded.appearance.theme);
  }
  settings = move(loaded);
  return true;
}

bool saveAppSettings(const filesystem::path& path, const AppSettings& settings) {
  if (!validAppSettings(settings)) return false;

  const auto dataDirectory = settingPathText(settings.dataDirectory);
  if (!dataDirectory) return false;
  ostringstream output;
  output << "schema_version=" << settings.schemaVersion << '\n'
         << "completed_onboarding_version=" << settings.completedOnboardingVersion << '\n'
         << "data_directory=" << quoted(*dataDirectory) << '\n'
         << "printer_queue=" << quoted(settings.printerQueue) << '\n'
         << "auto_print_scanned_labels=" << (settings.autoPrintScannedLabels ? "true" : "false") << '\n'
         << "background_service_enabled=" << (settings.backgroundServiceEnabled ? "true" : "false") << '\n'
         << "background_consent_asked=" << (settings.backgroundConsentAsked ? "true" : "false") << '\n'
         << "update_checks_enabled=" << (settings.updateChecksEnabled ? "true" : "false") << '\n'
         << "last_update_check_unix_seconds=" << settings.lastUpdateCheckUnixSeconds << '\n'
         << "latest_available_version=" << quoted(settings.latestAvailableVersion) << '\n'
         << "latest_release_url=" << quoted(settings.latestReleaseUrl) << '\n'
         << "device_service_port=" << settings.deviceServicePort << '\n'
         << "digikey_client_id=" << quoted(settings.digiKeyClientId) << '\n'
         << "digikey_account_id=" << quoted(settings.digiKeyAccountId) << '\n'
         << "digikey_site=" << quoted(settings.digiKeySite) << '\n'
         << "digikey_language=" << quoted(settings.digiKeyLanguage) << '\n'
         << "digikey_currency=" << quoted(settings.digiKeyCurrency) << '\n'
         << "low_stock_threshold=" << settings.lowStockThreshold << '\n';
  // Optional like symbol_standard: written only when not the default, so older files still load.
  const AppSettings defaults;
  if (settings.tmeCountry != defaults.tmeCountry) output << "tme_country=" << quoted(settings.tmeCountry) << '\n';
  if (settings.tmeLanguage != defaults.tmeLanguage) output << "tme_language=" << quoted(settings.tmeLanguage) << '\n';
  if (settings.tmeCurrency != defaults.tmeCurrency) output << "tme_currency=" << quoted(settings.tmeCurrency) << '\n';
  if (!settings.digiKeyEnabled) output << "digikey_enabled=false\n";
  if (!settings.tmeEnabled) output << "tme_enabled=false\n";
  if (!settings.mouserEnabled) output << "mouser_enabled=false\n";
  if (settings.symbolStandard != SymbolStandard::Eu) {
    output << "symbol_standard=" << quoted(symbolStandardKey(settings.symbolStandard)) << '\n';
  }
  // Always written: a file without it is one from before themes.
  output << "theme=" << quoted(appearanceThemeKey(settings.appearance.theme)) << '\n';
  for (size_t index = 0; index < kAppearanceColorCount; ++index) {
    const auto role = static_cast<AppearanceColorRole>(index);
    output << "appearance_" << appearanceColorKey(role) << '=' << appearanceColorHex(settings.appearance.colors[index])
           << '\n';
  }
  const auto text = output.str();
  if (text.size() > kMaxSettingsFileBytes) return false;
  string error;
  return writeFileAtomically(path, text, &error);
}

filesystem::path quickLabelsPath(const filesystem::path& dataDirectory) { return dataDirectory / "quick_labels.conf"; }

bool loadQuickLabels(const filesystem::path& path, vector<string>& presets, uint32_t& revision) {
  if (!fileWithinLimit(path, kMaxQuickLabelsFileBytes)) return false;
  ifstream input(path);
  if (!input) return false;

  vector<string> loadedPresets;
  uint32_t loadedRevision = revision;
  bool hasRevision = false;
  string line;
  while (getline(input, line)) {
    if (line.size() > kMaxQuickLabelsFileBytes) return false;
    const auto equals = line.find('=');
    if (equals == string::npos || equals == 0) return false;
    const auto key = line.substr(0, equals);
    istringstream value(line.substr(equals + 1));
    if (key == "quick_label") {
      string preset;
      if (!parseQuotedValue(value, preset) || !validQuickLabel(preset) ||
          loadedPresets.size() >= kQuickLabelPresetLimit) {
        return false;
      }
      loadedPresets.push_back(move(preset));
    } else if (key == "quick_label_revision") {
      uint64_t parsedRevision = 0;
      if (hasRevision || !parseUnsignedValue(value, parsedRevision) || parsedRevision == 0 ||
          parsedRevision > numeric_limits<uint32_t>::max()) {
        return false;
      }
      loadedRevision = static_cast<uint32_t>(parsedRevision);
      hasRevision = true;
    } else {
      return false;
    }
  }
  if (!input.eof() || !hasRevision || !validQuickLabels(loadedPresets, loadedRevision)) return false;
  presets = move(loadedPresets);
  revision = loadedRevision;
  return true;
}

bool saveQuickLabels(const filesystem::path& path, const vector<string>& presets, uint32_t revision) {
  if (!validQuickLabels(presets, revision)) return false;

  ostringstream output;
  output << "quick_label_revision=" << revision << '\n';
  for (const auto& preset : presets) {
    output << "quick_label=" << quoted(preset) << '\n';
  }
  const auto text = output.str();
  if (text.size() > kMaxQuickLabelsFileBytes) return false;
  string error;
  return writeFileAtomically(path, text, &error);
}

}  // namespace inventatory
