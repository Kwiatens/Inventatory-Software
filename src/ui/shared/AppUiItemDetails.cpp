// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - item-detail field selection and rendering helpers.

#include "ui/shared/AppUiShared.h"
#include "core/parts/PartDescriptor.h"
#include "core/parts/PhysicalValue.h"

#include <algorithm>
#include <cctype>
#include <optional>

namespace inventatory {

using namespace std;

bool categoryContains(const InventoryItem& item, initializer_list<const char*> needles) {
  const auto category = normalizeKey(displayCategory(item.category));
  if (category.empty()) return false;
  for (const auto* needle : needles) {
    const auto normalizedNeedle = normalizeKey(needle);
    if (normalizedNeedle.empty()) continue;
    if (category.find(normalizedNeedle) != string::npos || normalizedNeedle.find(category) != string::npos) {
      return true;
    }
  }
  return false;
}

bool looksLikeFrequencyValue(const string& value) {
  return normalizeKey(value).find("hz") != string::npos;
}

bool looksLikeInductanceValue(const string& value) {
  const auto normalized = normalizeKey(value);
  if (normalized.empty() || looksLikeFrequencyValue(value)) {
    return false;
  }
  if (normalized.find("uh") != string::npos || normalized.find("nh") != string::npos ||
      normalized.find("ph") != string::npos || normalized.find("henry") != string::npos) {
    return true;
  }
  return normalized.find_first_of("0123456789") != string::npos && normalized.back() == 'h';
}

optional<string> extractInductanceFromText(const string& text) {
  return value_text::extractInductance(text);
}

optional<string> parameterValueMatching(const InventoryItem& item, initializer_list<const char*> names,
                                        bool (*predicate)(const string&)) {
  for (const auto* name : names) {
    for (const auto& parameter : item.parameters) {
      if (!parameterLabelMatches(parameter.name, name)) {
        continue;
      }
      const auto value = trim(parameter.value);
      if (!value.empty() && !looksLikePackagingValue(value) && predicate(value)) {
        return value;
      }
    }
  }
  return nullopt;
}

optional<string> inferredInductanceValue(const InventoryItem& item) {
  if (const auto value = parameterValueMatching(item, {"Inductance", "Value"}, looksLikeInductanceValue)) {
    return value;
  }
  return extractInductanceFromText(item.notes + " " + item.partName + " " + item.sku);
}

string prettyLabel(const string& label) {
  const auto trimmed = trim(label);
  if (!trimmed.empty()) {
    return trimmed;
  }
  return "Value";
}

vector<DetailField> electricalFieldsForItem(const InventoryItem& item) {
  // Vendor placeholders ("-", "N/A") carry no value, so they are dropped.
  const auto isPlaceholder = [](const string& value) {
    const auto trimmed = trim(value);
    // normalizeKey drops punctuation, so "N/A" and "n.a." both reduce to "na".
    return trimmed.empty() || trimmed == "-" || trimmed == "\xE2\x80\x93" || trimmed == "\xE2\x80\x94" ||
           normalizeKey(trimmed) == "na";
  };
  vector<DetailField> fields;
  const auto addField = [&](const string& label, optional<string> value) {
    if (value && !isPlaceholder(*value)) {
      fields.push_back({label + ": ", *value, uiLabelColor(), uiTitleColor()});
    }
  };
  const auto addValueAndPackage = [&](const string& label, optional<string> value,
                                      optional<string> package) {
    addField(label, move(value));
    addField("Package", move(package));
  };
  const auto hasParameter = [&](initializer_list<const char*> names) {
    return findParameter(item.parameters, names) != nullptr;
  };
  const auto exactValue = [&](const char* name) -> optional<string> {
    const auto* parameter = findParameter(item.parameters, {name});
    if (parameter && normalizeKey(parameter->name) == normalizeKey(name)) {
      return trim(parameter->value);
    }
    return nullopt;
  };

  const auto package = parameterValue(item, {"Package / Case", "Package Case", "Case / Package", "Case Package",
                                             "Supplier Device Package", "Device Package", "Package"});

  if (categoryContains(item, {"capacitor"})) {
    addValueAndPackage("Capacitance", parameterValue(item, {"Capacitance", "Value"}), package);
    addField("Operating Voltage", parameterValue(item, {"Operating Voltage", "Voltage", "Voltage - Rated", "Rated Voltage"}));
    addField("Tolerance", parameterValue(item, {"Tolerance"}));
    addField("Type", parameterValue(item, {"Type", "Dielectric", "Dielectric Type"}));
    addField("ESR", parameterValue(item, {"ESR", "ESR (Equivalent Series Resistance)"}));
    addField("Lifetime @ Temp.", parameterValue(item, {"Lifetime @ Temp.", "Lifetime"}));
    addField("Polarization", parameterValue(item, {"Polarization"}));
    addField("Operating Temperature", parameterValue(item, {"Operating Temperature"}));
    addField("Applications", parameterValue(item, {"Applications"}));
    addField("Size / Dimension", parameterValue(item, {"Size / Dimension"}));
    return fields;
  }

  if (categoryContains(item, {"resistor"})) {
    addValueAndPackage("Resistance", parameterValue(item, {"Resistance", "Value"}), package);
    addField("Power Dissipation",
             parameterValue(item, {"Power Dissipation", "Power (Watts)", "Power Rating", "Power", "Power - Max", "Watts"}));
    addField("Tolerance", parameterValue(item, {"Tolerance"}));
    addField("Composition", parameterValue(item, {"Composition"}));
    addField("Temperature Coefficient", parameterValue(item, {"Temperature Coefficient", "Tempco"}));
    addField("Operating Temperature", parameterValue(item, {"Operating Temperature"}));
    addField("Size / Dimension", parameterValue(item, {"Size / Dimension"}));
    addField("Height", parameterValue(item, {"Height - Seated (Max)", "Height"}));
    addField("Number of Terminations", parameterValue(item, {"Number of Terminations"}));
    return fields;
  }

  if (categoryContains(item, {"indicator", "led"})) {
    addValueAndPackage("Color", parameterValue(item, {"Color"}), package);
    addField("Forward Voltage", parameterValue(item, {"Forward Voltage", "Vf"}));
    addField("Wavelength", parameterValue(item, {"Wavelength"}));
    addField("Current", parameterValue(item, {"Current", "If", "Forward Current"}));
    addField("Type", parameterValue(item, {"Type"}));
    return fields;
  }

  // Broad vendor categories can contain several types with different electrical fields.
  const auto descriptor = describePart(item);
  const auto partType = descriptor.source == PartLabelSource::ManualOverride ? string() : descriptor.purposeLabel;
  const bool integratedCircuit = categoryContains(item, {"integrated circuit", "integrated circuits"});
  if (categoryContains(item, {"mcu", "microcontroller"}) || partType == "Microcontroller" ||
      (integratedCircuit && hasParameter({"Program Memory Size"}) &&
       hasParameter({"Core Processor", "Core Size", "Number of I/O", "Number of inputs/outputs"}))) {
    addValueAndPackage("Flash", parameterValue(item, {"Program Memory Size", "Flash Size", "Flash"}), package);
    addField("Core", parameterValue(item, {"Core Processor", "Core", "Core Size"}));
    addField("Operating Voltage", parameterValue(item, {"Operating Voltage", "Voltage - Supply", "Voltage"}));
    addField("RAM", parameterValue(item, {"RAM Size", "RAM", "Memory"}));
    addField("Clock", parameterValue(item, {"Clock Speed", "Clock Frequency", "Speed"}));
    addField("I/O", parameterValue(item, {"Number of I/O", "Number of inputs/outputs"}));
    addField("Program Memory", parameterValue(item, {"Program Memory Type"}));
    addField("EEPROM", parameterValue(item, {"EEPROM Size"}));
    addField("Connectivity", parameterValue(item, {"Connectivity", "Interface"}));
    addField("Peripherals", parameterValue(item, {"Peripherals", "Integrated circuit features"}));
    addField("Operating Temperature", parameterValue(item, {"Operating Temperature"}));
    addField("Mounting Type", parameterValue(item, {"Mounting Type"}));
    addField("DigiKey Programmable", parameterValue(item, {"DigiKey Programmable"}));
    return fields;
  }

  if (integratedCircuit) {
    if (hasParameter({"Memory Type", "Memory Format", "Memory Size"}) ||
        hasParameter({"Program Memory Size", "Program Memory Type"})) {
      addValueAndPackage("Memory", parameterValue(item, {"Memory Size", "Program Memory Size", "EEPROM Size", "Memory"}), package);
      addField("Memory Type", parameterValue(item, {"Memory Type", "Memory Format"}));
      addField("Memory Interface", parameterValue(item, {"Memory Interface", "Interface"}));
      addField("Technology", parameterValue(item, {"Technology"}));
      addField("Clock", parameterValue(item, {"Clock Frequency", "Speed"}));
      addField("Operating Voltage", parameterValue(item, {"Voltage - Supply", "Voltage - Supply (Min/Max)", "Voltage - Supply (Min)", "Voltage - Supply (Max)"}));
      addField("Operating Temperature", parameterValue(item, {"Operating Temperature"}));
      addField("Mounting Type", parameterValue(item, {"Mounting Type"}));
      addField("DigiKey Programmable", parameterValue(item, {"DigiKey Programmable"}));
      return fields;
    }

    if (hasParameter({"Voltage - Input", "Voltage - Output", "Current - Output", "Output Type", "Voltage - Output (Min/Fixed)"})) {
      addValueAndPackage("Output Voltage",
                         parameterValue(item, {"Voltage - Output", "Voltage - Output (Min/Fixed)", "Voltage - Output (Max)", "Output Voltage"}),
                         package);
      addField("Input Voltage", parameterValue(item, {"Voltage - Input", "Voltage - Input (Min/Max)", "Vin"}));
      addField("Current", parameterValue(item, {"Current - Output", "Output Current", "Current"}));
      addField("Type", parameterValue(item, {"Type", "Output Type"}));
      addField("Operating Temperature", parameterValue(item, {"Operating Temperature"}));
      addField("Mounting Type", parameterValue(item, {"Mounting Type"}));
      return fields;
    }

    addValueAndPackage("Function", parameterValue(item, {"Function", "Type", "Memory Type"}), package);
    addField("Technology", parameterValue(item, {"Technology"}));
    addField("Interface", parameterValue(item, {"Interface", "Memory Interface"}));
    addField("Operating Voltage", parameterValue(item, {"Voltage - Supply", "Voltage - Supply (Min/Max)"}));
    addField("Operating Temperature", parameterValue(item, {"Operating Temperature"}));
    addField("Mounting Type", parameterValue(item, {"Mounting Type"}));
    addField("DigiKey Programmable", parameterValue(item, {"DigiKey Programmable"}));
    return fields;
  }

  if (categoryContains(item, {"inductor", "choke", "coil"})) {
    addValueAndPackage("Inductance", inferredInductanceValue(item), package);
    addField("Current Rating", parameterValue(item, {"Current Rating", "Current Rating (Amps)", "Current"}));
    addField("DC Resistance", parameterValue(item, {"DC Resistance", "DC Resistance (DCR)", "DCR"}));
    addField("Saturation Current", parameterValue(item, {"Saturation Current", "Current - Saturation (Isat)"}));
    addField("Q @ Freq", parameterValue(item, {"Q @ Freq"}));
    addField("Frequency", parameterValue(item, {"Frequency - Self Resonant", "Frequency"}));
    addField("Shielding", parameterValue(item, {"Shielding"}));
    addField("Material", parameterValue(item, {"Material - Core"}));
    return fields;
  }

  const bool discrete = categoryContains(item, {"discrete semiconductor"});
  const bool protection = categoryContains(item, {"circuit protection", "fuse", "tvs", "transient voltage suppressor"}) ||
                          partType == "TVS Diode" ||
                          (discrete && hasParameter({"Voltage - Reverse Standoff (Typ)", "Voltage - Clamping (Max) @ Ipp"}));
  const auto zenerVoltage = parameterValue(item, {"Voltage - Zener (Nom) (Vz)", "Zener Voltage"});
  const bool diode = categoryContains(item, {"diode", "rectifier", "schottky", "zener"}) ||
                     (partType != "Light-Emitting Diode" && partType.find("Diode") != string::npos) ||
                     (discrete && (zenerVoltage || hasParameter({"Diode Type", "Voltage - DC Reverse (Vr) (Max)"})));
  if (diode && !protection) {
    const auto current = parameterValue(item, {"Current - Average Rectified (Io)", "If", "Forward Current"});
    addField("Zener Voltage", zenerVoltage);
    addValueAndPackage("Forward Voltage", parameterValue(item, {"Forward Voltage", "Voltage - Forward (Vf) (Max) @ If", "Vf"}), package);
    addField("Reverse Voltage", parameterValue(item, {"Reverse Voltage", "Voltage - DC Reverse (Vr) (Max)", "Peak Reverse Voltage", "Vr"}));
    addField("Current", current ? current : exactValue("Current"));
    addField("Technology", parameterValue(item, {"Technology", "Diode Type"}));
    addField("Tolerance", parameterValue(item, {"Tolerance"}));
    addField("Power Dissipation", parameterValue(item, {"Power Dissipation", "Power - Max"}));
    addField("Speed", parameterValue(item, {"Speed"}));
    addField("Reverse Recovery Time", parameterValue(item, {"Reverse Recovery Time"}));
    addField("Reverse Leakage", parameterValue(item, {"Current - Reverse Leakage @ Vr"}));
    addField("Surge Current", parameterValue(item, {"Current - Non Rep. Surge 50, 60Hz (Ifsm)", "Ifsm"}));
    addField("Capacitance", parameterValue(item, {"Capacitance @ Vr, F", "Capacitance"}));
    addField("Operating Temperature", parameterValue(item, {"Operating Temperature - Junction", "Operating Temperature"}));
    return fields;
  }

  const bool bipolar = partType.find("BJT") != string::npos || categoryContains(item, {"bipolar", "bjt"}) ||
                       ((discrete || categoryContains(item, {"transistor"})) &&
                        hasParameter({"Voltage - Collector Emitter Breakdown (Max)", "Collector-Emitter Voltage",
                                      "Current - Collector (Ic) (Max)", "Collector Current"}));
  if (bipolar && !protection) {
    addValueAndPackage("Collector-Emitter Voltage", parameterValue(item, {"Voltage - Collector Emitter Breakdown (Max)",
                                                                          "Collector-Emitter Voltage", "Vceo"}), package);
    addField("Collector Current", parameterValue(item, {"Current - Collector (Ic) (Max)", "Collector Current"}));
    addField("Type", parameterValue(item, {"Transistor Type"}));
    addField("DC Current Gain", parameterValue(item, {"DC Current Gain (hFE) (Min) @ Ic, Vce", "Current Gain", "hFE"}));
    addField("Power Dissipation", parameterValue(item, {"Power Dissipation", "Power - Max"}));
    addField("Transition Frequency", parameterValue(item, {"Frequency - Transition", "Frequency"}));
    addField("Operating Temperature", parameterValue(item, {"Operating Temperature"}));
    return fields;
  }

  const bool fet = categoryContains(item, {"mosfet", "fet"}) || partType.find("FET") != string::npos ||
                   ((discrete || categoryContains(item, {"transistor"})) &&
                    hasParameter({"FET Type", "Drain to Source Voltage (Vdss)", "Drain-Source Voltage", "Vdss", "Vds", "Rds On"}));
  if (fet && !protection) {
    addValueAndPackage("Drain-Source Voltage",
                       parameterValue(item, {"Drain-Source Voltage", "Drain to Source Voltage (Vdss)", "Vds", "Vdss"}), package);
    addField("Current", parameterValue(item, {"Continuous Drain Current", "Current - Continuous Drain (Id) @ 25Â°C", "Current", "Id"}));
    addField("RDS On", parameterValue(item, {"Rds On", "Rds On (Max) @ Id, Vgs", "RDS(ON)"}));
    addField("Gate Charge", parameterValue(item, {"Gate Charge", "Gate Charge (Qg) (Max) @ Vgs"}));
    addField("Drive Voltage", parameterValue(item, {"Drive Voltage", "Drive Voltage (Max Rds On, Min Rds On)"}));
    addField("VGS", parameterValue(item, {"Vgs", "Vgs (Max)", "Vgs(th) (Max) @ Id"}));
    addField("Input Capacitance", parameterValue(item, {"Input Capacitance (Ciss) (Max) @ Vds", "Input Capacitance"}));
    addField("Power - Max", parameterValue(item, {"Power - Max"}));
    addField("Technology", parameterValue(item, {"Technology"}));
    return fields;
  }

  if (categoryContains(item, {"connector"})) {
    addValueAndPackage("Pins", parameterValue(item, {"Pins", "Number of Positions", "Pin Count"}), package);
    addField("Connector Type", parameterValue(item, {"Connector Type"}));
    addField("Contact Type", parameterValue(item, {"Contact Type"}));
    addField("Rows", parameterValue(item, {"Rows", "Number of Rows"}));
    addField("Pitch", parameterValue(item, {"Pitch", "Pitch - Mating"}));
    addField("Mounting Type", parameterValue(item, {"Mounting Type"}));
    addField("Termination", parameterValue(item, {"Termination"}));
    addField("Fastening Type", parameterValue(item, {"Fastening Type"}));
    addField("Shrouding", parameterValue(item, {"Shrouding"}));
    return fields;
  }

  if (categoryContains(item, {"regulator", "voltage regulator", "power management"})) {
    addValueAndPackage("Output Voltage", parameterValue(item, {"Output Voltage", "Voltage - Output", "Vout"}), package);
    addField("Input Voltage", parameterValue(item, {"Voltage - Input", "Vin"}));
    addField("Current", parameterValue(item, {"Output Current", "Current - Output", "Iout"}));
    addField("Type", parameterValue(item, {"Type", "Output Type"}));
    return fields;
  }

  if (categoryContains(item, {"crystal", "oscillator", "resonator"})) {
    addValueAndPackage("Frequency", parameterValue(item, {"Frequency"}), package);
    addField("Load Capacitance", parameterValue(item, {"Load Capacitance"}));
    addField("ESR", parameterValue(item, {"ESR", "Equivalent Series Resistance"}));
    addField("Operating Mode", parameterValue(item, {"Operating Mode"}));
    addField("Operating Temperature", parameterValue(item, {"Operating Temperature"}));
    addField("Size / Dimension", parameterValue(item, {"Size / Dimension"}));
    return fields;
  }

  if (categoryContains(item, {"sensor", "temperature sensor", "pressure sensor"})) {
    addValueAndPackage("Type", parameterValue(item, {"Type"}), package);
    addField("Sensor Type", parameterValue(item, {"Sensor Type"}));
    addField("Output", parameterValue(item, {"Output", "Output Type"}));
    addField("Voltage - Supply", parameterValue(item, {"Voltage - Supply"}));
    addField("Resolution", parameterValue(item, {"Resolution"}));
    addField("Accuracy", parameterValue(item, {"Accuracy - Highest (Lowest)"}));
    addField("Operating Temperature", parameterValue(item, {"Operating Temperature"}));
    addField("Features", parameterValue(item, {"Features"}));
    return fields;
  }

  if (protection) {
    addValueAndPackage("Current Rating", parameterValue(item, {"Current Rating (Amps)", "Current Rating", "Current"}), package);
    addField("Voltage AC", parameterValue(item, {"Voltage Rating - AC"}));
    addField("Voltage DC", parameterValue(item, {"Voltage Rating - DC"}));
    addField("Reverse Standoff", parameterValue(item, {"Voltage - Reverse Standoff (Typ)"}));
    addField("Breakdown", parameterValue(item, {"Voltage - Breakdown (Min)"}));
    addField("Clamping", parameterValue(item, {"Voltage - Clamping (Max) @ Ipp"}));
    addField("Peak Pulse Current", parameterValue(item, {"Current - Peak Pulse", "Peak Pulse Current"}));
    addField("Peak Pulse Power", parameterValue(item, {"Power - Peak Pulse", "Peak Pulse Power"}));
    addField("Response Time", parameterValue(item, {"Response Time"}));
    addField("Operating Temperature", parameterValue(item, {"Operating Temperature"}));
    return fields;
  }

  optional<string> primaryValue;
  optional<string> primaryLabel;
  for (const auto& parameter : item.parameters) {
    const auto label = prettyLabel(parameter.name);
    if (normalizeKey(label) == "package") {
      continue;
    }
    if (!primaryValue) {
      primaryLabel = label;
      primaryValue = trim(parameter.value);
      continue;
    }
    addField(label, trim(parameter.value));
  }

  if (primaryValue && !primaryValue->empty()) {
    fields.insert(fields.begin(),
                  DetailField{primaryLabel.value_or("Value") + ": ", *primaryValue, uiLabelColor(), uiTitleColor()});
  } else if (package && !package->empty()) {
    fields.insert(fields.begin(), DetailField{"Package: ", *package, uiLabelColor(), uiTitleColor()});
  }

  return fields;
}

vector<DetailField> stockPreviewFields(const InventoryItem& item, string rack) {
  vector<DetailField> fields;
  const bool rackAssigned = !rack.empty();
  fields.push_back({"Inventatory rack: ", rackAssigned ? rack : "NOT ASSIGNED", uiAccentColor(),
                    rackAssigned ? uiTitleColor() : uiWarnColor()});
  fields.push_back({"Name: ", item.partName, uiInfoColor(), uiTitleColor()});
  fields.push_back({"At a glance: ", partShortDescription(item), uiLabelColor(), uiTitleColor()});
  fields.push_back({"Manufacturer: ", item.manufacturer, uiInfoColor(), uiTitleColor()});
  fields.push_back({"Quantity: ", to_string(item.quantity), uiSuccessColor(), uiTitleColor()});

  const auto electricalFields = electricalFieldsForItem(item);
  fields.insert(fields.end(), electricalFields.begin(), electricalFields.end());
  return fields;
}

vector<DetailField> detailCoreFields(const InventoryItem& item, string rack) {
  const bool rackAssigned = !rack.empty();
  return {
      {"Inventatory rack: ", rackAssigned ? rack : "NOT ASSIGNED", uiAccentColor(),
       rackAssigned ? uiTitleColor() : uiWarnColor()},
      {"Name: ", item.partName, uiInfoColor(), uiTitleColor()},
      {"At a glance: ", partShortDescription(item), uiLabelColor(), uiTitleColor()},
      {"Manufacturer: ", item.manufacturer, uiInfoColor(), uiTitleColor()},
      {"Category: ", displayCategory(item.category), uiLabelColor(), uiTitleColor()},
      {"Quantity: ", to_string(item.quantity), uiSuccessColor(), uiTitleColor()},
      {"Location: ", item.location, uiMutedColor(), uiTitleColor()},
  };
}

ftxui::Element detailFieldLine(const DetailField& field, int width) {
  const int valueWidth = max(0, width - static_cast<int>(displayWidth(field.label)) - 1);
  return ftxui::hbox({
             styledText(field.label, field.labelColor),
             uiHeaderText(ellipsize(field.value, static_cast<size_t>(valueWidth)), field.valueColor),
             ftxui::filler(),
         }) |
         ftxui::size(ftxui::WIDTH, ftxui::EQUAL, width);
}

}  // namespace inventatory
