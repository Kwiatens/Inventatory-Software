// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/bom/BomVendorMatch.h"
#include "core/text/AsciiText.h"

#include "BomMatchPrivate.h"
#include "core/inventory/VendorProvider.h"
#include "core/parts/DecimalParse.h"
#include "core/text/Voice.h"
#include "core/vendor/VendorPurchase.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <regex>
#include <sstream>

namespace inventatory {

using namespace std;
using namespace bom_match_detail;

namespace {

constexpr const char* kMicro = "\xC2\xB5";  // µ, as DigiKey writes it

// Numbers in search text and in matches are written the same in every locale. printf and to_string follow the
// locale, so a comma-decimal locale would turn 0.33 into "0,33" and the vendor text would not match.
string formatNumber(double value) {
  ostringstream text;
  text.imbue(locale::classic());
  text << setprecision(6) << value;  // the digits of "%.6g"
  return text.str();
}

string fixedDigits(double value, int digits) {
  ostringstream text;
  text.imbue(locale::classic());
  text << fixed << setprecision(digits) << value;
  return text.str();
}

// A number the pattern has already matched. The classic locale reads "2.50" as 2.5 in every locale.
double decimalOf(const string& text) {
  double value = 0;
  parseClassicDecimal(text, value);
  return value;
}

bool containsInsensitive(const string& text, const string& needle) {
  return !needle.empty() && toLower(text).find(toLower(needle)) != string::npos;
}

// std::regex needs stack for every character, so a long text from a file or a store would crash the app.
// Nothing the patterns here look for is this long: such a text counts as empty.
string patternText(string text) {
  constexpr size_t kMaximumPatternText = 256;
  return text.size() > kMaximumPatternText ? string() : move(text);
}

bool startsWith(const string& text, const string& prefix) { return text.rfind(prefix, 0) == 0; }

bool closeTo(optional<double> a, double b, double tolerance) {
  if (!a.has_value()) return false;
  return fabs(*a - b) <= tolerance * max({fabs(*a), fabs(b), 1e-15});
}

struct IcPackage {
  string family;
  int pins = 0;
};

// The IC package a KiCad footprint names: "SOIC-8_3.9x4.9mm" -> SOIC 8, "D_SOD-123" -> SOD-123.
IcPackage icPackageOf(const string& footprint) {
  string fp = startsWith(footprint, "D_") ? footprint.substr(2) : footprint;
  smatch m;
  static const regex fixed(
      R"(^(TSOT-23-6|SOT-23-[56]|SOT-23|SOT-223|SOT-89|SOD-123F?|SOD-323|SOD-523|SMA|SMB|SMC|TO-263|TO-252|TO-220|TO-92)(?![A-Za-z0-9]))");
  if (regex_search(fp, m, fixed)) {
    string family = m[1];
    if (family == "SOD-123F") family = "SOD-123";
    return {family, 0};
  }
  // Pin and position counts are capped at four digits, so stoi cannot overflow on a malformed name.
  static const regex pinned(
      R"(^(HTSSOP|TSSOP|SSOP|SOIC|SOP|TQFP|LQFP|QFN|VQFN|WQFN|VSSOP|MSOP|VSON|WSON|DFN|SON)-(\d{1,4}))");
  if (regex_search(fp, m, pinned)) return {m[1], stoi(m[2])};
  // IPC names: SOP65P640X120-29N is a 28-pin TSSOP with a thermal pad counted as pin 29.
  static const regex ipc(R"(^SOP65P\d+X\d+-(\d{1,4})N)");
  if (regex_search(fp, m, ipc)) {
    const int pins = stoi(m[1]);
    return {"TSSOP", pins % 2 == 1 ? pins - 1 : pins};
  }
  return {};
}

struct PackageAlias {
  const char* family;
  vector<const char*> words;
};

const vector<PackageAlias>& fixedPackageAliases() {
  static const vector<PackageAlias> aliases = {
      {"SOT-23-5", {"SOT-23-5", "SC-74A", "SOT-753"}},
      {"SOT-23-6", {"SOT-23-6", "SC-74", "SOT-26"}},
      {"TSOT-23-6", {"TSOT-23-6", "SOT-23-6", "TSOT-6", "SOT-563"}},
      {"SOT-223", {"SOT-223", "TO-261"}},
      {"SOT-89", {"SOT-89", "TO-243"}},
      {"SOD-123", {"SOD-123"}},
      {"SOD-323", {"SOD-323", "SC-76", "SC-90"}},
      {"SOD-523", {"SOD-523", "SC-79"}},
      {"SMA", {"DO-214AC", "SMA"}},
      {"SMB", {"DO-214AA", "SMB"}},
      {"SMC", {"DO-214AB", "SMC"}},
      {"TO-263", {"TO-263", "D2PAK", "D\xC2\xB2PAK"}},
      {"TO-252", {"TO-252", "DPAK"}},
      {"TO-220", {"TO-220"}},
      {"TO-92", {"TO-92", "TO-226"}},
  };
  return aliases;
}

vector<string> pinFamilyWords(const string& family) {
  if (family == "HTSSOP") return {"HTSSOP", "TSSOP", "PowerTSSOP"};
  if (family == "TSSOP") return {"TSSOP", "HTSSOP", "PowerTSSOP"};
  if (family == "SOIC") return {"SOIC", "SO"};
  if (family == "SOP") return {"SOP", "SOIC"};
  if (family == "TQFP") return {"TQFP", "QFP"};
  if (family == "LQFP") return {"LQFP", "QFP"};
  if (family == "VSSOP") return {"VSSOP", "MSOP", "TSSOP"};
  if (family == "MSOP") return {"MSOP", "VSSOP"};
  if (family == "VSON" || family == "WSON" || family == "SON") return {"VSON", "WSON", "SON", "DFN"};
  if (family == "QFN" || family == "VQFN" || family == "WQFN") return {"QFN", "VQFN", "WQFN", "VFQFN"};
  return {family};
}

// True or false when the candidate's package can be judged against the footprint, nullopt when it cannot.
optional<bool> icPackageFits(const BomPartSpec& spec, const VendorCandidate& candidate) {
  if (spec.icFamily.empty()) return nullopt;
  const auto text = toUpper(patternText(vendorParameter(candidate, "Package / Case")) + " | " +
                            patternText(vendorParameter(candidate, "Supplier Device Package")));
  if (trim(text) == "|") return nullopt;
  if (spec.icFamily == "SOT-23") {
    // Plain SOT-23 is the three-pin body: SOT-23-5 and -6 are other footprints.
    static const regex threePin(R"(SOT-23(-3)?(?![-0-9])|TO-236|SC-59)");
    static const regex morePins(R"(SOT-23-[4-8])");
    return regex_search(text, threePin) && !regex_search(text, morePins);
  }
  for (const auto& alias : fixedPackageAliases()) {
    if (spec.icFamily != alias.family) continue;
    for (const auto* word : alias.words) {
      if (text.find(toUpper(word)) != string::npos) return true;
    }
    return false;
  }
  if (spec.icPins <= 0) return nullopt;
  for (const auto& word : pinFamilyWords(spec.icFamily)) {
    const auto upper = toUpper(word);
    const regex numberFirst("(^|[^A-Z0-9])" + to_string(spec.icPins) + "-" + upper + "([^A-Z0-9]|$)");
    const regex familyFirst("(^|[^A-Z0-9])" + upper + "-" + to_string(spec.icPins) + "([^0-9]|$)");
    if (regex_search(text, numberFirst) || regex_search(text, familyFirst)) return true;
  }
  return false;
}

string metricOf(const string& chip) {
  static const vector<pair<string, string>> codes = {{"01005", "0402"}, {"0201", "0603"}, {"0402", "1005"},
                                                     {"0603", "1608"},  {"0805", "2012"}, {"1206", "3216"},
                                                     {"1210", "3225"},  {"1812", "4532"}, {"2010", "5025"},
                                                     {"2512", "6332"}};
  for (const auto& [imperial, metric] : codes) {
    if (imperial == chip) return metric;
  }
  return {};
}

const vector<string>& colourWords() {
  static const vector<string> words = {"warm white", "red", "green", "blue",   "yellow", "white",   "amber",
                                       "orange",     "rgb", "pink",  "purple", "uv",     "infrared"};
  return words;
}

optional<double> parseAmps(const string& text) {
  static const regex amps(R"(^\s*(\d+(?:\.\d+)?)\s*(m?)A\b)");
  smatch m;
  if (!regex_search(text, m, amps)) return nullopt;
  return decimalOf(m[1]) * (m[2].length() > 0 ? 1e-3 : 1.0);
}

optional<double> parseValueOfKind(const string& text, ValueKind wanted) {
  ValueKind kind = ValueKind::None;
  const auto value = parseElectricalValue(text, kind);
  if (!value.has_value() || kind != wanted) return nullopt;
  return value;
}

bool parsesAsAnyValue(const string& token) {
  ValueKind kind = ValueKind::None;
  return parseElectricalValue(token, kind).has_value() || parseAmps(token).has_value();
}

bool looksLikeMpn(const string& token) {
  const auto t = trim(token);
  if (t.find(' ') != string::npos) return false;
  static const regex molex(R"(^\d{5,}-\d{3,}$)");
  if (regex_match(t, molex)) return true;
  const auto n = normalizeKey(t);
  if (n.size() < 4) return false;
  if (none_of(n.begin(), n.end(), [](unsigned char ch) { return isalpha(ch) != 0; }) ||
      none_of(n.begin(), n.end(), [](unsigned char ch) { return isdigit(ch) != 0; })) {
    return false;
  }
  static const regex notPart(
      R"(^(\d+(\.\d+)?x\d+(\.\d+)?(x\d+(\.\d+)?)?mm|P\d+(\.\d+)?mm|[12]x\d+|\d+x\d+|D\d+(\.\d+)?mm|L\d+(\.\d+)?mm|H\d+(\.\d+)?mm|W\d+(\.\d+)?mm|Pitch.*|Drill.*|TabPin\d|Pad.*|EP.*|Mask.*|ThermalVias|\d+Metric|(H?T?SSOP|SOIC|SOP|SOT|TSOT|SOD|TQFP|LQFP|V?QFN|DFN|VSON|WSON|VSSOP|MSOP|LGA|BGA|WLCSP|SC|TO|DO|SMD|THT|DIP|SIP)(-.*)?|(SOP|SOIC|QFP|QFN|SON|SOT|BGA)\d+P\d+X\d+.*)$)",
      regex::icase);
  if (regex_match(t, notPart)) return false;
  static const regex genericWord(
      R"(^(Conn|PinHeader|PinSocket|Screw|Terminal|USB|LED|MPB|RST|PWR|SW|TP|TestPoint|MountingHole|Fiducial|Crystal|Fuse)(_|-|$))",
      regex::icase);
  if (regex_search(t, genericWord)) return false;
  return !parsesAsAnyValue(t);
}

vector<string> footprintTokens(const string& footprint) {
  // KiCad library prefixes in front of a vendor part number.
  static const regex prefix(
      R"(^(XDCR|JST_(PH|XH|SH|GH|ZH|EH|PA|VH)|USB_C_Receptacle_[A-Za-z]+|USB_Micro-B|TerminalBlock_[A-Za-z]+|Crystal|Fuse|Inductor|L|D|C|R)_)");
  string f = regex_replace(footprint, prefix, "");
  static const regex pinTail(R"(_(1x|2x)\d+.*$)");
  f = regex_replace(f, pinTail, "");
  static const regex maker(R"((^|_)(Molex|Wurth|TE|Amphenol|Hirose|Samtec)-)");
  f = regex_replace(f, maker, "$1");
  vector<string> out;
  for (const auto& token : splitOnUnderscore(f)) {
    if (looksLikeMpn(token)) out.push_back(token);
  }
  return out;
}

void addUnique(vector<string>& tokens, const string& token) {
  const auto n = normalizeKey(token);
  if (n.empty()) return;
  for (const auto& existing : tokens) {
    if (normalizeKey(existing) == n) return;
  }
  tokens.push_back(trim(token));
}

bool usable(const VendorCandidate& candidate) {
  const auto status = toLower(candidate.status);
  const bool active = status.empty() || status == "active";
  return active && !candidate.discontinued && vendorCandidateCost(candidate, 1).has_value();
}

// The cheapest cost of an order, in micros, or a large number when the candidate has no price.
double costKey(const VendorCandidate& candidate, uint64_t quantity) {
  const auto cost = vendorCandidateCost(candidate, quantity);
  return cost.has_value() ? static_cast<double>(cost->totalMicros) : 1e18;
}

using RankKey = vector<double>;

// Earlier keys win. `extra` sits after stock, so a part out of stock never beats one in stock.
RankKey rankKey(const VendorCandidate& candidate, uint64_t quantity, const RankKey& extra) {
  const auto stock = vendorCandidateStock(candidate);
  RankKey key = {usable(candidate) ? 0.0 : 1.0, stock >= quantity ? 0.0 : 1.0};
  key.insert(key.end(), extra.begin(), extra.end());
  // Ten times the order, and at least 100, counts as plenty. Such a part comes before one that may sell out.
  key.push_back(stock >= max<uint64_t>(quantity * 10, 100) ? 0.0 : 1.0);
  key.push_back(costKey(candidate, quantity));
  key.push_back(-static_cast<double>(stock));
  return key;
}

// Only parts that can be bought now are offered: not discontinued, in stock, and not out of proportion in price.
bool buyableNow(const VendorCandidate& candidate, uint64_t quantity) {
  return !candidate.discontinued && vendorCandidateCost(candidate, quantity).has_value();
}

optional<double> toleranceOf(const VendorCandidate& candidate) {
  static const regex percent(R"((\d+(?:\.\d+)?)%)");
  const auto text = patternText(vendorParameter(candidate, "Tolerance"));
  smatch m;
  if (!regex_search(text, m, percent)) return nullopt;
  return decimalOf(m[1]);
}

bool dielectricMatches(const string& text, const string& wanted) {
  const auto t = toUpper(text);
  const auto w = toUpper(wanted);
  if (w == "C0G" || w == "NP0" || w == "COG" || w == "NPO")
    return t.find("C0G") != string::npos || t.find("NP0") != string::npos;
  return t.find(w) != string::npos;
}

RankKey passivePreference(const BomPartSpec& spec, const VendorCandidate& candidate) {
  if (spec.kind == BomPartKind::Resistor) {
    const auto tolerance = toleranceOf(candidate).value_or(99);
    return {tolerance <= 1 ? 0.0 : tolerance <= 5 ? 1.0 : 2.0};
  }
  if (spec.kind == BomPartKind::Capacitor) {
    static const regex stable(R"(X7R|X5R|C0G|NP0|X7S|X6S|X8R)");
    const auto coefficient = patternText(vendorParameter(candidate, "Temperature Coefficient"));
    const double dielectric = regex_search(coefficient, stable) ? 0 : 1;
    const auto rated = parseVendorQuantity(vendorParameter(candidate, "Voltage - Rated"), "V").value_or(0);
    return {dielectric + (rated >= spec.voltage.value_or(16) ? 0 : 1)};
  }
  if (spec.kind == BomPartKind::Electrolytic) {
    const auto rated = parseVendorQuantity(vendorParameter(candidate, "Voltage - Rated"), "V").value_or(0);
    return {rated >= spec.voltage.value_or(16) ? 0.0 : 1.0};
  }
  return {};
}

bool chipFits(const BomPartSpec& spec, const VendorCandidate& candidate) {
  if (spec.axial) return vendorParameter(candidate, "Package / Case").find("Axial") != string::npos;
  if (spec.chipCode.empty()) return true;
  return packageMatches(spec.chipCode, vendorParameter(candidate, "Package / Case"));
}

// The line's value, package and ratings against the candidate's parameters, for value-and-package kinds.
bool valueFits(const BomPartSpec& spec, double target, const VendorCandidate& candidate) {
  switch (spec.kind) {
    case BomPartKind::Resistor:
      return closeTo(parseVendorQuantity(vendorParameter(candidate, "Resistance"), "Ohm"), target, 1e-6) &&
             chipFits(spec, candidate);
    case BomPartKind::Capacitor: {
      if (!closeTo(parseVendorQuantity(vendorParameter(candidate, "Capacitance"), "F"), target, 1e-6)) return false;
      if (!chipFits(spec, candidate)) return false;
      if (!spec.dielectric.empty() &&
          !dielectricMatches(vendorParameter(candidate, "Temperature Coefficient"), spec.dielectric)) {
        return false;
      }
      if (spec.voltage.has_value() &&
          parseVendorQuantity(vendorParameter(candidate, "Voltage - Rated"), "V").value_or(0) < *spec.voltage) {
        return false;
      }
      return true;
    }
    case BomPartKind::Inductor:
      return closeTo(parseVendorQuantity(vendorParameter(candidate, "Inductance"), "H"), target, 1e-6) &&
             chipFits(spec, candidate);
    case BomPartKind::Electrolytic: {
      if (!closeTo(parseVendorQuantity(vendorParameter(candidate, "Capacitance"), "F"), target, 1e-6)) return false;
      const auto size = vendorParameter(candidate, "Size / Dimension");
      const auto package = vendorParameter(candidate, "Package / Case");
      if (!startsWith(package, "Radial") || package.find("SMD") != string::npos) return false;
      if (spec.diameterMm.has_value()) {
        const auto diameter = "(" + fixedDigits(*spec.diameterMm, 2) + "mm)";
        if (size.find("Dia") == string::npos || size.find(diameter) == string::npos) return false;
      }
      if (spec.voltage.has_value() &&
          parseVendorQuantity(vendorParameter(candidate, "Voltage - Rated"), "V").value_or(0) < *spec.voltage) {
        return false;
      }
      return true;
    }
    case BomPartKind::Crystal: {
      if (!closeTo(parseVendorQuantity(vendorParameter(candidate, "Frequency"), "Hz"), target, 1e-4)) return false;
      if (!containsInsensitive(candidate.category, "crystal") &&
          !startsWith(toUpper(candidate.description), "CRYSTAL")) {
        return false;
      }
      const auto size = vendorParameter(candidate, "Size / Dimension");
      if (!spec.crystalSize.empty() && size.find(spec.crystalSize) == string::npos) return false;
      if (spec.diameterMm.has_value()) {
        const auto diameter = "(" + fixedDigits(*spec.diameterMm, 2) + "mm x ";
        if (size.find(diameter) == string::npos) return false;
      }
      if (spec.hc49) {
        auto package = toUpper(vendorParameter(candidate, "Package / Case") +
                               vendorParameter(candidate, "Supplier Device Package"));
        package.erase(remove(package.begin(), package.end(), '-'), package.end());
        if (package.find("HC49") == string::npos) return false;
      }
      return true;
    }
    case BomPartKind::Fuse:
      return closeTo(parseVendorQuantity(vendorParameter(candidate, "Current Rating (Amps)"), "A"), target, 1e-3) &&
             chipFits(spec, candidate);
    case BomPartKind::Led:
      return containsInsensitive(vendorParameter(candidate, "Color"), spec.colour) && chipFits(spec, candidate) &&
             (containsInsensitive(candidate.category, "LED") || containsInsensitive(candidate.description, "LED"));
    case BomPartKind::PartNumber:
    case BomPartKind::Generic: break;
  }
  return false;
}

// True when a vendor's part number is the one searched for, give or take what vendors add to it.
bool partNumberFits(const string& token, const string& mpn) {
  const auto a = normalizeKey(token);
  const auto b = normalizeKey(mpn);
  if (a.empty() || b.empty()) return false;
  if (a == b) return true;
  // Letters alone are a series code, such as SKRK: any variant fits the footprint.
  const bool lettersOnly = all_of(a.begin(), a.end(), [](unsigned char ch) { return isalpha(ch) != 0; });
  if (lettersOnly) return startsWith(b, a);
  // An ordering suffix: "AP63203WU" is sold as "AP63203WU-7".
  if (startsWith(b, a) && b.size() - a.size() <= 8) return true;
  // The BOM carries a few more letters than the vendor's number.
  if (startsWith(a, b) && a.size() - b.size() <= 3 && b.size() >= 5) return true;
  // Microchip puts its tape-and-reel T inside the number: MCP1700-3302E -> MCP1700T-3302E/TT.
  for (size_t at = 4; at < b.size(); ++at) {
    if (b[at] != 't') continue;
    const auto without = b.substr(0, at) + b.substr(at + 1);
    if (startsWith(without, a) && b.size() - a.size() <= 9) return true;
  }
  return false;
}

string resistorEia(double ohm) {
  if (ohm == 0) return "0R";
  if (ohm < 1) {
    return "R" + fixedDigits(ohm, 3).substr(2);  // 0.28 -> R280, as current-sense parts are sold
  }
  if (ohm >= 1e6) return formatNumber(ohm / 1e6) + "M";
  if (ohm >= 1e3) return formatNumber(ohm / 1e3) + "K";
  return formatNumber(ohm) + "R";
}

string resistorWords(double ohm) {
  if (ohm >= 1e6) return formatNumber(ohm / 1e6) + "M";
  if (ohm >= 1e3) return formatNumber(ohm / 1e3) + "K";
  return formatNumber(ohm);
}

string frequencyWords(double hertz) {
  return hertz >= 1e6 ? formatNumber(hertz / 1e6) + "MHz" : formatNumber(hertz / 1e3) + "kHz";
}

// DigiKey answers best in its own notation: compact EIA for resistors, its parameter text for
// ceramic capacitors, its description style for electrolytics.
vector<string> valueQueries(const BomPartSpec& spec, double value) {
  const auto chip = spec.chipCode;
  switch (spec.kind) {
    case BomPartKind::Resistor:
      return {trim(resistorEia(value) + " " + chip), trim("RES " + resistorWords(value) + " OHM " + chip)};
    case BomPartKind::Capacitor: {
      // DigiKey writes 10 nF as 10000 pF; "0.01 µF" also pulls 0.012 and 0.015 µF.
      const auto text = value >= 1.1e-8 ? formatNumber(value * 1e6) + " " + kMicro + "F"
                                        : formatNumber(value * 1e12) + " pF";
      const auto metric = metricOf(chip);
      return {trim(text + " " + chip + (metric.empty() ? "" : " (" + metric + " Metric)")),
              trim("CAP CER " + formatNumber(value * 1e6) + "UF " + chip)};
    }
    case BomPartKind::Inductor: {
      const auto micro = value >= 1e-6;
      const auto amount = formatNumber(micro ? value * 1e6 : value * 1e9);
      return {trim(amount + (micro ? string(" ") + kMicro + "H " : " nH ") + chip),
              trim("IND " + amount + (micro ? "UH " : "NH ") + chip)};
    }
    case BomPartKind::Electrolytic: {
      const auto uf = formatNumber(value * 1e6);
      vector<string> queries;
      if (spec.diameterMm.has_value()) {
        // The usual can height for the diameter; the search needs both to find through-hole cans.
        const double d = *spec.diameterMm;
        const double height = d <= 4 ? 7 : d <= 6.3 ? 11 : d <= 8 ? 11.5 : d <= 10 ? 12.5 : 0;
        if (height > 0)
          queries.push_back("CAP ALUM " + uf + "UF 20% RADIAL " + formatNumber(d) + "X" + formatNumber(height));
      }
      queries.push_back("CAP ALUM " + uf + "UF 20% RADIAL");
      return queries;
    }
    case BomPartKind::Crystal: {
      const auto words = frequencyWords(value);
      if (!spec.crystalCode.empty()) return {"crystal " + words + " " + spec.crystalCode};
      if (spec.diameterMm.has_value()) {
        return {"CRYSTAL " + fixedDigits(value / 1e3, 4) + "KHZ TH"};
      }
      return {"crystal " + words + (spec.hc49 ? " HC-49" : "")};
    }
    case BomPartKind::Fuse:
      return {trim("fuse " + (value < 1 ? formatNumber(value * 1000) + "mA" : formatNumber(value) + "A") + " " + chip)};
    case BomPartKind::Led: return {trim("LED " + spec.colour + " " + chip)};
    case BomPartKind::PartNumber:
    case BomPartKind::Generic: break;
  }
  return {};
}

}  // namespace

string vendorParameter(const VendorCandidate& candidate, const string& label) {
  for (const auto& parameter : candidate.parameters) {
    if (parameter.name == label) return parameter.value;
  }
  return {};
}

optional<double> parseVendorQuantity(const string& text, const string& unit) {
  size_t at = 0;
  while (at < text.size() && isspace(static_cast<unsigned char>(text[at])) != 0) ++at;
  const size_t start = at;
  while (at < text.size() && (isdigit(static_cast<unsigned char>(text[at])) != 0 || text[at] == '.' || text[at] == ','))
    ++at;
  if (at == start) return nullopt;
  auto number = text.substr(start, at - start);
  number.erase(remove(number.begin(), number.end(), ','), number.end());
  if (number.empty() || number == ".") return nullopt;
  while (at < text.size() && text[at] == ' ') ++at;
  double multiplier = 1;
  static const vector<pair<string, double>> prefixes = {{"\xC2\xB5", 1e-6}, {"\xCE\xBC", 1e-6}, {"p", 1e-12},
                                                        {"n", 1e-9},        {"u", 1e-6},        {"m", 1e-3},
                                                        {"k", 1e3},         {"K", 1e3},         {"M", 1e6},
                                                        {"G", 1e9}};
  const auto rest = text.substr(at);
  if (!startsWith(rest, unit)) {
    bool matched = false;
    for (const auto& [prefix, factor] : prefixes) {
      if (startsWith(rest, prefix) && startsWith(rest.substr(prefix.size()), unit)) {
        multiplier = factor;
        matched = true;
        break;
      }
    }
    if (!matched) return nullopt;
  }
  double value = 0;
  if (!parseClassicDecimal(number, value)) return nullopt;
  return value * multiplier;
}

uint64_t vendorCandidateStock(const VendorCandidate& candidate) {
  uint64_t stock = candidate.stock.value_or(0);
  for (const auto& offer : candidate.offers) stock = max(stock, offer.stock.value_or(0));
  return stock;
}

optional<OfferCost> vendorCandidateCost(const VendorCandidate& candidate, uint64_t quantity) {
  optional<OfferCost> best;
  for (const auto& offer : candidate.offers) {
    const auto cost = orderableOffer(offer, max<uint64_t>(quantity, 1));
    if (cost.has_value() && (!best.has_value() || cost->totalMicros < best->totalMicros)) best = cost;
  }
  return best;
}

bool candidateEndOfLife(const VendorCandidate& candidate) { return lifecycleIsObsolete(candidate.status); }

BomPartSpec bomPartSpec(const BomLine& line) {
  BomPartSpec spec;
  const auto fp = patternText(footprintName(line.footprint));
  const auto designation = patternText(trim(line.designation));
  const auto package = packageFromFootprint(fp);
  for (const auto* code : kChipCodes) {
    if (package == code) spec.chipCode = code;
  }
  const auto ic = icPackageOf(fp);
  spec.icFamily = ic.family;
  spec.icPins = ic.pins;

  // "100nF/50V X7R", "10k 1%": the value comes first, ratings after it.
  vector<string> words;
  {
    string word;
    for (const char ch : designation) {
      if (ch == ' ' || ch == '/' || ch == ',' || ch == ';') {
        if (!word.empty()) words.push_back(word);
        word.clear();
      } else {
        word.push_back(ch);
      }
    }
    if (!word.empty()) words.push_back(word);
  }
  const auto first = words.empty() ? designation : words.front();
  static const regex volts(R"(^(\d+(?:\.\d+)?)V$)", regex::icase);
  static const regex dielectric(R"(^(X[5-8][RSTP]|C0G|NP0|COG|NPO|Y5V|Z5U)$)", regex::icase);
  for (size_t index = 1; index < words.size(); ++index) {
    smatch m;
    if (regex_match(words[index], m, volts)) spec.voltage = decimalOf(m[1]);
    if (regex_match(words[index], dielectric)) spec.dielectric = toUpper(words[index]);
  }

  smatch m;
  static const regex diameter(R"(_D(\d+(?:\.\d+)?)mm)");
  if (regex_search(fp, m, diameter)) spec.diameterMm = decimalOf(m[1]);
  static const regex positions(R"((?:^|_)[12]x(\d{1,4})(?:_|$))");
  if (regex_search(fp, m, positions)) spec.positions = stoi(m[1]);
  static const regex pitch(R"(_P(\d+(?:\.\d+)?)mm)");
  if (regex_search(fp, m, pitch)) spec.pitchMm = decimalOf(m[1]);

  // Part numbers: an MPN column first, then the designation, then tokens of the footprint.
  if (!trim(line.manufacturerPartNumber).empty()) addUnique(spec.partNumbers, line.manufacturerPartNumber);
  if (toLower(line.supplier) == "digikey" && !trim(line.supplierPartNumber).empty()) {
    addUnique(spec.partNumbers, line.supplierPartNumber);
  }
  if (looksLikeMpn(designation)) addUnique(spec.partNumbers, designation);
  for (const auto& token : footprintTokens(fp)) addUnique(spec.partNumbers, token);
  static const regex series(R"(_(Alps|ALPS|Omron|CK|Panasonic|Wurth|TE|Molex|E-Switch)_([A-Z]{4,})$)");
  if (regex_search(fp, m, series)) spec.seriesCode = m[2];

  const bool hasPart = !spec.partNumbers.empty() || !spec.seriesCode.empty();
  const bool axial = fp.find("Axial") != string::npos;
  spec.axial = axial && spec.chipCode.empty();
  if (!trim(line.manufacturerPartNumber).empty()) {
    spec.kind = BomPartKind::PartNumber;
  } else if (startsWith(fp, "CP_")) {
    spec.kind = BomPartKind::Electrolytic;
    spec.value = parseValueOfKind(first, ValueKind::Capacitance);
  } else if (startsWith(fp, "R_") && (!spec.chipCode.empty() || axial) &&
             (spec.value = parseValueOfKind(first, ValueKind::Resistance))) {
    spec.kind = BomPartKind::Resistor;
  } else if (startsWith(fp, "C_") && !spec.chipCode.empty() &&
             (spec.value = parseValueOfKind(first, ValueKind::Capacitance))) {
    spec.kind = BomPartKind::Capacitor;
  } else if (startsWith(fp, "L_") && !spec.chipCode.empty() &&
             (spec.value = parseValueOfKind(first, ValueKind::Inductance))) {
    spec.kind = BomPartKind::Inductor;
  } else if (startsWith(fp, "Crystal") && (spec.value = parseValueOfKind(first, ValueKind::Frequency))) {
    spec.kind = BomPartKind::Crystal;
    static const regex smd(R"((\d{4})-\dPin_(\d+(?:\.\d+)?)x(\d+(?:\.\d+)?)mm)");
    if (regex_search(fp, m, smd)) {
      spec.crystalCode = m[1];
      spec.crystalSize = fixedDigits(decimalOf(m[2]), 2) + "mm x " + fixedDigits(decimalOf(m[3]), 2) + "mm";
    }
    spec.hc49 = fp.find("HC49") != string::npos;
    spec.partNumbers.clear();
  } else if (startsWith(fp, "Fuse") && (spec.value = parseAmps(first))) {
    spec.kind = BomPartKind::Fuse;
    spec.partNumbers.clear();
  } else if (startsWith(fp, "LED_") && !looksLikeMpn(designation)) {
    spec.kind = BomPartKind::Led;
    const auto lowered = toLower(designation);
    for (const auto& colour : colourWords()) {
      if (lowered.find(colour) != string::npos) {
        spec.colour = colour;
        break;
      }
    }
    spec.partNumbers.clear();
  } else if (hasPart) {
    spec.kind = BomPartKind::PartNumber;
  } else {
    spec.kind = BomPartKind::Generic;
  }
  if (spec.kind == BomPartKind::Resistor || spec.kind == BomPartKind::Capacitor) spec.partNumbers.clear();
  return spec;
}

string bomPickerQuery(const BomLine& line) {
  const auto spec = bomPartSpec(line);
  const auto fp = footprintName(line.footprint);
  if (!spec.partNumbers.empty()) return spec.partNumbers.front();
  if (!spec.seriesCode.empty()) return spec.seriesCode;
  if (spec.value.has_value()) {
    const auto queries = valueQueries(spec, *spec.value);
    if (!queries.empty()) return queries.front();
  }
  if (spec.kind == BomPartKind::Led)
    return spec.colour.empty() ? trim("LED " + spec.chipCode) : trim("LED " + spec.colour + " " + spec.chipCode);
  const auto pitch = spec.pitchMm > 0 ? formatNumber(spec.pitchMm) + "MM" : string("2.54MM");
  if (startsWith(fp, "PinHeader") && spec.positions > 0)
    return "CONN HEADER VERT " + to_string(spec.positions) + "POS " + pitch;
  if (startsWith(fp, "PinSocket") && spec.positions > 0)
    return "CONN RCPT " + to_string(spec.positions) + "POS " + pitch;
  if (startsWith(fp, "TerminalBlock") && spec.positions > 0)
    return "TERM BLK " + to_string(spec.positions) + "POS " + pitch;
  if (startsWith(toLower(fp), "sw_push_6mm")) return "SWITCH TACTILE SPST-NO 6MM";
  return trim(trim(line.designation) + " " + (spec.chipCode.empty() ? string() : spec.chipCode));
}

bool bomPickerFits(const BomLine& line, const VendorCandidate& candidate) {
  const auto spec = bomPartSpec(line);
  if (spec.value.has_value() && valueFits(spec, *spec.value, candidate)) return true;
  for (const auto& token : spec.partNumbers) {
    if (partNumberFits(token, candidate.manufacturerPartNumber) &&
        icPackageFits(spec, candidate) != optional<bool>(false)) {
      return true;
    }
  }
  return spec.kind == BomPartKind::Led && !spec.chipCode.empty() && chipFits(spec, candidate);
}

namespace {

vector<string> wordsOf(const string& text) {
  // A non-breaking space, which copied text can carry, separates words like a space does.
  string spaced = text;
  for (auto at = spaced.find("\xC2\xA0"); at != string::npos; at = spaced.find("\xC2\xA0", at + 1)) {
    spaced.replace(at, 2, " ");
  }
  vector<string> words;
  size_t start = 0;
  while (start < spaced.size()) {
    const auto space = spaced.find(' ', start);
    const auto end = space == string::npos ? spaced.size() : space;
    if (end > start) words.push_back(spaced.substr(start, end - start));
    start = end + 1;
  }
  return words;
}

// A value typed in the picker, found among its words: "0,33 uF 0603 (1608 Metric)" reads as 0.33 uF, and the
// other words are kept. A value is one word ("0.33uF") or two ("0,33 uF"). Words in brackets never start one.
struct TypedValue {
  double value = 0;
  vector<string> otherWords;
};

optional<TypedValue> readTypedValue(const BomLine& line, const string& typed) {
  optional<ValueKind> wanted;
  switch (bomPartSpec(line).kind) {
    case BomPartKind::Resistor: wanted = ValueKind::Resistance; break;
    case BomPartKind::Capacitor:
    case BomPartKind::Electrolytic: wanted = ValueKind::Capacitance; break;
    case BomPartKind::Inductor: wanted = ValueKind::Inductance; break;
    case BomPartKind::Crystal: wanted = ValueKind::Frequency; break;
    case BomPartKind::Fuse:
    case BomPartKind::Led:
    case BomPartKind::PartNumber:
    case BomPartKind::Generic: break;
  }
  if (!wanted) return nullopt;
  const auto words = wordsOf(typed);
  for (size_t first = 0; first < words.size(); ++first) {
    string joined;
    for (size_t last = first; last < min(words.size(), first + 2); ++last) {
      if (words[last].find_first_of("()") != string::npos) break;
      joined += words[last];
      if (const auto value = parseValueOfKind(joined, *wanted)) {
        TypedValue found{*value, {}};
        for (size_t index = 0; index < words.size(); ++index) {
          if (index < first || index > last) found.otherWords.push_back(words[index]);
        }
        return found;
      }
    }
  }
  return nullopt;
}

}  // namespace

optional<double> bomPickerTypedValue(const BomLine& line, const string& typed) {
  const auto found = readTypedValue(line, typed);
  return found.has_value() ? optional<double>(found->value) : nullopt;
}

string bomPickerReading(const BomLine& line, const string& typed) {
  const auto value = bomPickerTypedValue(line, typed);
  if (!value.has_value()) return {};
  switch (bomPartSpec(line).kind) {
    case BomPartKind::Resistor:
      if (*value >= 1e6) return formatNumber(*value / 1e6) + " Mohm";
      if (*value >= 1e3) return formatNumber(*value / 1e3) + " kohm";
      return formatNumber(*value) + " ohm";
    case BomPartKind::Capacitor:
    case BomPartKind::Electrolytic:
      if (*value >= 1e-6) return formatNumber(*value * 1e6) + "uF";
      if (*value >= 1e-9) return formatNumber(*value * 1e9) + "nF";
      return formatNumber(*value * 1e12) + "pF";
    case BomPartKind::Inductor:
      return *value >= 1e-6 ? formatNumber(*value * 1e6) + "uH" : formatNumber(*value * 1e9) + "nH";
    case BomPartKind::Crystal: return frequencyWords(*value);
    case BomPartKind::Fuse:
    case BomPartKind::Led:
    case BomPartKind::PartNumber:
    case BomPartKind::Generic: break;
  }
  return {};
}

vector<string> bomPickerQueries(const BomLine& line, const string& typed) {
  const auto words = trim(typed);
  const auto spec = bomPartSpec(line);
  if (const auto found = readTypedValue(line, words); found.has_value()) {
    auto typedSpec = spec;
    typedSpec.value = found->value;
    const auto plain = valueQueries(typedSpec, found->value);
    if (!plain.empty()) {
      // Words the user added ("X7R", "16V") narrow each query. The plain value queries follow, so a narrow search
      // that finds nothing still has the usual fallback.
      vector<string> queries;
      const auto addQuery = [&queries](const string& query) {
        if (find(queries.begin(), queries.end(), query) == queries.end()) queries.push_back(query);
      };
      for (const auto& query : plain) {
        auto narrowed = query;
        for (const auto& word : found->otherWords) {
          if (!containsInsensitive(narrowed, word)) narrowed += " " + word;
        }
        addQuery(narrowed);
      }
      for (const auto& query : plain) addQuery(query);
      return queries;
    }
  }
  if (!words.empty()) return {words};
  if (spec.partNumbers.empty() && spec.seriesCode.empty() && spec.value.has_value()) {
    auto queries = valueQueries(spec, *spec.value);
    if (!queries.empty()) return queries;
  }
  return {bomPickerQuery(line)};
}

namespace {

// True when the product states a value of the line's kind and it is not the line's: a 100nF capacitor
// for a 10uF line. A product that states no value is not ruled out here.
bool namesOtherValue(const BomPartSpec& spec, const VendorCandidate& candidate) {
  if (!spec.value.has_value()) return false;
  optional<double> value;
  switch (spec.kind) {
    case BomPartKind::Resistor: value = parseVendorQuantity(vendorParameter(candidate, "Resistance"), "Ohm"); break;
    case BomPartKind::Capacitor:
    case BomPartKind::Electrolytic: value = parseVendorQuantity(vendorParameter(candidate, "Capacitance"), "F"); break;
    case BomPartKind::Inductor: value = parseVendorQuantity(vendorParameter(candidate, "Inductance"), "H"); break;
    case BomPartKind::Crystal:
    case BomPartKind::Fuse:
    case BomPartKind::Led:
    case BomPartKind::PartNumber:
    case BomPartKind::Generic: return false;
  }
  return value.has_value() && !closeTo(value, *spec.value, 1e-6);
}

}  // namespace

BomPickerRanking rankBomPickerCandidates(const BomLine& line, uint64_t quantity,
                                         const vector<VendorCandidate>& candidates, size_t limit) {
  const auto spec = bomPartSpec(line);
  quantity = max<uint64_t>(quantity, 1);
  BomPickerRanking out;
  // Parts of another value are only noise beside parts that fit. Without any that fit they stay, as the
  // search may have asked for another value on purpose.
  const bool someFit = any_of(candidates.begin(), candidates.end(), [&](const VendorCandidate& candidate) {
    return buyableNow(candidate, quantity) && bomPickerFits(line, candidate);
  });
  vector<pair<RankKey, BomPickerEntry>> ranked;
  for (const auto& candidate : candidates) {
    if (!buyableNow(candidate, quantity)) {
      ++out.leftOut;
      continue;
    }
    const bool fits = bomPickerFits(line, candidate);
    if (!fits && someFit && namesOtherValue(spec, candidate)) {
      ++out.otherValue;
      continue;
    }
    auto key = rankKey(candidate, quantity, passivePreference(spec, candidate));
    key.insert(key.begin(), fits ? 0.0 : 1.0);
    ranked.push_back({key, {candidate, fits}});
  }
  stable_sort(ranked.begin(), ranked.end(), [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
  for (auto& entry : ranked) {
    if (out.entries.size() == limit) break;
    out.entries.push_back(move(entry.second));
  }
  return out;
}

bool bomPickerSearchable(const string& store) {
  return store == kVendorProviderDigiKey || store == kVendorProviderTme || store == kVendorProviderMouser;
}

string bomPickerStoreNote(const string& store) {
  if (store != kVendorProviderMouser) return {};
  return "Mouser gives less detail about each part than DigiKey and TME, so matching may be less accurate. Check the part before you use it.";
}

string bomPickerSummary(const string& store, size_t listed, size_t leftOut, size_t otherValue) {
  if (listed == 0 && leftOut == 0) return store + " has nothing for these words. Press / to change them.";
  if (listed == 0) {
    return store + " found " + voiceCount(static_cast<int>(leftOut), "part", "parts") +
           ", but none is in stock at a normal price. Press / to try other words.";
  }
  string text = store + " has " + voiceCount(static_cast<int>(listed), "part", "parts") +
                " in stock at a normal price.";
  if (leftOut > 0) text += " " + to_string(leftOut) + " left out: out of stock or not at a normal price.";
  if (otherValue > 0)
    text += " " + voiceCount(static_cast<int>(otherValue), "part", "parts") + " of another value left out.";
  return text;
}

}  // namespace inventatory
