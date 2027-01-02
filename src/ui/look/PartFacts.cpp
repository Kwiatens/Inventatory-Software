// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "ui/look/PartFacts.h"

#include "core/inventory/ParameterLookup.h"
#include "core/parts/DecimalParse.h"
#include "core/parts/PartDescriptor.h"
#include "core/parts/PhysicalValue.h"
#include "core/text/AsciiText.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <initializer_list>
#include <optional>

namespace inventatory::look {

using namespace std;

namespace {

constexpr int kValueColumns = 10;

bool isDigit(char ch) { return isdigit(static_cast<unsigned char>(ch)) != 0; }
bool isLetter(char ch) { return isalpha(static_cast<unsigned char>(ch)) != 0; }

// "0.047", "4.7", "100": three decimals and no zeros behind them.
string plainNumber(double value) {
  auto text = formatClassicFixed(value, 3);
  while (text.back() == '0') text.pop_back();
  if (text.back() == '.') text.pop_back();
  return text;
}

string known(const InventoryItem& item, initializer_list<const char*> names) {
  const auto value = parameterValue(item, names);
  if (!value.has_value()) return {};
  const auto text = trim(*value);
  return text == "-" || text == "N/A" ? string() : text;
}

string upTo(const string& text, initializer_list<const char*> ends) {
  size_t end = text.size();
  for (const auto* stop : ends) end = min(end, text.find(stop));
  return trim(text.substr(0, end));
}

// "16V" and "16 V @ 85C" become "16 V".
string rated(const string& text) {
  const auto first = upTo(text, {" @", ",", " (", " Max", "~"});
  string spaced;
  for (size_t index = 0; index < first.size(); ++index) {
    if (index > 0 && isLetter(first[index]) && isDigit(first[index - 1])) spaced += ' ';
    spaced += first[index];
  }
  return spaced;
}

string joined(initializer_list<string> words, const string& between = " ") {
  string text;
  for (const auto& word : words) {
    if (!word.empty()) text += (text.empty() ? "" : between) + word;
  }
  return text;
}

string withoutPlusMinus(string text) {
  constexpr const char* kPlusMinus = "\xC2\xB1";
  if (text.rfind(kPlusMinus, 0) == 0) text.erase(0, 2);
  return text;
}

string groupName(const string& category) {
  const auto name = upTo(displayCategory(category), {",", " ("});
  if (name.empty() || name == "Unclassified Component" || name == "Unsorted") return "Other parts";
  if (name == "Integrated Circuits") return "ICs";
  if (name == "Discrete Semiconductor Products") return "Diodes and transistors";
  string sentence = name;
  // Somebody types "Resistor", and an order says "Resistors".
  for (const char* one : {"Capacitor", "Connector", "Crystal", "Diode", "Fuse", "Inductor", "Oscillator", "Resistor",
                          "Sensor", "Transistor"}) {
    if (containsInsensitive(one, name) && name.size() == string(one).size()) sentence = string(one) + "s";
  }
  for (size_t index = 1; index < sentence.size(); ++index) {
    const bool startsWord = sentence[index - 1] == ' ';
    const bool shortForm = index + 1 < sentence.size() && isupper(static_cast<unsigned char>(sentence[index + 1])) != 0;
    if (startsWord && !shortForm)
      sentence[index] = static_cast<char>(asciiToLower(static_cast<unsigned char>(sentence[index])));
  }
  return sentence;
}

// Passives are known by the size of the case, everything else by the name the maker gives it.
string packageOf(const InventoryItem& item, bool passive) {
  auto text = passive ? string() : known(item, {"Supplier Device Package"});
  if (text.empty()) text = known(item, {"Package / Case", "Case / Package", "Package", "Supplier Device Package"});
  text = upTo(text, {" (", ","});
  if (text == "Nonstandard") return {};
  // "Micro3/SOT-23" and "0603/SOD-523F": the name that people know is the one with a dash.
  for (size_t from = 0; text.find('/') != string::npos && from < text.size();) {
    const auto to = min(text.find('/', from), text.size());
    const auto name = text.substr(from, to - from);
    if (name.find('-') != string::npos) return shortNumber(name, 8);
    from = to + 1;
  }
  return shortNumber(text, 8);
}

string capacitorType(const InventoryItem& item) {
  const auto name = toLower(item.partName);
  if (containsInsensitive(name, "alum") || containsInsensitive(name, "electrolytic")) return "Electrolytic";
  if (containsInsensitive(name, "tant")) return "Tantalum";
  if (containsInsensitive(name, "film")) return "Film";
  if (containsInsensitive(name, " cer") || !known(item, {"Temperature Coefficient"}).empty()) return "Ceramic";
  return "Capacitor";
}

// The column for the type has room for about thirteen letters.
string shortType(string text) {
  const auto replaceWord = [&](const string& from, const string& to) {
    const auto at = text.find(from);
    if (at != string::npos) text.replace(at, from.size(), to);
  };
  replaceWord("-Channel", "-ch");
  replaceWord("-channel", "-ch");
  replaceWord("Schottky diode", "Schottky");
  replaceWord(" transistor", "");
  replaceWord(" converter", "");
  replaceWord(" regulator", " reg.");
  replaceWord("Microcontroller", "MCU");
  return text;
}

string sentenceCase(string text) {
  for (size_t index = 1; index < text.size(); ++index) {
    const bool shortForm = isupper(static_cast<unsigned char>(text[index - 1])) != 0 ||
                           (index + 1 < text.size() && isupper(static_cast<unsigned char>(text[index + 1])) != 0);
    if (text[index - 1] == ' ' && !shortForm)
      text[index] = static_cast<char>(asciiToLower(static_cast<unsigned char>(text[index])));
  }
  return text;
}

string otherRating(const InventoryItem& item) {
  const auto volt = rated(
      known(item, {"Voltage - DC Reverse (Vr) (Max)", "Drain to Source Voltage (Vdss)",
                   "Voltage - Collector Emitter Breakdown (Max)", "Voltage - Reverse Standoff (Typ)",
                   "Voltage - Output (Min/Fixed)", "Voltage Rating - DC", "Voltage Rating"}));
  const auto ampere = rated(known(item, {"Current - Average Rectified (Io)", "Current - Collector (Ic) (Max)",
                                         "Current Rating (Amps)", "Current - Output", "Current Rating"}));
  return joined({volt, ampere});
}

}  // namespace

string resistanceText(double ohm) {
  if (ohm >= 1e6) return plainNumber(ohm / 1e6) + "M";
  if (ohm >= 1e3) return plainNumber(ohm / 1e3) + "k";
  if (ohm < 1.0 && ohm > 0.0) return plainNumber(ohm) + " \xCE\xA9";
  return plainNumber(ohm);
}

string capacitanceText(double farad) {
  // 100 nF reads as 0.1 µF, like on the bags. The margin is for values that are a hair below it.
  if (farad >= 0.09999e-6)
    return plainNumber(farad * 1e6) +
           " \xC2\xB5"
           "F";
  if (farad >= 0.9999e-9) return plainNumber(farad * 1e9) + " nF";
  return plainNumber(farad * 1e12) + " pF";
}

string inductanceText(double henry) {
  if (henry >= 0.9999e-3) return plainNumber(henry * 1e3) + " mH";
  if (henry >= 0.9999e-6)
    return plainNumber(henry * 1e6) +
           " \xC2\xB5"
           "H";
  return plainNumber(henry * 1e9) + " nH";
}

string valueText(PhysicalValueType kind, double value) {
  if (kind == PhysicalValueType::Capacitance) return capacitanceText(value);
  if (kind == PhysicalValueType::Inductance) return inductanceText(value);
  const auto text = resistanceText(value);
  return isDigit(text.back()) ? text + " \xCE\xA9" : text;
}

optional<PhysicalValue> typedValue(const string& typed, PhysicalValueType likely) {
  const auto text = trim(typed);
  if (text.empty() || !isDigit(text.front()) || all_of(text.begin(), text.end(), isDigit)) return nullopt;
  auto value = parsePhysicalValue(text);
  if (value.has_value() && value->type != PhysicalValueType::Unknown) return value;
  if (likely == PhysicalValueType::Unknown) {
    likely = string("npuNPU").find(text.back()) != string::npos ? PhysicalValueType::Capacitance
                                                                : PhysicalValueType::Resistance;
  }
  value = parsePhysicalValue(text + (likely == PhysicalValueType::Capacitance  ? "F"
                                     : likely == PhysicalValueType::Inductance ? "H"
                                                                               : "ohm"));
  return value.has_value() && value->type == likely && value->value > 0.0 ? value : nullopt;
}

string typedValueText(const string& typed, const PhysicalValue& value) {
  const auto text = trim(typed);
  const auto unitAt = text.find_first_not_of("0123456789. ");
  const bool farad = value.type == PhysicalValueType::Capacitance;
  if (unitAt != string::npos && (farad || value.type == PhysicalValueType::Inductance)) {
    const char prefix = static_cast<char>(asciiToLower(static_cast<unsigned char>(text[unitAt])));
    const double unit = prefix == 'p' ? 1e-12 : prefix == 'n' ? 1e-9 : 0.0;
    if (unit > 0.0) return plainNumber(value.value / unit) + " " + prefix + (farad ? "F" : "H");
  }
  return valueText(value.type, value.value);
}

string shortNumber(const string& number, int columns) {
  const auto room = static_cast<size_t>(max(columns, 1));
  if (displayWidth(number) <= room) return number;
  // "ESP32-S3-WROOM-1" is still known as "ESP32-S3".
  auto text = number;
  for (auto dash = number.rfind('-'); dash != string::npos && dash >= 4; dash = number.rfind('-', dash - 1)) {
    text = number.substr(0, dash);
    if (displayWidth(text) <= room) return text;
  }
  const auto lastDigit = text.find_last_of("0123456789");
  if (lastDigit != string::npos && lastDigit >= 4) text = text.substr(0, lastDigit + 1);
  return displayWidth(text) <= room ? text : takeCells(text, room);
}

string PartFacts::name() const {
  if (measured && !value.empty() && isDigit(value.back())) return value + " \xCE\xA9";
  return value;
}

PartFacts partFacts(const InventoryItem& item) {
  PartFacts facts;
  facts.group = groupName(item.category);
  facts.maker = item.manufacturer;
  facts.number = item.vendorMetadata.manufacturerPartNumber.empty() ? item.sku
                                                                    : item.vendorMetadata.manufacturerPartNumber;

  const bool capacitor = categoryContains(item, {"capacitor"});
  const bool resistor = categoryContains(item, {"resistor"});
  const bool inductor = categoryContains(item, {"inductor", "choke", "coil"});
  facts.package = packageOf(item, capacitor || resistor || inductor);

  const auto measure = [&](const string& stated, PhysicalValueType type, string (*text)(double)) {
    for (const auto& candidate : {stated, splitPartName(item.partName).value}) {
      const auto parsed = parsePhysicalValue(candidate);
      if (!parsed.has_value() || (parsed->type != type && parsed->type != PhysicalValueType::Unknown)) continue;
      if (parsed->type == PhysicalValueType::Unknown && candidate != stated) continue;
      facts.size = parsed->value;
      facts.value = text(parsed->value);
      facts.measured = true;
      facts.kind = type;
      return;
    }
  };
  if (capacitor) {
    measure(known(item, {"Capacitance", "Value"}), PhysicalValueType::Capacitance, capacitanceText);
    facts.type = capacitorType(item);
    facts.rating = joined({rated(known(item, {"Voltage - Rated", "Rated Voltage", "Voltage"})),
                           upTo(known(item, {"Temperature Coefficient", "Dielectric"}), {",", " "})});
  } else if (resistor) {
    measure(known(item, {"Resistance", "Value"}), PhysicalValueType::Resistance, resistanceText);
    facts.type = upTo(known(item, {"Composition"}), {","});
    if (facts.type.empty()) facts.type = "Resistor";
    const auto power = known(item, {"Power (Watts)", "Power Rating", "Power"});
    facts.rating = joined(
        {withoutPlusMinus(known(item, {"Tolerance"})),
         trim(power.substr(power.find_last_of(',') == string::npos ? 0 : power.find_last_of(',') + 1))});
  } else if (inductor) {
    measure(inductanceValue(item).value_or(string()), PhysicalValueType::Inductance, inductanceText);
    facts.type = "Inductor";
    facts.rating = rated(known(item, {"Current Rating (Amps)", "Current Rating"}));
  }

  if (facts.value.empty()) {
    facts.value = facts.number.empty() ? item.partName : facts.number;
    if (facts.type.empty()) {
      const auto described = describePart(item);
      if (described.source != PartLabelSource::ManualOverride && !described.usedFallback)
        facts.type = shortType(sentenceCase(described.purposeLabel));
    }
    if (facts.rating.empty()) facts.rating = otherRating(item);
    if (!facts.type.empty()) facts.value = shortNumber(facts.value, kValueColumns);
  }
  return facts;
}

vector<pair<string, string>> partSpecs(const InventoryItem& item) {
  vector<pair<string, string>> specs;
  const auto add = [&](const string& label, string value) {
    if (value.empty() || specs.size() >= 5) return;
    specs.emplace_back(label, move(value));
  };
  const auto temperature = [&] {
    auto text = upTo(known(item, {"Operating Temperature", "Operating Temperature - Junction"}), {" ("});
    const auto range = text.find(" ~ ");
    if (range == string::npos) return text;
    // "-55°C ~ 125°C" says the unit twice.
    auto low = text.substr(0, range);
    const auto degree = low.find("\xC2\xB0");
    if (degree != string::npos) low = low.substr(0, degree);
    auto high = text.substr(range + 3);
    const auto highDegree = high.find("\xC2\xB0");
    if (highDegree != string::npos) high.insert(highDegree, " ");
    return low + " to " + high;
  };
  const auto mounting = [&] {
    const auto text = known(item, {"Mounting Type"});
    if (containsInsensitive(text, "surface")) return string("SMD");
    if (containsInsensitive(text, "through")) return string("Through hole");
    return text;
  };
  const bool resistor = categoryContains(item, {"resistor"});
  if (!resistor) add("Tolerance", withoutPlusMinus(known(item, {"Tolerance"})));
  add("Forward", rated(known(item, {"Voltage - Forward (Vf) (Max) @ If", "Forward Voltage"})));
  add("Input", joined({known(item, {"Voltage - Input (Min)"}), known(item, {"Voltage - Input (Max)"})}, " to "));
  add("Supply", known(item, {"Voltage - Supply"}));
  add("Switching", known(item, {"Frequency - Switching"}));
  add("Clamps at", rated(known(item, {"Voltage - Clamping (Max) @ Ipp"})));
  add("Gain", known(item, {"DC Current Gain (hFE) (Min) @ Ic, Vce"}));
  add("DC resistance", upTo(known(item, {"DC Resistance (DCR)", "DC Resistance"}), {" Max"}));
  add("Saturates at", rated(known(item, {"Current - Saturation (Isat)"})));
  add("Pins", known(item, {"Number of Positions", "Pin Count"}));
  add("Pitch", known(item, {"Pitch - Mating", "Pitch"}));
  if (resistor) add("Tempco", withoutPlusMinus(known(item, {"Temperature Coefficient"})));
  add("Temperature", temperature());
  add("Mounting", mounting());
  return specs;
}

bool hasPlace(const InventoryItem& item, const vector<InventatoryRack>& racks) {
  return !storageLocation(item, racks).empty();
}

string placeText(const InventoryItem& item, const vector<InventatoryRack>& racks) {
  const auto rack = find_if(racks.begin(), racks.end(),
                            [&](const InventatoryRack& candidate) { return candidate.id == item.rackId; });
  if (rack != racks.end() && !item.rackSlot.empty()) {
    const auto more = item.moreSlots.empty() ? string() : " +" + to_string(item.moreSlots.size());
    return rackTitle(*rack) + ", " + item.rackSlot + more;
  }
  const auto place = storageLocation(item, racks);
  return place.empty() ? "No location" : place;
}

}  // namespace inventatory::look
