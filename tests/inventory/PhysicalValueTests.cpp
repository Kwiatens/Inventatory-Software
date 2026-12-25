// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Values with units, in every language.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/FileFixtures.h"
#include "support/LabelFixtures.h"
#include "support/TestRegistry.h"

#include "core/bom/BomMatch.h"
#include "core/inventory/Inventory.h"
#include "core/text/AsciiText.h"
#include "label_printer/core/LabelPrinter.h"
#include "label_printer/core/LabelPrinterPrivate.h"
#include "platform/digikey/DigiKeyApiPrivate.h"
#include "platform/mouser/MouserDescription.h"
#include "platform/system/ProcessLocale.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// Physical value parsing and matching tests
void testPhysicalValueParsing() {
  auto cap1 = parsePhysicalValue("100nF");
  assert(cap1.has_value());
  assert(cap1->type == PhysicalValueType::Capacitance);
  assert(std::abs(cap1->value - 1e-7) < 1e-15);

  auto cap2 = parsePhysicalValue("0.1uF");
  assert(cap2.has_value());
  assert(cap2->type == PhysicalValueType::Capacitance);
  assert(std::abs(cap2->value - 1e-7) < 1e-15);

  const auto unicodeMicroFarad = string("0.1 ") + "\xC2\xB5" + "F";
  auto capUnicode = parsePhysicalValue(unicodeMicroFarad);
  assert(capUnicode.has_value());
  assert(capUnicode->type == PhysicalValueType::Capacitance);
  assert(std::abs(capUnicode->value - 1e-7) < 1e-15);

  auto cap3 = parsePhysicalValue("1uF");
  assert(cap3.has_value());
  assert(cap3->type == PhysicalValueType::Capacitance);
  assert(std::abs(cap3->value - 1e-6) < 1e-15);

  auto cap4 = parsePhysicalValue("10uF");
  assert(cap4.has_value());
  assert(cap4->type == PhysicalValueType::Capacitance);
  assert(std::abs(cap4->value - 1e-5) < 1e-15);

  auto cap5 = parsePhysicalValue("100pF");
  assert(cap5.has_value());
  assert(cap5->type == PhysicalValueType::Capacitance);
  assert(std::abs(cap5->value - 1e-10) < 1e-15);

  auto res1 = parsePhysicalValue("10k Ohm");
  assert(res1.has_value());
  assert(res1->type == PhysicalValueType::Resistance);
  assert(std::abs(res1->value - 10000.0) < 0.01);

  auto res2 = parsePhysicalValue("4R7");
  assert(res2.has_value());
  assert(res2->type == PhysicalValueType::Resistance);
  assert(std::abs(res2->value - 4.7) < 0.01);

  auto res3 = parsePhysicalValue("100 Ohm");
  assert(res3.has_value());
  assert(res3->type == PhysicalValueType::Resistance);
  assert(std::abs(res3->value - 100.0) < 0.01);

  auto res4 = parsePhysicalValue("1M");
  assert(res4.has_value());
  assert(res4->type == PhysicalValueType::Resistance);
  assert(std::abs(res4->value - 1000000.0) < 1.0);

  auto ind1 = parsePhysicalValue("4.7uH");
  assert(ind1.has_value());
  assert(ind1->type == PhysicalValueType::Inductance);
  assert(std::abs(ind1->value - 4.7e-6) < 1e-10);

  auto ind2 = parsePhysicalValue("10mH");
  assert(ind2.has_value());
  assert(ind2->type == PhysicalValueType::Inductance);
  assert(std::abs(ind2->value - 0.01) < 0.0001);

  auto freq1 = parsePhysicalValue("1MHz");
  assert(freq1.has_value());
  assert(freq1->type == PhysicalValueType::Frequency);
  assert(std::abs(freq1->value - 1e6) < 1.0);

  auto freq2 = parsePhysicalValue("100kHz");
  assert(freq2.has_value());
  assert(freq2->type == PhysicalValueType::Frequency);
  assert(std::abs(freq2->value - 100000.0) < 0.1);

  // Case insensitive
  auto capUpper = parsePhysicalValue("100NF");
  assert(capUpper.has_value());
  assert(capUpper->type == PhysicalValueType::Capacitance);

  // RKM resistor notation keeps working.
  assert(parsePhysicalValue("4R7")->type == PhysicalValueType::Resistance);
  assert(std::abs(parsePhysicalValue("4R7")->value - 4.7) < 1e-12);
  assert(std::abs(parsePhysicalValue("R280")->value - 0.28) < 1e-12);
  assert(std::abs(parsePhysicalValue("280R")->value - 280.0) < 1e-9);
  assert(parsePhysicalValue("4K7")->type == PhysicalValueType::Resistance);
  assert(std::abs(parsePhysicalValue("4K7")->value - 4700.0) < 1e-9);
  assert(std::abs(parsePhysicalValue("4k7")->value - 4700.0) < 1e-9);
  assert(parsePhysicalValue("2M2")->type == PhysicalValueType::Resistance);
  assert(std::abs(parsePhysicalValue("2M2")->value - 2.2e6) < 1e-3);
  assert(std::abs(parsePhysicalValue("1G5")->value - 1.5e9) < 1.0);

  // Ambiguous p/n/u/m markers in RKM position are not resistances (4u7 is uF or uH), and a marker
  // without a leading digit is not a value (M3 is a screw size). Such queries fall back to text.
  for (const char* text : {"4u7", "4U7", "4n7", "4p7", "4m7", "M3", "U1", "K4", "G1", "k7", "n5"}) {
    assert(!parsePhysicalValue(text).has_value());
  }

  assert(!parsePhysicalValue("").has_value());
  assert(!parsePhysicalValue("abc").has_value());
  assert(!parsePhysicalValue("123").has_value());

  // A number that overflows has no value; it must not read as an exact 0.
  assert(!parsePhysicalValue("1e999 k").has_value());
  assert(!parsePhysicalValue("1e999k").has_value());
  assert(!parsePhysicalValue("1e999 Ohm").has_value());
  assert(!parsePhysicalValue("1e308 G").has_value());
  assert(!parsePhysicalValue("99999999999999999999999999999999999999999999999999999999999999999999999999999999999999"
                             "99999999999999999999999999999999999999999999999999999999999999999999999999999999999999"
                             "99999999999999999999999999999999999999999999999999999999999999999999999999999999999999"
                             "99999999999999999999999999999999999999999999999999999999999999999999999999999999999999"
                             "9999999999999999999999999999999999999999999999999999999999999999999999R9")
               .has_value());

  // Both omega code points are accepted, with trailing tolerance text.
  const auto greekOmega = string("\xCE\xA9");
  const auto ohmSign = string("\xE2\x84\xA6");
  for (const auto& text : {"10" + greekOmega, "10" + ohmSign, "10 " + ohmSign, "10 " + greekOmega + " 1%",
                           "10 " + ohmSign + " 1%"}) {
    const auto parsed = parsePhysicalValue(text);
    assert(parsed.has_value());
    assert(parsed->type == PhysicalValueType::Resistance);
    assert(std::abs(parsed->value - 10.0) < 1e-9);
  }
  assert(std::abs(parsePhysicalValue("4.7 k" + ohmSign)->value - 4700.0) < 1e-9);
  assert(std::abs(parsePhysicalValue("2.2 M" + greekOmega)->value - 2.2e6) < 1e-3);

  // The unit must be a whole word, so unrelated words are not values.
  for (const char* text : {"10 hours", "5 ft", "2 rad", "10 hrs", "3 henna", "1 farmers", "4 ohmage"}) {
    assert(!parsePhysicalValue(text).has_value());
  }
  assert(parsePhysicalValue("10 hz")->type == PhysicalValueType::Frequency);
  assert(parsePhysicalValue("10 Ohms")->type == PhysicalValueType::Resistance);
  assert(parsePhysicalValue("10 kOhms 1%")->type == PhysicalValueType::Resistance);
  assert(parsePhysicalValue("2.2 Farads")->type == PhysicalValueType::Capacitance);
  assert(parsePhysicalValue("4.7 uH 20%")->type == PhysicalValueType::Inductance);
  assert(parsePhysicalValue("100 nF")->type == PhysicalValueType::Capacitance);
}

void testPhysicalValueMatching() {
  const auto exactCap = comparePhysicalValues("100nF", "0.1uF");
  assert(exactCap.has_value());
  assert(exactCap->band == PhysicalValueMatchBand::Exact);
  const auto unicodeCap = comparePhysicalValues("100nF", string("0.1 ") + "\xC2\xB5" + "F");
  assert(unicodeCap.has_value());
  assert(unicodeCap->band == PhysicalValueMatchBand::Exact);

  assert(comparePhysicalValues("10k Ohm", "10000 Ohm")->band == PhysicalValueMatchBand::Exact);

  assert(comparePhysicalValues("4R7", "4.7 Ohm")->band == PhysicalValueMatchBand::Exact);

  assert(comparePhysicalValues("4.7uH", "4700nH")->band == PhysicalValueMatchBand::Exact);

  assert(comparePhysicalValues("1MHz", "1000kHz")->band == PhysicalValueMatchBand::Exact);

  // Affix helpers shared by the BOM matcher and the label printer
  assert(startsWithInsensitive("ARM Cortex-M4", "arm "));
  assert(!startsWithInsensitive("AR", "arm"));
  assert(startsWithInsensitive("abc", ""));
  assert(endsWith("10 Typ", " Typ"));
  assert(!endsWith("Typ", " Typ"));
  assert(endsWith("abc", ""));
  assert(!endsWith("10 typ", " Typ"));

  // Free-text helpers shared by the DigiKey importer and the label printer
  assert(value_text::extractInductance("FIXED IND 4R7 uH 3.7A").value_or("") == "4.7uH");
  assert(value_text::extractInductance("10 MH choke").value_or("") == "10mH");
  assert(!value_text::extractInductance("no value here").has_value());
  assert(value_text::looksLikeInductanceValue("4.7 uH"));
  assert(!value_text::looksLikeInductanceValue("100 kHz"));
  assert(value_text::looksLikeFrequencyValue("100 kHz"));
  assert(!value_text::looksLikeFrequencyValue("4.7uH"));

  assert(!comparePhysicalValues("100nF", "100 Ohm").has_value());

  // The built-in bands classify up to 33% as possible and reject values beyond it.
  assert(comparePhysicalValues("120nF", "100nF")->band == PhysicalValueMatchBand::Possible);
  assert(comparePhysicalValues("133nF", "100nF")->band == PhysicalValueMatchBand::Possible);
  assert(comparePhysicalValues("67nF", "100nF")->band == PhysicalValueMatchBand::Possible);
  assert(comparePhysicalValues("134nF", "100nF")->band == PhysicalValueMatchBand::None);
  assert(comparePhysicalValues("66nF", "100nF")->band == PhysicalValueMatchBand::None);

  assert(comparePhysicalValues("101nF", "100nF")->band == PhysicalValueMatchBand::Workable);
}

void testInductanceTextScanner() {
  using value_text::extractInductance;

  // Ordinary text yields canonical values and units.
  assert(extractInductance("FIXED IND 4R7 uH 3.7A").value_or("") == "4.7uH");
  assert(extractInductance("4r7 UH").value_or("") == "4.7uH");
  assert(extractInductance("10 MH choke").value_or("") == "10mH");
  assert(extractInductance("3.3uH").value_or("") == "3.3uH");
  assert(extractInductance("22 nh").value_or("") == "22nH");
  assert(extractInductance("100 ph").value_or("") == "100pH");
  assert(extractInductance("1 h").value_or("") == "1H");
  assert(extractInductance("choke, 47 mH, 2A").value_or("") == "47mH");
  assert(extractInductance("(10mH)").value_or("") == "10mH");
  assert(extractInductance("10\tmH").value_or("") == "10mH");
  assert(extractInductance("10\nmH").value_or("") == "10mH");

  // The first value wins, and a non-matching earlier candidate does not hide a later one.
  assert(extractInductance("5 uH 10 mH").value_or("") == "5uH");
  assert(extractInductance("100 MHz then 2.2 uH").value_or("") == "2.2uH");

  // A number glued to a word character, or a unit followed by one, is not a value.
  assert(!extractInductance("A10mH").has_value());
  assert(!extractInductance("10mHz").has_value());
  assert(!extractInductance("10mH_x").has_value());
  assert(!extractInductance("1R2R3 uH").has_value());
  assert(!extractInductance("4R7").has_value());
  assert(!extractInductance("4R uH").has_value());
  assert(!extractInductance("10 \xC2\xB5" "H").has_value());

  assert(!extractInductance("").has_value());
  assert(!extractInductance("no value here").has_value());
  assert(!extractInductance("12 Ohm").has_value());

  // A 1 MiB digit run must neither overflow the stack nor take quadratic time.
  const string digits(1000000, '7');
  const auto withUnit = extractInductance(digits + " mH");
  assert(withUnit.has_value());
  assert(withUnit->size() == digits.size() + 2);
  assert(withUnit->compare(digits.size(), 2, "mH") == 0);
  assert(!extractInductance(digits).has_value());

  // Many candidates must still finish quickly and find the last value.
  string spaced;
  for (int index = 0; index < 200000; ++index) spaced += "1 ";
  assert(!extractInductance(spaced).has_value());
  assert(extractInductance(spaced + "2 uH").value_or("") == "2uH");
}

// Parsing and search must not depend on the locale: users run every language.
void testClosestValueSearchStaysWithinFamilyAndBand() {
  const auto make = [](const char* id, const char* name, const char* category, vector<Parameter> parameters) {
    InventoryItem item;
    item.id = id;
    item.partName = name;
    item.category = category;
    item.quantity = 5;
    item.parameters = std::move(parameters);
    return item;
  };
  const vector<InventoryItem> items = {
      make("exact", "CAP CER 0.1UF 16V X7R 0603", "Capacitors", {{"Capacitance", "0.1 \xC2\xB5" "F"}}),
      make("edge-high", "CAP CER 130NF 16V", "Capacitors", {{"Capacitance", "130nF"}}),
      make("edge-low", "CAP CER 68NF 16V", "Capacitors", {{"Capacitance", "68nF"}}),
      make("too-high", "CAP CER 140NF 16V", "Capacitors", {{"Capacitance", "140nF"}}),
      make("too-low", "CAP CER 10NF 16V", "Capacitors", {{"Capacitance", "10nF"}}),
      make("far-uf", "CAP CER 1UF 16V", "Capacitors", {{"Capacitance", "1uF"}}),
      make("switch", "SWITCH TACTILE SPST-NO 0.05A 12V", "Switches", {{"Contact Capacitance", "100nF"}}),
      make("mosfet", "MOSFET N-CH 30V 5A", "", {{"Input Capacitance (Ciss)", "100nF"}}),
      make("resistor", "RES 100NF", "Resistors", {{"Resistance", "100 Ohm"}}),
      make("name-only", "100nF", "", {}),
  };

  const auto closest = findClosestPhysicalValues(items, "100nF");
  vector<string> ids;
  for (const auto& match : closest) {
    assert(match.band != PhysicalValueMatchBand::None);
    assert(std::abs(match.relativeDifference) <= 0.33 + 1e-9);
    ids.push_back(items[match.itemIndex].id);
  }
  const auto listed = [&](const char* id) { return find(ids.begin(), ids.end(), id) != ids.end(); };
  assert(listed("exact"));
  assert(listed("edge-high"));
  assert(listed("edge-low"));
  assert(listed("name-only"));
  assert(!listed("too-high"));
  assert(!listed("too-low"));
  assert(!listed("far-uf"));
  assert(!listed("switch"));
  assert(!listed("mosfet"));
  assert(!listed("resistor"));
  assert(closest.size() == 4);
  assert(closest.front().band == PhysicalValueMatchBand::Exact);

  // Ordinary search applies the same band limits.
  const auto ordinary = filterItems(items, "100nF");
  for (const size_t index : ordinary) {
    const auto& id = items[index].id;
    assert(id != "too-high");
    assert(id != "too-low");
    assert(id != "far-uf");
  }
}

void testPhysicalValueCommaDecimalLocale() {
  const char* candidates[] = {"pl_PL.UTF-8", "pl_PL.utf8", "de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8"};
  const string previous = setlocale(LC_ALL, nullptr);
  bool commaLocale = false;
  for (const char* name : candidates) {
    if (setlocale(LC_ALL, name) != nullptr && localeconv()->decimal_point[0] == ',') {
      commaLocale = true;
      break;
    }
  }
  if (!commaLocale) {
    setlocale(LC_ALL, previous.c_str());
    skipOrFailMissingLocale("testPhysicalValueCommaDecimalLocale");
    cout << "No comma-decimal locale installed; skipping locale regression test\n";
    return;
  }

  const auto tenth = parsePhysicalValue("0.1uF");
  assert(tenth.has_value());
  assert(std::abs(tenth->value - 1e-7) < 1e-15);
  assert(std::abs(parsePhysicalValue("4.7k Ohm")->value - 4700.0) < 1e-9);
  assert(std::abs(parsePhysicalValue("4R7")->value - 4.7) < 1e-12);
  assert(std::abs(parsePhysicalValue("1e-3F")->value - 1e-3) < 1e-15);
  assert(std::abs(parsePhysicalValue(".5uH")->value - 5e-7) < 1e-15);
  assert(comparePhysicalValues(string("0.1 ") + "\xC2\xB5" + "F", "100nf")->band == PhysicalValueMatchBand::Exact);
  assert(comparePhysicalValues("0.1UF", "100nf")->band == PhysicalValueMatchBand::Exact);
  assert(!parsePhysicalValue("0.1.2uF").has_value());

  InventoryItem parameterOnly;
  parameterOnly.id = "locale-parameter";
  parameterOnly.partName = "Ceramic capacitor";
  parameterOnly.quantity = 1;
  parameterOnly.parameters = {{"Capacitance", string("0.1 ") + "\xC2\xB5" + "F"}, {"Tolerance", "\xC2\xB1" "10%"}};
  InventoryItem nameOnly;
  nameOnly.id = "locale-name";
  nameOnly.partName = "CAP CER 0.1UF 16V X7R 0603";
  nameOnly.quantity = 1;
  InventoryItem unrelated;
  unrelated.id = "locale-other";
  unrelated.partName = "CAP CER 1UF 16V X7R 0603";
  unrelated.quantity = 1;
  const vector<InventoryItem> items = {parameterOnly, nameOnly, unrelated};
  for (const char* query : {"100nf", "100nF", "0.1uf", "100000pf"}) {
    const auto matches = filterItems(items, query);
    assert(matches.size() == 2);
    assert(items[matches[0]].id != "locale-other");
    assert(items[matches[1]].id != "locale-other");
  }
  // Only items within the match band are listed; the 1 uF item is outside +/-33%.
  const auto closest = findClosestPhysicalValues(items, "100nF");
  assert(closest.size() == 2);
  for (size_t rank = 0; rank < 2; ++rank) {
    assert(items[closest[rank].itemIndex].id == "locale-parameter" || items[closest[rank].itemIndex].id == "locale-name");
    assert(closest[rank].band == PhysicalValueMatchBand::Exact);
  }
  assert(items[closest[0].itemIndex].id != items[closest[1].itemIndex].id);

  setlocale(LC_ALL, previous.c_str());
}

// BOM and DigiKey number parsing reads dot-decimal text and must not depend on the locale.
void testDecimalParsingCommaLocale() {
  const char* candidates[] = {"pl_PL.UTF-8", "pl_PL.utf8", "de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8"};
  const string previous = setlocale(LC_ALL, nullptr);
  const auto checkAll = [] {
    ValueKind kind = ValueKind::Resistance;
    const auto tenth = parseElectricalValue("0.1uF", kind);
    assert(tenth.has_value());
    assert(kind == ValueKind::Capacitance);
    assert(std::abs(*tenth - 1e-7) < 1e-15);
    const auto resistor = parseElectricalValue("4.7k", kind);
    assert(resistor.has_value());
    assert(std::abs(*resistor - 4700.0) < 1e-9);
    const auto fourK7 = parseElectricalValue("4k7", kind);
    assert(fourK7.has_value());
    assert(std::abs(*fourK7 - 4700.0) < 1e-9);  // RKM notation: 4k7 is 4.7 kOhm
    assert(!parseElectricalValue("1.2.3k", kind).has_value());

    assert(digikey_detail::isFiniteDecimal("0.1", 1000.0));
    assert(digikey_detail::isFiniteDecimal("12.50", 1000.0));
    assert(digikey_detail::isFiniteDecimal("1e2", 1000.0));
    assert(!digikey_detail::isFiniteDecimal("1000.5", 1000.0));
    assert(!digikey_detail::isFiniteDecimal("0,1", 1000.0));
    assert(!digikey_detail::isFiniteDecimal("0.1x", 1000.0));
    assert(!digikey_detail::isFiniteDecimal("-1", 1000.0));
    assert(!digikey_detail::isFiniteDecimal("nan", 1000.0));
    assert(!digikey_detail::isFiniteDecimal("", 1000.0));
  };

  checkAll();  // Baseline in the current locale.
  for (const char* name : candidates) {
    if (setlocale(LC_ALL, name) != nullptr && localeconv()->decimal_point[0] == ',') {
      checkAll();
      setlocale(LC_ALL, previous.c_str());
      return;
    }
  }
  setlocale(LC_ALL, previous.c_str());
  skipOrFailMissingLocale("testDecimalParsingCommaLocale");
  cout << "No comma-decimal locale installed; skipping decimal locale regression test\n";
}

#ifndef _WIN32
// Every UTF-8 locale this machine has installed, from `locale -a`.
vector<string> installedUtf8Locales() {
  vector<string> names;
  FILE* pipe = popen("locale -a 2>/dev/null", "r");
  if (pipe == nullptr) return names;
  char line[256];
  while (fgets(line, sizeof line, pipe) != nullptr) {
    const string name = trim(line);
    const auto lowered = toLower(name);
    if (lowered.find("utf8") != string::npos || lowered.find("utf-8") != string::npos) names.push_back(name);
  }
  pclose(pipe);
  return names;
}

// Locales that break naive code, one per failure kind. CI installs all of them
// (INVENTATORY_REQUIRE_LOCALE_TESTS=1): comma decimal (pl, de, fr, ru), Arabic decimal
// separator U+066B (fa, ps), dotless i (tr, az), and other scripts (ar, hi, ja, zh).
const vector<const char*>& requiredTestLocales() {
  static const vector<const char*> names = {"pl_PL.UTF-8", "de_DE.UTF-8", "fr_FR.UTF-8", "ru_RU.UTF-8",
                                            "fa_IR.UTF-8", "ps_AF.UTF-8", "tr_TR.UTF-8", "az_AZ.UTF-8",
                                            "ar_SA.UTF-8", "hi_IN.UTF-8", "ja_JP.UTF-8", "zh_CN.UTF-8"};
  return names;
}

// The labelled part from the website video (TME record): it printed VOUT 3V, VIN 1 to 5V and
// IOUT 0A under Polish.
InventoryItem buckBoostLabelFixture() {
  InventoryItem item;
  item.id = "tps63031";
  item.partName = "PMIC DC/DC CONVERTER UIN 1.8\xC3\xB7" "5.5VDC UOUT 3.3VDC 0.5A WSON10";
  item.manufacturer = "TEXAS INSTRUMENTS";
  item.category = "Integrated Circuits (ICs)";
  item.quantity = 1;
  item.parameters = {{"Function", "PMIC"},
                     {"Type", "DC/DC converter"},
                     {"Voltage - Input", "1.8 to 5.5V"},
                     {"Output Voltage", "3.3V"},
                     {"Output Current", "0.5A"},
                     {"Mounting Type", "SMD"},
                     {"Frequency", "2.2 to 2.6MHz"},
                     {"Topology", "buck-boost"},
                     {"Number of channels", "1"},
                     {"Operating Temperature", "-40 to 125\xC2\xB0" "C"},
                     {"Package / Case", "WSON10"}};
  return item;
}

// Everything that turns vendor text into label, search or matcher text, as one string per check.
vector<string> localeSensitiveOutputs() {
  vector<string> out;
  for (const auto& tile : label_printer_detail::parameterTilesForItem(buckBoostLabelFixture())) {
    out.push_back(tile.caption + "=" + tile.value);
  }
  for (const char* value : {"0.5A", "3.3V", "1.8 to 5.5V", "0.6V", "600 mV", "4.7 kOhms", "0.1 \xC2\xB5" "F",
                            "2.2 to 2.6MHz", "1.25W", "0.033 Ohms", "\xC2\xB1" "0.5%", "12.5pF", "0.0001F",
                            "-40 to 125\xC2\xB0" "C"}) {
    out.push_back(labelTileValue(value));
  }
  const auto passive = [](const char* category, const char* name, const char* value) {
    InventoryItem item;
    item.partName = name;
    item.category = category;
    item.quantity = 1;
    item.parameters = {{category == string("Resistors") ? "Resistance" : "Capacitance", value}};
    return label_printer_detail::mainLabelValue(item);
  };
  out.push_back(passive("Resistors", "RES 4.7K OHM 1% 0603", "4.7 kOhms"));
  out.push_back(passive("Capacitors", "CAP CER 0.1UF 16V X7R 0603", "0.1 \xC2\xB5" "F"));
  const string resistors = "Thick Film Resistors - SMD";
  for (const char* description : {"Resistor 4R7 5% 0805", "Resistor 4K7 5% 0805", "Current Sense Resistors 5 mOhm 1% 2512",
                                  "Thin Film Resistors - SMD MCT 0603-25 0.1% PW 10K"}) {
    for (const auto& parameter : mouserDescriptionParameters(resistors, description)) {
      out.push_back(parameter.name + "=" + parameter.value);
    }
  }
  for (const char* name : {"Output Current", "Voltage - Input (Max)", "IOUT", "Vin", "INDUCTANCE"}) {
    out.push_back(normalizeKey(name) + "|" + toLower(name) + "|" + toUpper(name));
  }
  out.push_back(containsInsensitive("INPUT VOLTAGE", "input") ? "contains" : "missing");
  // The bytes the printer receives.
  LabelPrinterService service(make_unique<MockPrinterBackend>());
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  out.push_back(service.buildZpl(buckBoostLabelFixture(), "R5-A4"));
  return out;
}

// Labels and vendor text must come out byte for byte the same in every language. This runs
// with the raw locale switched under the code, without the app's own locale setup, so the code
// itself is proven locale-independent.
void testLabelValuesIdenticalInEveryLocale() {
  const string previous = setlocale(LC_ALL, nullptr);
  setlocale(LC_ALL, "C");
  const auto baseline = localeSensitiveOutputs();

  // The baseline itself is right: the label from the video.
  const auto tiles = label_printer_detail::parameterTilesForItem(buckBoostLabelFixture());
  assert(tiles.size() >= 3);
  assert(tiles[0].caption == "OUTPUT VOLTAGE");
  assert(tiles[0].value == "3.3V");
  assert(tiles[1].caption == "INPUT VOLTAGE");
  assert(tiles[1].value == "1.8 to 5.5V");
  assert(tiles[2].caption == "OUTPUT CURRENT");
  assert(tiles[2].value == "500mA");
  assert(labelTileValue("0.6V") == "600mV");
  assert(labelTileValue("600 mV") == "600mV");
  const auto& zpl = baseline.back();
  assert(zpl.find("3.3V") != string::npos);
  assert(zpl.find("1.8 to 5.5V") != string::npos);
  assert(zpl.find("500mA") != string::npos);
  assert(normalizeKey("IOUT") == "iout");

  size_t tested = 0;
  for (const auto& name : installedUtf8Locales()) {
    if (setlocale(LC_ALL, name.c_str()) == nullptr) continue;
    ++tested;
    const auto outputs = localeSensitiveOutputs();
    for (size_t index = 0; index < max(outputs.size(), baseline.size()); ++index) {
      const auto got = index < outputs.size() ? outputs[index] : string("<missing>");
      const auto want = index < baseline.size() ? baseline[index] : string("<missing>");
      if (got != want) {
        cerr << "Locale " << name << " changed output " << index << ": got \"" << got << "\", want \"" << want << "\"\n";
        assert(false);
      }
    }
  }
  setlocale(LC_ALL, previous.c_str());

  const char* require = getenv("INVENTATORY_REQUIRE_LOCALE_TESTS");
  const bool required = require != nullptr && string(require) == "1";
  for (const char* name : requiredTestLocales()) {
    const bool present = setlocale(LC_ALL, name) != nullptr;
    setlocale(LC_ALL, previous.c_str());
    if (!present && required) {
      cerr << "INVENTATORY_REQUIRE_LOCALE_TESTS=1 but locale " << name << " is not installed\n";
      std::exit(1);
    }
  }
  if (tested == 0) {
    skipOrFailMissingLocale("testLabelValuesIdenticalInEveryLocale");
    cout << "No UTF-8 locale installed; skipping label locale test\n";
  }
}

// Whatever language the user runs, the app's own setup leaves numbers, case rules and dates in
// machine format, and keeps the terminal in UTF-8.
void testProcessLocaleIsMachineFormatForEveryLanguage() {
  const string previous = setlocale(LC_ALL, nullptr);
  const bool cUtf8 = setlocale(LC_CTYPE, "C.UTF-8") != nullptr;
  setlocale(LC_ALL, previous.c_str());
  const auto baseline = [&] {
    setlocale(LC_ALL, "C");
    auto outputs = localeSensitiveOutputs();
    setlocale(LC_ALL, previous.c_str());
    return outputs;
  }();

  size_t tested = 0;
  for (const auto& name : installedUtf8Locales()) {
    ScopedEnvironment all("LC_ALL", name);
    ScopedEnvironment lang("LANG", name);
    assert(applyProcessLocale());
    ++tested;
    const auto* conventions = localeconv();
    if (string(conventions->decimal_point) != "." || string(conventions->thousands_sep) != "" || !characterSetIsUtf8() ||
        (cUtf8 && std::tolower('I') != 'i') || localeSensitiveOutputs() != baseline) {
      cerr << "Process locale for " << name << " is not machine format: decimal \"" << conventions->decimal_point
           << "\", UTF-8 " << characterSetIsUtf8() << '\n';
      assert(false);
    }
    // Dates are numeric everywhere.
    tm when{};
    when.tm_year = 126;
    when.tm_mon = 11;
    when.tm_mday = 19;
    when.tm_hour = 13;
    when.tm_min = 44;
    char buffer[32];
    strftime(buffer, sizeof buffer, "%Y-%m-%d %H:%M", &when);
    assert(string(buffer) == "2026-12-19 13:44");
  }
  setlocale(LC_ALL, previous.c_str());
  if (tested == 0) {
    skipOrFailMissingLocale("testProcessLocaleIsMachineFormatForEveryLanguage");
    cout << "No UTF-8 locale installed; skipping process locale test\n";
  }
}
#endif

void testPhysicalValueSearchIntegration() {
  vector<InventoryItem> items;

  InventoryItem cap1;
  cap1.id = "cap-01uf";
  cap1.partName = "0.1uF Capacitor";
  cap1.category = "Capacitors";
  cap1.quantity = 50;
  cap1.parameters = {{"Capacitance", string("0.1 ") + "\xC2\xB5" + "F"}, {"Voltage", "50V"}};
  items.push_back(cap1);

  InventoryItem cap2;
  cap2.id = "cap-100nf";
  cap2.partName = "100nF Capacitor";
  cap2.category = "Capacitors";
  cap2.quantity = 100;
  cap2.parameters = {{"Capacitance", "100nF"}, {"Voltage", "50V"}};
  items.push_back(cap2);

  InventoryItem cap3;
  cap3.id = "cap-1uf";
  cap3.partName = "1uF Capacitor";
  cap3.category = "Capacitors";
  cap3.quantity = 25;
  cap3.parameters = {{"Capacitance", "1uF"}, {"Voltage", "16V"}};
  items.push_back(cap3);

  InventoryItem res1;
  res1.id = "res-10k";
  res1.partName = "10k Resistor";
  res1.category = "Resistors";
  res1.quantity = 200;
  res1.parameters = {{"Resistance", "10k Ohm"}, {"Tolerance", "1%"}};
  items.push_back(res1);

  InventoryItem res2;
  res2.id = "res-10000";
  res2.partName = "10000 Ohm Resistor";
  res2.category = "Resistors";
  res2.quantity = 150;
  res2.parameters = {{"Resistance", "10000 Ohm"}, {"Tolerance", "1%"}};
  items.push_back(res2);

  auto capFiltered = filterItems(items, "100nF");
  assert(capFiltered.size() == 2);  // exactly the two equivalent capacitors, nothing else
  bool foundCap1 = false, foundCap2 = false;
  for (size_t idx : capFiltered) {
    if (items[idx].id == "cap-01uf") foundCap1 = true;
    if (items[idx].id == "cap-100nf") foundCap2 = true;
  }
  assert(foundCap1);
  assert(foundCap2);

  capFiltered = filterItems(items, "0.1uF");
  assert(capFiltered.size() == 2);  // exactly the two equivalent capacitors, nothing else
  foundCap1 = false;
  foundCap2 = false;
  for (size_t idx : capFiltered) {
    if (items[idx].id == "cap-01uf") foundCap1 = true;
    if (items[idx].id == "cap-100nf") foundCap2 = true;
  }
  assert(foundCap1);
  assert(foundCap2);

  auto resFiltered = filterItems(items, "10k");
  assert(resFiltered.size() == 2);  // 10k and 10000 Ohm, nothing else
  bool foundRes1 = false, foundRes2 = false;
  for (size_t idx : resFiltered) {
    if (items[idx].id == "res-10k") foundRes1 = true;
    if (items[idx].id == "res-10000") foundRes2 = true;
  }
  assert(foundRes1);
  assert(foundRes2);

  // Values that only appear in the part name must match equivalent spellings.
  {
    vector<InventoryItem> named;
    InventoryItem nameOnly;
    nameOnly.id = "name-only-01uf";
    nameOnly.partName = "0.1uF";
    nameOnly.quantity = 10;
    named.push_back(nameOnly);
    InventoryItem spaced;
    spaced.id = "name-only-spaced";
    spaced.partName = "Ceramic 0.1 uF X7R";
    spaced.quantity = 10;
    named.push_back(spaced);
    InventoryItem other;
    other.id = "name-only-1uf";
    other.partName = "1uF";
    other.quantity = 10;
    named.push_back(other);
    InventoryItem resistor;
    resistor.id = "name-only-100ohm";
    resistor.partName = "100 Ohm";
    resistor.quantity = 10;
    named.push_back(resistor);

    const auto byName = filterItems(named, "100nf");
    assert(byName.size() == 2);
    assert(named[byName[0]].id != "name-only-1uf");
    assert(named[byName[1]].id != "name-only-1uf");
    assert(filterItems(named, "100nF").size() == 2);
    assert(!findClosestPhysicalValues(named, "100nF").empty());
  }

  // Capacitor RKM notation and screw sizes are not resistances, so they only match as text.
  {
    vector<InventoryItem> notation;
    InventoryItem screw;
    screw.id = "notation-screw";
    screw.partName = "M3x8 screw";
    screw.quantity = 10;
    notation.push_back(screw);
    InventoryItem standoff;
    standoff.id = "notation-standoff";
    standoff.partName = "M3 Standoff";
    standoff.quantity = 10;
    notation.push_back(standoff);
    InventoryItem resistor300k;
    resistor300k.id = "notation-300k";
    resistor300k.partName = "Resistor";
    resistor300k.quantity = 10;
    resistor300k.parameters = {{"Resistance", "300 kOhm"}};
    notation.push_back(resistor300k);
    InventoryItem capacitor;
    capacitor.id = "notation-4u7";
    capacitor.partName = "Capacitor 4u7 16V";
    capacitor.quantity = 10;
    notation.push_back(capacitor);

    const auto screws = filterItems(notation, "M3");
    assert(screws.size() == 2);
    for (const size_t index : screws) {
      assert(notation[index].id == "notation-screw" || notation[index].id == "notation-standoff");
    }
    for (const auto& match : rankedFilterItems(notation, "M3", {}, 5)) {
      assert(!match.hasPhysicalComparison);
    }

    const auto caps = filterItems(notation, "4u7");
    assert(caps.size() == 1);
    assert(notation[caps[0]].id == "notation-4u7");
  }

  // param: prefix should also work with physical values
  auto paramFiltered = filterItems(items, "param:Capacitance=0.1uF");
  assert(paramFiltered.size() == 2);
  foundCap1 = false;
  foundCap2 = false;
  for (size_t idx : paramFiltered) {
    if (items[idx].id == "cap-01uf") foundCap1 = true;
    if (items[idx].id == "cap-100nf") foundCap2 = true;
  }
  assert(foundCap1);
  assert(foundCap2);

  const auto ranked = rankedFilterItems(items, "101nF", {}, 5);
  assert(ranked.size() == 2);
  assert(ranked[0].band == PhysicalValueMatchBand::Workable);
  assert(ranked[1].band == PhysicalValueMatchBand::Workable);
  assert(ranked[0].relativeDifference <= ranked[1].relativeDifference + 1e-12);

  const auto closest = findClosestPhysicalValues(items, "9.9k");
  assert(closest.size() >= 1);
  assert(items[closest[0].itemIndex].id == "res-10k");
  assert(closest[0].band == PhysicalValueMatchBand::Workable);
}

}  // namespace

void inventatory_test::registerPhysicalValueTests(TestList& tests) {
  tests.add("inventory", "PhysicalValueParsing", testPhysicalValueParsing);
  tests.add("inventory", "PhysicalValueMatching", testPhysicalValueMatching);
  tests.add("inventory", "InductanceTextScanner", testInductanceTextScanner);
  tests.add("inventory", "PhysicalValueSearchIntegration", testPhysicalValueSearchIntegration);
  tests.add("inventory", "ClosestValueSearchStaysWithinFamilyAndBand", testClosestValueSearchStaysWithinFamilyAndBand);
  tests.add("inventory", "PhysicalValueCommaDecimalLocale", testPhysicalValueCommaDecimalLocale);
  tests.add("inventory", "DecimalParsingCommaLocale", testDecimalParsingCommaLocale);
#ifndef _WIN32
  tests.add("inventory", "LabelValuesIdenticalInEveryLocale", testLabelValuesIdenticalInEveryLocale);
  tests.add("inventory", "ProcessLocaleIsMachineFormatForEveryLanguage", testProcessLocaleIsMachineFormatForEveryLanguage);
#endif
}
