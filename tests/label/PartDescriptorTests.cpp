// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The short description of a part.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/LabelFixtures.h"
#include "support/TestRegistry.h"

#include "core/inventory/Inventory.h"
#include "core/parts/PartDescriptor.h"
#include "core/text/AsciiText.h"
#include "label_printer/core/LabelPrinter.h"
#include "label_printer/core/LabelPrinterPrivate.h"
#include "ui/shared/AppUiShared.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

size_t zplOccurrences(const string& zpl, const string& needle) {
  size_t count = 0;
  for (auto at = zpl.find(needle); at != string::npos; at = zpl.find(needle, at + needle.size())) ++count;
  return count;
}

void testCategoryHeadersAndPartDescriptors() {
  auto backend = make_unique<MockPrinterBackend>();
  auto* backendPtr = backend.get();
  LabelPrinterService service(std::move(backend));
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  const auto expectHeader = [&](const InventoryItem& candidate, const string& expected) {
    const auto plan = service.buildLabelPlan(candidate);
    if (plan.categoryHeader != expected) {
      cerr << "Expected header '" << expected << "' but got '" << plan.categoryHeader << "' for " << candidate.id
           << '\n';
    }
    assert(plan.categoryHeader == expected);
    // The full name prints when the short one cuts words and the full one fits; otherwise the short one.
    const auto zpl = service.buildZpl(candidate);
    const bool printsFull = !plan.categoryHeaderFull.empty() &&
                            zpl.find("^FR^FD" + toUpper(plan.categoryHeaderFull) + "^FS") != string::npos;
    assert(printsFull || zpl.find("^FR^FD" + toUpper(expected) + "^FS") != string::npos);
    return plan;
  };

  struct DescriptorGoldenCase {
    string id;
    string partName;
    string manufacturer;
    string category;
    vector<Parameter> parameters;
    string notes;
    string expected;
  };

  const vector<DescriptorGoldenCase> descriptorGoldenCases = {
      {"golden-real-ne555",
       "IC OSC SNGL TIMER 100KHZ 8-SOIC",
       "Texas Instruments",
       "Integrated Circuits (ICs)",
       {{"Type", "Surface Mount"},
        {"Count", "-"},
        {"Frequency", "100kHz"},
        {"Voltage - Supply", "4.5V ~ 16V"},
        {"Operating Temperature", "0C ~ 70C"},
        {"Package / Case", "8-SOIC"}},
       "Created from a DigiKey code scan.",
       "Timer IC"},
      {"golden-voltage-ref",
       "Precision voltage reference",
       "Microchip",
       "Integrated Circuits",
       {{"Voltage Reference Type", "Shunt"}, {"Package / Case", "SOT-23"}},
       {},
       "Voltage Ref."},
      {"golden-buck",
       "IC REG BUCK 3.3V 2A TSOT23-6",
       "Monolithic Power",
       "Integrated Circuits",
       {{"Function", "DC-DC converter"}, {"Topology", "Buck"}, {"Package / Case", "TSOT-23-6"}},
       {},
       "Buck Converter"},
      {"golden-boost",
       "Boost converter",
       "Analog Devices",
       "Power Management ICs",
       {{"Function", "DC-DC converter"}, {"Topology", "Boost"}},
       {},
       "Boost Converter"},
      {"golden-buck-boost",
       "Buck-boost converter",
       "Texas Instruments",
       "Power Management ICs",
       {{"Function", "DC-DC converter"}, {"Topology", "Buck-Boost"}},
       {},
       "Buck-Boost Conv."},
      {"golden-ldo",
       "Low dropout linear regulator",
       "Microchip",
       "Voltage Regulators",
       {{"Output Voltage", "3.3V"}, {"Type", "LDO"}},
       {},
       "Linear Regulator"},
      {"golden-charger",
       "Li-ion battery charger",
       "Microchip",
       "Power Management ICs",
       {{"Function", "Battery Charger"}},
       {},
       "Battery Charger"},
      {"golden-load-switch",
       "Power distribution load switch",
       "Texas Instruments",
       "Power Management ICs",
       {{"Function", "Load Switch"}},
       {},
       "Load Switch"},
      {"golden-supervisor",
       "Voltage supervisor reset IC",
       "onsemi",
       "Power Management ICs",
       {{"Type", "Voltage Supervisor"}},
       {},
       "Volt Supervisor"},
      {"golden-protection",
       "ESD protection array",
       "Nexperia",
       "Integrated Circuits",
       {{"Function", "Protection"}, {"Type", "ESD"}},
       {},
       "Protection IC"},
      {"golden-opamp",
       "Dual operational amplifier",
       "Texas Instruments",
       "Linear - Amplifiers",
       {{"Gain Bandwidth", "10MHz"}, {"Slew Rate", "5V/us"}},
       {},
       "OP-AMP"},
      {"golden-comparator",
       "Dual comparator",
       "onsemi",
       "Linear - Comparators",
       {{"Function", "Comparator"}},
       {},
       "Comparator"},
      {"golden-adc",
       "12-bit analog to digital converter",
       "Microchip",
       "Data Acquisition",
       {{"Resolution", "12 bit"}, {"Interface", "SPI"}},
       {},
       "ADC"},
      {"golden-dac",
       "Digital to analog converter",
       "Microchip",
       "Data Acquisition",
       {{"Resolution", "12 bit"}, {"Interface", "I2C"}},
       {},
       "DAC"},
      {"golden-rtc", "Real-time clock IC", "NXP", "Clock/Timing", {{"Interface", "I2C"}}, {}, "RTC"},
      {"golden-clock-gen",
       "Clock generator PLL",
       "Skyworks",
       "Clock/Timing",
       {{"Frequency", "100MHz"}},
       {},
       "Clock Gen."},
      {"golden-memory",
       "Serial EEPROM memory",
       "Microchip",
       "Memory",
       {{"Memory Type", "EEPROM"}, {"Memory Size", "256Kbit"}, {"Memory Interface", "I2C"}},
       {},
       "EEPROM"},
      {"golden-logic-gate",
       "Quad NAND gate",
       "Texas Instruments",
       "Logic",
       {{"Function", "Logic Gate"}},
       {},
       "Logic Gate"},
      {"golden-logic-buffer",
       "Tri-state bus buffer",
       "Nexperia",
       "Logic",
       {{"Function", "Logic Buffer"}},
       {},
       "Logic Buffer"},
      {"golden-level-shifter",
       "Voltage level shifter",
       "Nexperia",
       "Logic",
       {{"Function", "Voltage Translator"}},
       {},
       "Level Shifter"},
      {"golden-transceiver",
       "CAN bus transceiver",
       "Texas Instruments",
       "Interface",
       {{"Interface", "CAN"}},
       {},
       "Transceiver"},
      {"golden-mux",
       "Analog multiplexer demultiplexer",
       "Analog Devices",
       "Interface",
       {{"Function", "Multiplexer"}},
       {},
       "Mux/Demux"},
      {"golden-hbridge",
       "H-bridge motor driver",
       "STMicroelectronics",
       "Integrated Circuits",
       {{"Function", "Motor control"}, {"Output Type", "H-Bridge"}},
       {},
       "H-Bridge"},
      {"golden-motor-driver",
       "Dual motor driver",
       "Texas Instruments",
       "Integrated Circuits",
       {{"Function", "Motor Driver"}, {"Output Type", "Half Bridge"}},
       {},
       "Motor Driver"},
      {"golden-gate-driver",
       "MOSFET gate driver",
       "Microchip",
       "Integrated Circuits",
       {{"Function", "Gate Driver"}},
       {},
       "Gate Driver"},
      {"golden-temp-sensor",
       "Digital temperature sensor",
       "Texas Instruments",
       "Sensors",
       {{"Sensor Type", "Temperature"}, {"Output", "I2C"}},
       {},
       "Temp Sensor"},
      {"golden-pressure-sensor",
       "Board mount pressure sensor",
       "Bosch",
       "Sensors",
       {{"Sensor Type", "Pressure"}, {"Output", "I2C"}},
       {},
       "Pressure Sensor"},
      {"golden-imu",
       "3-axis IMU",
       "TDK InvenSense",
       "Sensors",
       {{"Sensor Type", "3-axis accelerometer / gyroscope"}, {"Output", "I2C"}},
       {},
       "3 Axis IMU"},
      {"golden-current-sensor",
       "Current monitor sensor",
       "Allegro",
       "Sensors",
       {{"Function", "Current Monitor"}, {"Output", "Analog"}},
       {},
       "Current Sensor"},
      {"golden-mcu",
       "STM32G0 microcontroller",
       "STMicroelectronics",
       "MCUs",
       {{"Core Processor", "ARM Cortex-M0+"}, {"Program Memory Size", "128KB"}},
       {},
       "Microcontroller"},
      {"golden-mosfet",
       "N-channel MOSFET",
       "Alpha & Omega",
       "MOSFETs",
       {{"FET Type", "N-Channel"}, {"Drain-Source Voltage", "30V"}, {"Rds On", "12mOhm"}},
       {},
       "N-MOSFET"},
      {"golden-bjt",
       "NPN transistor",
       "onsemi",
       "Transistors",
       {{"Transistor Type", "NPN"}, {"Collector Current", "600mA"}},
       {},
       "BJT NPN"},
      {"golden-tvs",
       "ESD TVS diode",
       "Littelfuse",
       "Transient Voltage Suppressors",
       {{"Voltage - Reverse Standoff (Typ)", "16V"}},
       {},
       "TVS Diode"},
      {"golden-schottky",
       "Schottky rectifier diode",
       "Diodes Inc.",
       "Schottky Diodes",
       {{"Forward Voltage", "0.38V"}, {"Reverse Voltage", "40V"}},
       {},
       "Schottky Diode"},
      {"golden-connector",
       "Board header connector",
       "Harwin",
       "Connectors",
       {{"Number of Positions", "8"}, {"Connector Type", "Header"}},
       {},
       "Connector"},
      {"golden-resistor",
       "RES 10K OHM 1% 0603",
       "Yageo",
       "Resistors",
       {{"Resistance", "10k Ohm"}, {"Tolerance", "1%"}},
       {},
       "Resistor"},
      {"golden-capacitor",
       "CAP CER 1UF 16V X7R 0603",
       "Murata",
       "Capacitors",
       {{"Capacitance", "1uF"}, {"Voltage - Rated", "16V"}},
       {},
       "Capacitor"},
      {"golden-inductor",
       "FIXED IND 4.7UH 3.7A",
       "Sumida",
       "Inductors",
       {{"Inductance", "4.7uH"}, {"Current Rating", "3.7A"}},
       {},
       "Inductor"},
      {"golden-crystal",
       "16MHz crystal",
       "Abracon",
       "Crystals",
       {{"Frequency", "16MHz"}, {"Load Capacitance", "18pF"}},
       {},
       "Crystal"},
  };

  for (const auto& golden : descriptorGoldenCases) {
    InventoryItem candidate;
    candidate.id = golden.id;
    candidate.partName = golden.partName;
    candidate.manufacturer = golden.manufacturer;
    candidate.category = golden.category;
    candidate.parameters = golden.parameters;
    candidate.notes = golden.notes;
    expectHeader(candidate, golden.expected);
    assert(partShortDescription(candidate) == golden.expected);
  }

  const auto vendorFixture = [&](const string& provider, const string& category, const string& title,
                                 vector<Parameter> parameters, const string& purpose, const string& print,
                                 PartLabelSource source) {
    InventoryItem candidate;
    candidate.vendorMetadata.provider = provider;
    candidate.vendorMetadata.categoryPath = {category};
    candidate.vendorMetadata.title = title;
    candidate.vendorMetadata.parameters = std::move(parameters);
    const auto descriptor = describePart(candidate);
    if (descriptor.purposeLabel != purpose || descriptor.printLabel != print || descriptor.source != source) {
      cerr << "Descriptor mismatch for category '" << category << "': expected '" << purpose << "' / '" << print
           << "', got '" << descriptor.purposeLabel << "' / '" << descriptor.printLabel << "'\n";
    }
    assert(descriptor.purposeLabel == purpose);
    assert(descriptor.printLabel == print);
    assert(descriptor.source == source);
  };

  // Each vendor supplies the same metadata contract, so categories are checked offline.
  vendorFixture("digikey", "Fuses", "Fuse with ADC monitoring", {{"Resolution", "12 bit"}}, "Fuse", "Fuse",
                PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Circuit Protection - Fuses", "FUSE GLASS 1A 250VAC", {}, "Fuse", "Fuse",
                PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Inductors, Coils, Chokes - Fixed Inductors", "FIXED IND 4.7UH", {}, "Fixed Inductor",
                "Fixed Inductor", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Diodes - Rectifiers - Single", "DIODE SCHOTTKY 40V", {}, "Schottky Diode", "Schottky Diode",
                PartLabelSource::VendorCategory);
  vendorFixture("mouser", "Data Acquisition", "12-bit analog-to-digital converter", {{"Resolution", "12 bit"}},
                "Analog-to-Digital Converter", "ADC", PartLabelSource::VendorRule);
  vendorFixture("tme", "Memory", "EEPROM timing controller", {{"Function", "Timer"}}, "EEPROM", "EEPROM",
                PartLabelSource::VendorRule);
  vendorFixture("digikey", "Clock/Timing", "Single timer oscillator", {}, "Timer IC", "Timer IC",
                PartLabelSource::VendorRule);
  vendorFixture("mouser", "Voltage Regulators", "LDO regulator", {{"Type", "LDO"}}, "Linear Voltage Regulator",
                "Linear Regulator", PartLabelSource::VendorRule);
  vendorFixture("tme", "Connectors", "Header", {{"Number of Positions", "8"}}, "Connector", "Connector",
                PartLabelSource::VendorCategory);

  // Keep the concrete subtype of a DigiKey discrete leaf, not the generic semiconductor family.
  vendorFixture("digikey", "Transistors - Bipolar (BJT) - Single", "TRANS NPN 40V 0.2A SOT-23",
                {{"Transistor Type", "NPN"}}, "NPN BJT Transistor", "BJT NPN", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Transistors - FETs, MOSFETs - Single", "MOSFET P-CH 30V 4A SOT-23",
                {{"FET Type", "P-Channel"}}, "P-Channel MOSFET", "P-MOSFET", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Diodes - Zener - Single", "DIODE ZENER 5.1V 500MW SOD-123", {{"Diode Type", "Zener"}},
                "Zener Diode", "Zener Diode", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Diodes - TVS - Single", "TVS DIODE 24VWM 38.9VC SMA", {{"Type", "Zener"}}, "TVS Diode",
                "TVS Diode", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Discrete Semiconductor Products", "DIODE SCHOTTKY 40V 3A DO214AC",
                {{"Technology", "Schottky"}}, "Schottky Diode", "Schottky Diode", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Discrete Semiconductor Products", "TRANS PNP 40V 0.6A SOT23-3", {}, "PNP BJT Transistor",
                "BJT PNP", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Thyristors - TRIACs", "TRIAC 600V 4A TO-220", {}, "TRIAC", "TRIAC",
                PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Capacitors - Ceramic Capacitors", "CAP CER 1UF 16V X7R 0603", {}, "Ceramic Capacitor",
                "Ceramic Cap", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Switches - Tactile Switches", "SWITCH TACTILE SPST-NO 0.05A 12V", {}, "Tactile Switch",
                "Tactile Switch", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Connectors, Interconnects - USB, DVI, HDMI Connectors", "CONN USB TYPE-C", {},
                "USB Connector", "USB Connector", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Power Supplies - Board Mount - AC DC Converters", "AC/DC CONVERTER 5V 5W", {},
                "AC-DC Converter", "AC-DC Converter", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Integrated Circuits (ICs)", "IC REG BUCK 3.3V 2A TSOT23-6", {{"Topology", "Buck"}},
                "Buck Converter", "Buck Converter", PartLabelSource::VendorRule);
  vendorFixture("digikey", "Integrated Circuits (ICs)", "IC EEPROM 32KBIT I2C 8SOIC", {{"Memory Type", "EEPROM"}},
                "EEPROM", "EEPROM", PartLabelSource::VendorRule);
  vendorFixture("digikey", "Integrated Circuits (ICs)", "IC USB TO UART BRIDGE SSOP-28", {{"Function", "USB to UART"}},
                "USB-UART Bridge", "USB-UART Bridge", PartLabelSource::VendorRule);
  vendorFixture("digikey", "Logic", "IC 8-BIT SHIFT REGISTER SOIC-16", {{"Function", "Shift Register"}},
                "Shift Register", "Shift Register", PartLabelSource::VendorRule);
  vendorFixture("digikey", "Clock/Timing", "IC RTC I2C 8SOIC", {{"Function", "Real Time Clock"}}, "Real-Time Clock",
                "RTC", PartLabelSource::VendorRule);

  // Categories, not loose words in the title, decide the printed type.
  vendorFixture("digikey", "Switches - Tactile Switches", "TACTILE SWITCH", {}, "Tactile Switch", "Tactile Switch",
                PartLabelSource::VendorCategory);
  vendorFixture("mouser", "Pushbutton Switches", "Illuminated pushbutton", {}, "Pushbutton Switch", "Pushbutton",
                PartLabelSource::VendorCategory);
  vendorFixture("tme", "Diodes - Zener Diodes", "Zener diode 5.1V", {}, "Zener Diode", "Zener Diode",
                PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Circuit Protection - Varistors, MOVs", "MOV 275VAC", {}, "Varistor", "Varistor",
                PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Resistors - Chip Resistor - Surface Mount", "RES 10K", {}, "Surface-Mount Resistor",
                "SMD Resistor", PartLabelSource::VendorCategory);
  vendorFixture("mouser", "Capacitors - Ceramic Capacitors", "CAP CER 1UF", {}, "Ceramic Capacitor", "Ceramic Cap",
                PartLabelSource::VendorCategory);
  vendorFixture("tme", "Inductors, Coils, Chokes - Ferrite Beads and Chips", "FERRITE BEAD", {}, "Ferrite Bead",
                "Ferrite Bead", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Connectors, Interconnects - USB, DVI, HDMI Connectors", "USB TYPE-C", {}, "USB Connector",
                "USB Connector", PartLabelSource::VendorCategory);
  vendorFixture("mouser", "Optocouplers", "Phototransistor output", {}, "Optocoupler", "Optocoupler",
                PartLabelSource::VendorCategory);
  vendorFixture("tme", "Relays - Signal Relays", "SIGNAL RELAY", {}, "Signal Relay", "Signal Relay",
                PartLabelSource::VendorCategory);
  vendorFixture("digikey", "Sensors, Transducers - Temperature Sensors - Analog and Digital Output", "I2C SENSOR", {},
                "Temperature Sensor", "Temp Sensor", PartLabelSource::VendorCategory);
  vendorFixture("mouser", "Power Supplies - Board Mount - DC DC Converters", "DC/DC MODULE", {}, "DC-DC Converter",
                "DC-DC Converter", PartLabelSource::VendorCategory);
  vendorFixture("tme", "PMIC - Voltage Regulators - DC DC Switching Regulators", "BUCK REGULATOR", {},
                "Switching Regulator", "Switch Regulator", PartLabelSource::VendorCategory);
  vendorFixture("digikey", "RF and Wireless - RF Transceiver Modules and Modems", "WIRELESS MODULE", {}, "RF Module",
                "RF Module", PartLabelSource::VendorCategory);
  vendorFixture("mouser", "Development Boards, Kits, Programmers", "EVALUATION BOARD", {}, "Development Board",
                "Dev Board", PartLabelSource::VendorCategory);

  InventoryItem genericConverter;
  genericConverter.vendorMetadata.provider = "digikey";
  genericConverter.vendorMetadata.categoryPath = {"Data Acquisition"};
  genericConverter.vendorMetadata.parameters = {{"Resolution", "12 bit"}};
  assert(describePart(genericConverter).printLabel == "Data Converter");

  InventoryItem overrideItem;
  overrideItem.labelOverride = "Workshop custom fuse";
  const auto overridden = describePart(overrideItem);
  assert(overridden.purposeLabel == "Workshop custom fuse");
  assert(overridden.printLabel == "Workshop custom fuse");
  assert(overridden.source == PartLabelSource::ManualOverride);

  const auto check = service.probeConfiguredPrinter();
  assert(check.ok);

  InventoryItem item;
  item.id = "res-0603-10k";
  item.partName = "10k resistor";
  item.manufacturer = "Yageo";
  item.category = "Resistors";
  item.quantity = 100;
  item.reorderThreshold = 20;
  item.lastUpdated = 1710000000;
  item.createdAt = 1710000000;
  item.inventatoryId = "Inventatory:R-00123";
  item.machineCode = "0002";
  item.sku = "RC0603FR-0710KL";
  item.digikeyPartNumber = "311-10.0KHRCT-ND";
  item.parameters = {{"Resistance", "10k Ohm"}, {"Tolerance", "1%"}, {"Power Dissipation", "0.125W"}};

  const auto plan = service.buildLabelPlan(item);
  assert(plan.categoryHeader == "Resistor");
  assert(plan.mainIsMeasuredValue);
  assert(plan.mainValue == u8"10k\u03A9");
  assert(plan.mainTolerance == "1%");
  assert(plan.packageLine.empty());
  assert(plan.manufacturerLine == "Yageo");
  assert(plan.parameters.size() == 1);
  assert(labelTile(plan, "POWER") == "125mW");
  assert(labelTile(plan, "RESISTANCE").empty());
  assert(plan.inventatoryId == "Inventatory:R-00123");
  assert(plan.scannerHint == "R-0002");
  assert(plan.barcodeHint == "0002");
  const auto zpl = service.buildZpl(item);
  assert(!zpl.empty());
  assert(zpl.find("10kOhms") == string::npos);
  assert(zpl.find("Tol ") == string::npos);
  assert(zpl.find("Tempco") == string::npos);
  assert(zpl.find("^FO13,5^A0N,16,16^FR^FDRESISTOR^FS") != string::npos);
  // Number, smaller unit and tolerance share one baseline, centred between header and package.
  assert(zpl.find("^FO30,34^A0N,46,46^FD10k^FS") != string::npos);
  assert(zpl.find(u8"^FD\u03A9^FS") != string::npos);
  assert(zpl.find("^A0N,18,18^FD1%^FS") != string::npos);
  assert(zpl.find("^FDPOWER^FS") != string::npos);
  assert(zpl.find("^FD125mW^FS") != string::npos);
  assert(zpl.find("^FDYageo^FS") != string::npos);
  assert(zpl.find("^FO180,18^BQN,2,3^FDLA,0002^FS") != string::npos);
  // The short ID sits under the QR code for manual lookup, centred on its 63-dot symbol.
  assert(zpl.find("^FO188,94^A0N,14,14^FDR-0002^FS") != string::npos);
  // Header bar starts at y 0 (prints land ~10 dots low) and carries the 5 x 5 logo.
  assert(zpl.find("^FO7,0^GB236,22,22,B,4^FS") != string::npos);
  assert(zplOccurrences(zpl, "^GB3,3,3^FS") == 10);
  assert(zpl.find("^FO224,4^FR^GB3,3,3^FS") != string::npos);
  assert(zpl.find("^FO236,10^FR^GB3,3,3^FS") != string::npos);
  // Without a rack slot the pen field is the only slot area.
  assert(zpl.find("^FDSLOT^FS") != string::npos);
  assert(zpl.find("^FDNEW SLOT^FS") == string::npos);
  assert(zpl.find("^FO180,111^GB63,23,2,B,3^FS") == string::npos);
  // The caption moves up into the chip's place and the pen field grows to fill it.
  assert(zpl.find("^FO180,111^A0N,11,11^FDSLOT^FS") != string::npos);
  assert(zpl.find("^FO180,123^GB7,2,2^FS") != string::npos);
  const auto rackPlan = service.buildLabelPlan(item, "R3-E3");
  assert(rackPlan.rackLocation == "R3-E3");
  assert(rackPlan.rackCode == "R3");
  assert(rackPlan.rackCell == "E3");
  const auto rackZpl = service.buildZpl(item, "R3-E3");
  assert(rackZpl.find("^FO180,111^GB63,23,2,B,3^FS") != string::npos);
  assert(rackZpl.find("^FO180,111^GB40,23,23,B,3^FS") != string::npos);
  assert(rackZpl.find("^FO190,116^A0N,17,17^FR^FDR3^FS") != string::npos);
  assert(rackZpl.find("^FO221,115^A0N,19,19^FDE3^FS") != string::npos);
  assert(rackZpl.find("^FDNEW SLOT^FS") != string::npos);
  // The pen field is plain corner brackets: no tick marks at the rack/cell split.
  assert(rackZpl.find("^GB1,5,1^FS") == string::npos);
  assert(zplOccurrences(rackZpl, "^GB7,2,2^FS") == 4);
  assert(zplOccurrences(rackZpl, "^GB2,7,2^FS") == 4);
  // Three-digit racks stay inside the black half of the slot chip.
  const auto wideRackPlan = service.buildLabelPlan(item, "R123-b2");
  assert(wideRackPlan.rackCode == "R123");
  assert(wideRackPlan.rackCell == "B2");
  const auto wideRackZpl = service.buildZpl(item, "R123-b2");
  const auto wideRackField = wideRackZpl.find("^FR^FDR123^FS");
  assert(wideRackField != string::npos);
  const auto wideRackFont = wideRackZpl.rfind("^A0N,", wideRackField);
  const auto wideRackSize = stoi(wideRackZpl.substr(wideRackFont + 5));
  assert(wideRackSize >= 13);
  assert(wideRackSize <= 17);
  assert(estimateFont0Width("R123", wideRackSize) <= 35);
  assert(wideRackZpl.find("^FDB2^FS") != string::npos);
  assert(zpl.find("^BC") == string::npos);

  string error;
  assert(service.printItemLabel(item, &error));
  assert(error.empty());
  assert(backendPtr->lastPrinterName_ == "ZDesigner LP 2824 Plus (ZPL)");
  assert(backendPtr->lastJobName_.find("Inventatory Label") == 0);
  assert(backendPtr->lastZpl_.find("^FDLA,0002^FS") != string::npos);
  const auto wireZpl = service.buildWireLabelZpl("12V");
  assert(wireZpl.find("^A0N,68,58^FB236,1,0,C^FD12V^FS") != string::npos);
  assert(wireZpl.find("^FO10,112^A0N,68,58^FB236,1,0,C^FD12V^FS") != string::npos);
  const auto longWireZpl = service.buildWireLabelZpl("CONTROL SIGNAL +5V");
  assert(longWireZpl.find("^A0N,28,16^FB236,1,0,C^FDCONTROL SIGNAL +5V^FS") != string::npos);
  assert(longWireZpl.find("^FO10,112^A0N,28,16^FB236,1,0,C^FDCONTROL SIGNAL +5V^FS") != string::npos);
  assert(service.printWireLabel("GND", &error));
  assert(backendPtr->lastJobName_ == "Inventatory Wire Label");

  InventatoryRack resistorRack;
  resistorRack.id = "rack-res-1";
  resistorRack.code = "R1";
  resistorRack.componentType = "resistors";
  const auto rackLabelPlan = service.buildRackLabelPlan(resistorRack);
  assert(rackLabelPlan.categoryText == "RESISTORS");
  assert(rackLabelPlan.shortCategoryText.empty());
  assert(rackLabelPlan.rackNumber == "01");
  assert(rackLabelPlan.symbolKey == "resistor");
  const auto rackLabelZpl = service.buildRackLabelZpl(resistorRack);
  assert(rackLabelZpl.find("^FDINVENTATORY RACK^FS") != string::npos);
  assert(rackLabelZpl.find("^FDRESISTORS^FS") != string::npos);
  assert(rackLabelZpl.find("^FD01^FS") != string::npos);
  assert(rackLabelZpl.find("^FDRACK^FS") != string::npos);
  // The title starts at the left of the header bar and the brand mark sits at its right end.
  assert(rackLabelZpl.find("^FO7,0^GB236,22,22,B,4^FS") != string::npos);
  assert(rackLabelZpl.find("^FO224,4^FR^GB3,3,3^FS") != string::npos);
  assert(rackLabelZpl.find("^FO13,5^A0N,16,16^FR^FDINVENTATORY RACK^FS") != string::npos);
  // No horizontal division line between the symbol and the type name.
  assert(rackLabelZpl.find("^GB120,1,1^FS") == string::npos);
  // The IEC resistor is a 120 x 34 dot graphic, the ANSI zigzag 120 x 42.
  assert(rackLabelZpl.find("^GFA,510,510,15,") != string::npos);
  const auto usResistorZpl = service.buildRackLabelZpl(resistorRack, SymbolStandard::Us);
  assert(usResistorZpl.find("^GFA,630,630,15,") != string::npos);
  assert(usResistorZpl != rackLabelZpl);

  // Only the resistor and the fuse differ between the standards.
  const auto sameInBothStandards = [&](const string& type) {
    InventatoryRack rack;
    rack.code = "R5";
    rack.componentType = type;
    return service.buildRackLabelZpl(rack, SymbolStandard::Eu) == service.buildRackLabelZpl(rack, SymbolStandard::Us);
  };
  for (const auto* type : {"Capacitors", "Inductors", "Diodes", "Indicators", "Transistors", "Integrated Circuits",
                           "Timing", "Connectors", "smd widgets"}) {
    assert(sameInBothStandards(type));
  }
  assert(!sameInBothStandards("Fuses"));
  assert(!sameInBothStandards("resistor"));

  InventatoryRack customRack;
  customRack.id = "rack-custom-1";
  customRack.code = "R12";
  customRack.componentType = "smd widgets";
  const auto customRackPlan = service.buildRackLabelPlan(customRack);
  assert(customRackPlan.categoryText == "SMD WIDGETS");
  assert(customRackPlan.rackNumber == "12");
  assert(customRackPlan.symbolKey == "grid");
  const auto customRackZpl = service.buildRackLabelZpl(customRack);
  // A custom type has no electrical symbol: it gets the 5 x 5 grid, and its name splits.
  assert(customRackZpl.find("^GFA,594,594,9,") != string::npos);
  assert(customRackZpl.find("^FDSMD^FS") != string::npos);
  assert(customRackZpl.find("^FDWIDGETS^FS") != string::npos);

  // A container is found by its name, so the name is the label. It used to come out as "B...".
  InventatoryRack box;
  box.id = "box";
  box.code = "Blue box";
  const auto boxZpl = service.buildRackLabelZpl(box);
  assert(boxZpl.find("^FDBlue box^FS") != string::npos || boxZpl.find("^FDbox^FS") != string::npos);
  assert(boxZpl.find("...") == string::npos);
  assert(boxZpl.find("RACK") == string::npos);
  box.code = "Second drawer under the bench";
  box.componentType = "Connectors";
  const auto longBoxZpl = service.buildRackLabelZpl(box);
  assert(longBoxZpl.find("...") == string::npos);
  assert(longBoxZpl.find("bench^FS") != string::npos);
  assert(longBoxZpl.find("^FDCONNECTORS^FS") != string::npos);
  box.code = "MOSFETS AND TRANSISTORS THROUGH HOLE";  // Boxes with long names often differ only at the end.
  const auto longestBoxZpl = service.buildRackLabelZpl(box);
  assert(longestBoxZpl.find("...") == string::npos);
  assert(longestBoxZpl.find("THROUGH HOLE^FS") != string::npos);

  // The full name is used while it fits; otherwise the short form.
  InventatoryRack longRack;
  longRack.id = "rack-long-1";
  longRack.code = "R13";
  longRack.componentType = "integrated circuits";
  const auto longRackPlan = service.buildRackLabelPlan(longRack);
  assert(longRackPlan.categoryText == "INTEGRATED CIRCUITS");
  assert(longRackPlan.shortCategoryText == "ICs");
  const auto longRackZpl = service.buildRackLabelZpl(longRack);
  assert(longRackZpl.find("^FDICs^FS") != string::npos);
  assert(longRackZpl.find("INTEGRATED") == string::npos);
  const auto rackNameSize = [&](const string& type, const string& text) {
    InventatoryRack rack;
    rack.code = "R2";
    rack.componentType = type;
    const auto zpl = service.buildRackLabelZpl(rack);
    const auto field = zpl.find("^FD" + text + "^FS");
    assert(field != string::npos);
    return stoi(zpl.substr(zpl.rfind("^A0N,", field) + 5));
  };
  assert(rackNameSize("Indicators", "INDICATORS") >= 22);
  assert(rackNameSize("Capacitors", "CAPACITORS") >= 22);
  assert(rackNameSize("Timing", "TIMING") >= 22);
  InventatoryRack ledRack;
  ledRack.code = "R5";
  ledRack.componentType = "LEDs";
  assert(service.buildRackLabelPlan(ledRack).symbolKey == "led");

  // Every symbol is centred in the space between the header bar and the type name.
  for (const auto& [type, nameText] : vector<pair<string, string>>{{"Transistors", "TRANSISTORS"},
                                                                   {"Resistors", "RESISTORS"},
                                                                   {"Integrated Circuits", "ICs"},
                                                                   {"Fuses", "FUSES"}}) {
    InventatoryRack rack;
    rack.code = "R4";
    rack.componentType = type;
    for (const auto standard : {SymbolStandard::Eu, SymbolStandard::Us}) {
      const auto zpl = service.buildRackLabelZpl(rack, standard);
      const auto graphic = zpl.find("^GFA,");
      const auto origin = zpl.rfind("^FO", graphic);
      const auto symbolY = stoi(zpl.substr(zpl.find(',', origin) + 1));
      const auto bytes = stoi(zpl.substr(graphic + 5));
      const auto bytesPerRow = stoi(zpl.substr(zpl.find(',', zpl.find(',', graphic + 5) + 1) + 1));
      const auto nameField = zpl.find("^FD" + nameText + "^FS");
      assert(nameField != string::npos);
      const auto nameOrigin = zpl.rfind("^FO", nameField);
      const auto nameY = stoi(zpl.substr(zpl.find(',', nameOrigin) + 1));
      const auto rows = bytes / bytesPerRow;
      const auto symbolCenter = symbolY + rows / 2.0;
      assert(abs(symbolCenter - (22 + nameY) / 2.0) <= 1.0);
    }
  }

  // Three-digit racks step down but never below 48 dots, and nothing leaves the safe area.
  InventatoryRack wideRack;
  wideRack.code = "R128";
  wideRack.componentType = "Transistors";
  const auto wideRackLabelZpl = service.buildRackLabelZpl(wideRack);
  const auto wideRackNumberField = wideRackLabelZpl.find("^FD128^FS");
  assert(wideRackNumberField != string::npos);
  const auto wideRackNumberSize = stoi(
      wideRackLabelZpl.substr(wideRackLabelZpl.rfind("^A0N,", wideRackNumberField) + 5));
  assert(wideRackNumberSize >= 48);
  assert(wideRackNumberSize < 88);
  assert(estimateFont0Width("128", wideRackNumberSize) <= 90);
  for (const auto* type :
       {"Resistors", "Capacitors", "Inductors", "Diodes", "Indicators", "Transistors", "Integrated Circuits", "Timing",
        "Fuses", "Connectors", "smd widgets", "Very long custom rack type name"}) {
    for (const auto standard : {SymbolStandard::Eu, SymbolStandard::Us}) {
      InventatoryRack rack;
      rack.code = "R99";
      rack.componentType = type;
      const auto zpl = service.buildRackLabelZpl(rack, standard);
      for (auto at = zpl.find("^FO"); at != string::npos; at = zpl.find("^FO", at + 3)) {
        const auto comma = zpl.find(',', at);
        const auto fieldX = stoi(zpl.substr(at + 3));
        const auto fieldY = stoi(zpl.substr(comma + 1));
        const auto end = zpl.find("^FS", at);
        const auto field = zpl.substr(at, end - at);
        assert(fieldX >= 7);
        if (const auto graphic = field.find("^GFA,"); graphic != string::npos) {
          const auto bytesPerRow = stoi(field.substr(field.find(',', field.find(',', graphic + 5) + 1) + 1));
          const auto bytes = stoi(field.substr(graphic + 5));
          assert(fieldX + bytesPerRow * 8 <= 243);
          assert(fieldY + bytes / bytesPerRow <= 179);
        } else if (const auto box = field.find("^GB"); box != string::npos) {
          const auto width = stoi(field.substr(box + 3));
          const auto height = stoi(field.substr(field.find(',', box) + 1));
          assert(fieldX + width <= 243);
          assert(fieldY + height <= 179);
        } else if (const auto font = field.find("^A0N,"); font != string::npos) {
          const auto size = stoi(field.substr(font + 5));
          const auto text = field.substr(field.find("^FD") + 3);
          assert(fieldX + estimateFont0Width(text, size) <= 243);
          assert(fieldY + size <= 179 + 4);
        }
      }
    }
  }

  // Symbol lookup follows the rack allocator's singular and plural spellings.
  assert(rackSymbolKey("Resistor") == "resistor");
  assert(rackSymbolKey("  RESISTORS ") == "resistor");
  assert(rackSymbolKey("Integrated Circuits") == "ic");
  assert(rackSymbolKey("ICs") == "ic");
  assert(rackSymbolKey("Timing") == "crystal");
  assert(rackSymbolKey("Crystals") == "crystal");
  assert(rackSymbolKey("Indicators") == "led");
  assert(rackSymbolKey("Fuses") == "fuse");
  assert(rackSymbolKey("") == "grid");
  assert(rackSymbolKey("Widgets") == "grid");
  for (size_t index = 0; index < kRackSymbolSetCount; ++index) {
    for (const auto* bitmap : {kRackSymbolSets[index].eu, kRackSymbolSets[index].us}) {
      assert(bitmap != nullptr);
      assert(bitmap->width > 0);
      assert(bitmap->width <= 120);
      assert(bitmap->height > 0);
      assert(bitmap->height <= 80);
      assert(bitmap->bytesPerRow == (bitmap->width + 7) / 8);
      bool anyBlack = false;
      for (int byte = 0; byte < bitmap->bytesPerRow * bitmap->height; ++byte)
        anyBlack = anyBlack || bitmap->data[byte] != 0;
      assert(anyBlack);
    }
  }
  // The connector's pin array is centred in its outline; the transistor is centred on its circle
  // rather than on a bounding box that also holds the long base lead.
  const auto symbolBitmap = [&](const string& key) -> const RackSymbolBitmap& {
    for (size_t index = 0; index < kRackSymbolSetCount; ++index) {
      if (key == kRackSymbolSets[index].key) return *kRackSymbolSets[index].eu;
    }
    assert(false);
    return *kRackSymbolSets[0].eu;
  };
  const auto mirrorMismatch = [](const RackSymbolBitmap& bitmap) {
    const auto black = [&](int x, int y) { return (bitmap.data[y * bitmap.bytesPerRow + x / 8] >> (7 - x % 8)) & 1; };
    int mismatched = 0;
    int total = 0;
    for (int y = 0; y < bitmap.height; ++y) {
      for (int x = 0; x < bitmap.width / 2; ++x) {
        total += 1;
        mismatched += black(x, y) != black(bitmap.width - 1 - x, y) ? 1 : 0;
      }
    }
    return 100.0 * mismatched / total;
  };
  assert(mirrorMismatch(symbolBitmap("connector")) < 4.0);
  assert(mirrorMismatch(symbolBitmap("grid")) < 4.0);
  assert(abs(symbolBitmap("transistor").width - symbolBitmap("transistor").height) <= 1);

  SymbolStandard parsedStandard = SymbolStandard::Us;
  assert(parseSymbolStandard(" EU ", parsedStandard));
  assert(parsedStandard == SymbolStandard::Eu);
  assert(parseSymbolStandard("us", parsedStandard));
  assert(parsedStandard == SymbolStandard::Us);
  assert(!parseSymbolStandard("iso", parsedStandard));
  assert(parsedStandard == SymbolStandard::Us);

  error.clear();
  assert(service.printRackLabel(resistorRack, &error));
  assert(error.empty());
  assert(backendPtr->lastJobName_ == "Inventatory Rack R1");
  assert(backendPtr->lastZpl_.find("^FD01^FS") != string::npos);
  assert(backendPtr->lastZpl_.find("^GFA,510,510,15,") != string::npos);
  assert(service.printRackLabel(resistorRack, &error, SymbolStandard::Us));
  assert(backendPtr->lastZpl_.find("^GFA,630,630,15,") != string::npos);

  InventoryItem tvsDiode;
  tvsDiode.id = "tvs-1";
  tvsDiode.partName = "ESD clamp";
  tvsDiode.manufacturer = "Littelfuse";
  tvsDiode.category = "Transient Voltage Suppressors";
  tvsDiode.parameters = {{"Voltage - Reverse Standoff (Typ)", "16V"},
                         {"Voltage - Clamping (Max) @ Ipp", "26V"},
                         {"Current - Peak Pulse (10/1000Âµs)", "23.1A"},
                         {"Power - Peak Pulse", "600W"}};
  const auto tvsPlan = service.buildLabelPlan(tvsDiode);
  assert(tvsPlan.categoryHeader == "TVS Diode");
  assert(tvsPlan.parameters.size() == 4);
  assert(tvsPlan.parameters[0].caption == "STANDOFF V.");
  assert(tvsPlan.parameters[0].value == "16V");
  assert(tvsPlan.parameters[1].caption == "CLAMP VOLTAGE");
  assert(tvsPlan.parameters[1].value == "26V");
  assert(tvsPlan.parameters[2].caption == "PEAK PULSE I");
  assert(tvsPlan.parameters[2].value == "23.1A");
  assert(labelTile(tvsPlan, "PEAK PULSE P.") == "600W");
  const auto tvsZpl = service.buildZpl(tvsDiode);
  assert(tvsZpl.find("^FR^FDTVS DIODE^FS") != string::npos);
  assert(tvsZpl.find("^FDSTANDOFF V.^FS") != string::npos);
  assert(tvsZpl.find("^FO7,123^A0N,22,22^FD16V^FS") != string::npos);
  assert(tvsZpl.find("^FDCLAMP VOLTAGE^FS") != string::npos);
  assert(tvsZpl.find("^FDPEAK PULSE I^FS") != string::npos);
  assert(tvsZpl.find("^FD23.1A^FS") != string::npos);
  assert(tvsZpl.find("^FDPEAK PULSE P.^FS") != string::npos);
  assert(tvsZpl.find("^FO88,112^GB1,72,1^FS") != string::npos);

  InventoryItem circuitProtectionTvs;
  circuitProtectionTvs.partName = "SURGE SUPPRESSOR 24V";
  circuitProtectionTvs.category = "Circuit Protection";
  circuitProtectionTvs.parameters = {{"Technology", "TVS"}};
  assert(service.buildLabelPlan(circuitProtectionTvs).categoryHeader == "TVS Diode");

  InventoryItem protectionIc;
  protectionIc.id = "prot-ic-1";
  protectionIc.partName = "ESD protection array";
  protectionIc.manufacturer = "Nexperia";
  protectionIc.category = "Integrated Circuits";
  protectionIc.parameters = {{"Function", "Protection"}, {"Type", "ESD"}};
  const auto protectionPlan = service.buildLabelPlan(protectionIc);
  assert(protectionPlan.categoryHeader == "Protection IC");
  assert(service.buildZpl(protectionIc).find("^FR^FDPROTECTION IC^FS") != string::npos);

  {
    InventoryItem buckIc;
    buckIc.id = "buck-ic-1";
    buckIc.partName = "Synchronous buck converter";
    buckIc.manufacturer = "Texas Instruments";
    buckIc.category = "Integrated Circuits";
    buckIc.notes = "Integrated circuit with diode clamp and switching regulator topology from a wide input rail.";
    buckIc.parameters = {{"Function", "DC-DC converter"}, {"Topology", "Buck"}, {"Package / Case", "QFN-16"}};
    const auto buckPlan = expectHeader(buckIc, "Buck Converter");
    assert(buckPlan.mainValue == "Synchronous buck converter");
  }

  {
    InventoryItem boostIc;
    boostIc.id = "boost-ic-1";
    boostIc.partName = "Boost converter";
    boostIc.manufacturer = "Analog Devices";
    boostIc.category = "Integrated Circuits";
    boostIc.parameters = {{"Function", "DC-DC converter"}, {"Topology", "Boost"}, {"Package / Case", "QFN-20"}};
    expectHeader(boostIc, "Boost Converter");
  }

  {
    InventoryItem buckBoostIc;
    buckBoostIc.id = "buck-boost-ic-1";
    buckBoostIc.partName = "Buck-boost converter";
    buckBoostIc.manufacturer = "Texas Instruments";
    buckBoostIc.category = "Integrated Circuits";
    buckBoostIc.parameters = {{"Function", "DC-DC converter"},
                              {"Topology", "Buck-Boost"},
                              {"Package / Case", "QFN-24"}};
    expectHeader(buckBoostIc, "Buck-Boost Conv.");
  }

  {
    InventoryItem hBridge;
    hBridge.id = "hbridge-1";
    hBridge.partName = "H-bridge motor driver";
    hBridge.manufacturer = "STMicroelectronics";
    hBridge.category = "Integrated Circuits";
    hBridge.parameters = {{"Function", "Motor control"}, {"Output Type", "H-Bridge"}};
    expectHeader(hBridge, "H-Bridge");
  }

  {
    InventoryItem motorDriver;
    motorDriver.id = "motor-driver-1";
    motorDriver.partName = "Dual motor driver";
    motorDriver.manufacturer = "Texas Instruments";
    motorDriver.category = "Integrated Circuits";
    motorDriver.parameters = {{"Function", "Motor Driver"}, {"Output Type", "Half Bridge"}};
    expectHeader(motorDriver, "Motor Driver");
  }

  {
    InventoryItem voltageRef;
    voltageRef.id = "ref-1";
    voltageRef.partName = "Precision voltage reference";
    voltageRef.manufacturer = "Microchip";
    voltageRef.category = "Integrated Circuits";
    voltageRef.parameters = {{"Voltage Reference Type", "Shunt"}, {"Package / Case", "SOT-23"}};
    expectHeader(voltageRef, "Voltage Ref.");
  }

  {
    InventoryItem comparator;
    comparator.id = "cmp-1";
    comparator.partName = "Dual comparator";
    comparator.manufacturer = "onsemi";
    comparator.category = "Integrated Circuits";
    comparator.parameters = {{"Function", "Comparator"}, {"Package / Case", "SOIC-8"}};
    expectHeader(comparator, "Comparator");
  }

  {
    InventoryItem logicBuffer;
    logicBuffer.id = "logic-buffer-1";
    logicBuffer.partName = "Tri-state buffer";
    logicBuffer.manufacturer = "Nexperia";
    logicBuffer.category = "Integrated Circuits";
    logicBuffer.parameters = {{"Function", "Logic Buffer"}, {"Package / Case", "TSSOP-14"}};
    expectHeader(logicBuffer, "Logic Buffer");
  }

  {
    InventoryItem logicGate;
    logicGate.id = "logic-gate-1";
    logicGate.partName = "Quad NAND gate";
    logicGate.manufacturer = "Texas Instruments";
    logicGate.category = "Integrated Circuits";
    logicGate.parameters = {{"Function", "Logic Gate"}, {"Package / Case", "SOIC-14"}};
    expectHeader(logicGate, "Logic Gate");
  }

  {
    InventoryItem tempSensor;
    tempSensor.id = "temp-sensor-1";
    tempSensor.partName = "Digital temperature sensor";
    tempSensor.manufacturer = "Texas Instruments";
    tempSensor.category = "Sensors";
    tempSensor.parameters = {{"Sensor Type", "Temperature"}, {"Output", "I2C"}, {"Resolution", "12 bit"}};
    expectHeader(tempSensor, "Temp Sensor");
  }

  {
    InventoryItem ne555;
    ne555.id = "ne555-timer-1";
    ne555.partName = "NE555 precision timer";
    ne555.manufacturer = "Texas Instruments";
    ne555.category = "Clock/Timing - Programmable Timers and Oscillators";
    ne555.notes = "Operating temperature -40C to 85C.";
    ne555.parameters = {{"Type", "555 Type, Timer/Oscillator (Single)"},
                        {"Frequency", "100kHz"},
                        {"Package / Case", "8-DIP"}};
    expectHeader(ne555, "Timer IC");
    assert(partShortDescription(ne555) == "Timer IC");
  }

  {
    InventoryItem precisionTimer;
    precisionTimer.id = "generic-precision-timer-1";
    precisionTimer.partName = "Precision timer";
    precisionTimer.manufacturer = "Timer Devices Inc.";
    precisionTimer.category = "Clock/Timing - Programmable Timers and Oscillators";
    precisionTimer.parameters = {{"Type", "555 Type, Timer/Oscillator (Single)"},
                                 {"Frequency", "100kHz"},
                                 {"DigiKey Programmable", "Not Verified"},
                                 {"Package / Case", "8-DIP"}};
    expectHeader(precisionTimer, "Timer IC");
  }

  {
    InventoryItem hostileTimer;
    hostileTimer.id = "timer-hostile-memory-category";
    hostileTimer.partName = "Analog timing controller";
    hostileTimer.manufacturer = "Timer Devices Inc.";
    hostileTimer.category = "Memory";
    hostileTimer.notes = "Timer/Oscillator IC imported with an incorrect broad category.";
    hostileTimer.parameters = {{"Type", "Programmable Timer"}, {"Package / Case", "SOIC-8"}};
    const auto hostileTimerPlan = expectHeader(hostileTimer, "Memory IC");
    assert(hostileTimerPlan.categoryHeader != "Timer IC");
  }

  {
    InventoryItem oneShotTimer;
    oneShotTimer.id = "one-shot-timer-1";
    oneShotTimer.partName = "Monostable multivibrator";
    oneShotTimer.manufacturer = "Timer Devices Inc.";
    oneShotTimer.category = "Integrated Circuits";
    oneShotTimer.parameters = {{"Function", "One-Shot Timer"}, {"Package / Case", "SOIC-14"}};
    expectHeader(oneShotTimer, "Timer IC");
  }

  InventoryItem opAmp;
  opAmp.id = "opamp-1";
  opAmp.partName = "Dual op amp";
  opAmp.manufacturer = "Texas Instruments";
  opAmp.category = "Integrated Circuits";
  opAmp.parameters = {{"Gain Bandwidth", "10MHz"}, {"Slew Rate", "5V/us"}};
  const auto opAmpPlan = service.buildLabelPlan(opAmp);
  assert(opAmpPlan.categoryHeader == "OP-AMP");
  assert(service.buildZpl(opAmp).find("^FR^FDOP-AMP^FS") != string::npos);

  InventoryItem imu;
  imu.id = "imu-1";
  imu.partName = "3-axis IMU";
  imu.manufacturer = "TDK InvenSense";
  imu.category = "Sensors";
  imu.parameters = {{"Sensor Type", "3-axis accelerometer / gyroscope"},
                    {"Output", "I2C"},
                    {"Voltage - Supply", "1.8V"},
                    {"Resolution", "16bit"}};
  const auto imuPlan = service.buildLabelPlan(imu);
  assert(imuPlan.categoryHeader == "3 Axis IMU");
  // The sensor type does not fit a tile whole, so it is left off rather than clipped.
  assert(imuPlan.parameters.size() == 3);
  assert(imuPlan.parameters[0].caption == "OUTPUT");
  assert(imuPlan.parameters[1].caption == "SUPPLY VOLTAGE");
  assert(imuPlan.parameters[2].caption == "RESOLUTION");
  assert(service.buildZpl(imu).find("^FR^FD3 AXIS IMU^FS") != string::npos);

  {
    InventoryItem buckFalsePositive;
    buckFalsePositive.id = "buck-false-positive-1";
    buckFalsePositive.partName = "Buck converter";
    buckFalsePositive.manufacturer = "Texas Instruments";
    buckFalsePositive.category = "Memory";
    buckFalsePositive.notes =
        "Integrated circuit with diode clamp, memory-mode setup bits, and rectifier-style flyback protection.";
    buckFalsePositive.parameters = {{"Function", "DC-DC converter"},
                                    {"Topology", "Buck"},
                                    {"Package / Case", "QFN-16"}};
    const auto falsePositivePlan = expectHeader(buckFalsePositive, "Memory IC");
    assert(service.buildZpl(buckFalsePositive).find("Rectifier Diode") == string::npos);
    assert(service.buildZpl(buckFalsePositive).find("^FR^FDMEMORY IC^FS") != string::npos);
    assert(falsePositivePlan.packageLine.find("QFN-16") != string::npos);
  }

  {
    InventoryItem genericIc;
    genericIc.id = "generic-ic-from-text";
    genericIc.partName = "Configurable analog controller";
    genericIc.manufacturer = "Acme";
    genericIc.category = "Integrated Circuits";
    genericIc.notes = "Operates from a single supply.";
    genericIc.parameters = {{"Function", "Controller"}, {"Package / Case", "SOIC-8"}};
    const auto genericPlan = service.buildLabelPlan(genericIc);
    assert(genericPlan.categoryHeader == "IC");
    assert(genericPlan.categoryHeader != "Memory IC");
  }

  InventoryItem fallback;
  fallback.id = "misc-1";
  fallback.partName = "Prototype module";
  fallback.manufacturer = "Acme";
  fallback.category = "Misc / Prototype";
  const auto fallbackPlan = service.buildLabelPlan(fallback);
  assert(fallbackPlan.categoryHeader == "Prototype");
  assert(service.buildZpl(fallback).find("^FR^FDPROTOTYPE^FS") != string::npos);

  InventoryItem unclassified;
  unclassified.partName = "Uncatalogued item";
  assert(describePart(unclassified).printLabel == "Unclassified Component");
  assert(describePart(unclassified).printLabel != "Part");

  InventoryItem inductor;
  inductor.id = "ind-1";
  inductor.partName = "RF inductor";
  inductor.manufacturer = "Murata";
  inductor.category = "Inductors";
  inductor.notes = "FIXED IND 27NH 350MA 460 MOHM | DigiKey PN: 490-2628-1-ND";
  inductor.parameters = {{"Value", "100MHz"}, {"Current Rating", "350mA"}, {"Frequency - Self Resonant", "1.7GHz"}};
  const auto inductorFields = electricalFieldsForItem(inductor);
  bool foundInductance = false;
  for (const auto& field : inductorFields) {
    assert(!(field.label.find("Inductance") != string::npos && field.value == "100MHz"));
    if (field.label.find("Inductance") != string::npos) {
      foundInductance = true;
      assert(field.value == "27nH");
    }
  }
  assert(foundInductance);
  const auto inductorPlan = service.buildLabelPlan(inductor);
  assert(inductorPlan.mainValue.find("100MHz") == string::npos);
  assert(inductorPlan.mainValue == "27nH");
  assert(inductorPlan.mainIsMeasuredValue);
  assert(labelTile(inductorPlan, "RATED CURRENT") == "350mA");
  assert(labelTile(inductorPlan, "SELF RESONANCE") == "1.7GHz");
}

void testUnitsManufacturersAndPackagesAgreeAcrossVendors() {
  // One unit form for every vendor: TME's base units and DigiKey's scaled units print alike.
  assert(labelTileValue("0.6V") == "600mV");
  assert(labelTileValue("600 mV") == "600mV");
  assert(labelTileValue("0.25W") == "250mW");
  assert(labelTileValue("250 mW") == "250mW");
  assert(labelTileValue("16 V") == "16V");
  assert(labelTileValue("1000 mV") == "1V");
  assert(labelTileValue("0 V") == "0V");
  assert(labelTileValue("0.6kV") == "600V");
  assert(labelTileValue("0.18A") == "180mA");
  assert(labelTileValue("0.1 µF") == "100nF");
  // Electrolytic values stay in microfarads, as they are written: 4700 uF is not 4.7 mF.
  assert(labelTileValue("4700 µF") == "4700µF");
  assert(labelTileValue("1000 µF") == "1000µF");
  assert(labelTileValue("0.5 F") == "500mF");
  assert(labelTileValue("100 to 600 mV") == "100 to 600mV");
  assert(labelTileValue("3.8V ~ 32V") == "3.8 to 32V");
  // A value this rule does not own is printed as it was sent.
  assert(labelTileValue("1.5µH") == "1.5µH");
  assert(labelTileValue("±20%") == "±20%");
  assert(labelTileValue("2000h") == "2000h");
  assert(labelTileValue("Ø5x11mm") == "Ø5x11mm");
  assert(labelTileValue("-40°C ~ 85°C") == "-40 to 85°C");
  assert(labelTileValue("± 2.25 to 20V") == "± 2.25 to 20V");

  // The label falls back to the leading word, "Panasonic".
  const auto panasonic = label_printer_detail::manufacturerWordCandidates("Panasonic Industry");
  assert(panasonic.size() == 2);
  assert(panasonic.front() == "Panasonic Industry");
  assert(panasonic.back() == "Panasonic");
  LabelPrinterService service(make_unique<MockPrinterBackend>());
  InventoryItem radialCapacitor;
  radialCapacitor.id = "radial-capacitor";
  radialCapacitor.partName = "ECA-1CM101I";
  radialCapacitor.manufacturer = "Panasonic Industry";
  radialCapacitor.category = "Capacitors";
  radialCapacitor.quantity = 1;
  radialCapacitor.parameters = {{"Capacitance", u8"100 µF"},
                                {"Voltage - Rated", "16 V"},
                                {"Height - Seated (Max)", "0.472\" (12.00mm)"},
                                {"Package / Case", "Radial, Can"},
                                {"Size / Dimension", "0.197\" Dia (5.00mm)"}};
  const auto radialPlan = service.buildLabelPlan(radialCapacitor, "R1-a1");
  assert(radialPlan.manufacturerLine == "Panasonic Industry");
  assert(radialPlan.packageLine == u8"Ø5mm");
  assert(labelTile(radialPlan, "VOLTAGE") == "16V");
  assert(labelTile(radialPlan, "HEIGHT") == "12mm");
  assert(service.buildZpl(radialCapacitor, "R1-a1").find("^FDPanasonic^FS") != string::npos);

  // A lead style is not a package, and a cylinder shows its diameter. Aliases print one name:
  // DO-204AL and DO41 are DO-41; TSOT26 is TSOT-23-6.
  InventoryItem radial;
  radial.parameters = {{"Package / Case", "Radial, Can"}, {"Size / Dimension", "0.197\" Dia (5.00mm)"}};
  assert(label_printer_detail::shortPackageLine(radial) == u8"Ø5mm");
  InventoryItem cylinder;
  cylinder.parameters = {{"Size / Dimension", u8"Ø5x11mm"}};
  assert(label_printer_detail::shortPackageLine(cylinder) == u8"Ø5mm");
  InventoryItem digikeyDiode;
  digikeyDiode.parameters = {{"Supplier Device Package", "DO-204AL (DO-41)"}};
  InventoryItem tmeDiode;
  tmeDiode.parameters = {{"Package / Case", "DO41"}};
  assert(label_printer_detail::shortPackageLine(digikeyDiode) == "DO-41");
  assert(label_printer_detail::shortPackageLine(tmeDiode) == "DO-41");
  InventoryItem tmeTsot;
  tmeTsot.parameters = {{"Package / Case", "TSOT26"}};
  InventoryItem digikeyTsot;
  digikeyTsot.parameters = {{"Supplier Device Package", "TSOT-23-6"}};
  assert(label_printer_detail::shortPackageLine(tmeTsot) == "TSOT-23-6");
  assert(label_printer_detail::shortPackageLine(digikeyTsot) == "TSOT-23-6");
  InventoryItem tmeSot;
  tmeSot.parameters = {{"Package / Case", "SOT23"}};
  InventoryItem digikeySot;
  digikeySot.parameters = {{"Supplier Device Package", "SOT-23 (TO-236)"}};
  assert(label_printer_detail::shortPackageLine(tmeSot) == "SOT-23");
  assert(label_printer_detail::shortPackageLine(digikeySot) == "SOT-23");
}

void testDielectricNeverComesFromMountingType() {
  LabelPrinterService service(make_unique<MockPrinterBackend>());

  // "Mounting Type" must never reach the dielectric tile; electrolytics have none.
  InventoryItem electrolytic;
  electrolytic.id = "cap-electrolytic";
  electrolytic.category = "Aluminum Electrolytic Capacitors";
  electrolytic.manufacturer = "Panasonic Industry";
  electrolytic.inventatoryId = "Inventatory:C-00007";
  electrolytic.machineCode = "0007";
  electrolytic.parameters = {{"Capacitance", u8"100 \u00B5F"},  {"Tolerance", u8"\u00B120%"},
                             {"Voltage - Rated", "16 V"},       {"Operating Temperature", u8"-40\u00B0C ~ 85\u00B0C"},
                             {"Mounting Type", "Through Hole"}, {"Package / Case", "Radial, Can"},
                             {"Type", "Through Hole"},          {"Height - Seated (Max)", "0.472\" (12.00mm)"}};
  const auto electrolyticPlan = service.buildLabelPlan(electrolytic);
  assert(labelTile(electrolyticPlan, "DIELECTRIC").empty());
  assert(labelTile(electrolyticPlan, "VOLTAGE") == "16V");
  assert(labelTile(electrolyticPlan, "TEMPERATURE") == u8"-40 to 85\u00B0C");
  assert(labelTile(electrolyticPlan, "HEIGHT") == "12mm");
  assert(electrolyticPlan.parameters.size() == 3);
  const auto electrolyticZpl = service.buildZpl(electrolytic);
  assert(electrolyticZpl.find("Through") == string::npos);
  assert(electrolyticZpl.find("...") == string::npos);
  assert(electrolyticZpl.find("..") == string::npos);
  // The tolerance sign sits 3 dots above its digits' baseline offset.
  const auto signField = electrolyticZpl.find(u8"^FD\u00B1^FS");
  const auto percentField = electrolyticZpl.find("^FD20%^FS");
  assert(signField != string::npos);
  assert(percentField != string::npos);
  const auto fieldY = [&](size_t field) {
    const auto origin = electrolyticZpl.rfind("^FO", field);
    return stoi(electrolyticZpl.substr(electrolyticZpl.find(',', origin) + 1));
  };
  assert(fieldY(signField) == fieldY(percentField) - 3);

  // Film capacitors name their material instead of a coefficient.
  InventoryItem film;
  film.category = "Film Capacitors";
  film.parameters = {{"Capacitance", "0.1 \u00B5F"},
                     {"Dielectric Material", "Polypropylene (PP), Metallized"},
                     {"Mounting Type", "Through Hole"}};
  assert(labelTile(service.buildLabelPlan(film), "DIELECTRIC") == "PP");

  // A value without the unit its caption promises is a mismatched parameter.
  InventoryItem mismatched;
  mismatched.category = "Capacitors";
  mismatched.parameters = {{"Capacitance", "1 nF"},
                           {"Voltage - Rated", "Polar"},
                           {"Operating Temperature", "Industrial"},
                           {"Height - Seated (Max)", "Tall"},
                           {"ESR (Equivalent Series Resistance)", "50 mOhm @ 100kHz"}};
  const auto mismatchedPlan = service.buildLabelPlan(mismatched);
  assert(labelTile(mismatchedPlan, "VOLTAGE").empty());
  assert(labelTile(mismatchedPlan, "TEMPERATURE").empty());
  assert(labelTile(mismatchedPlan, "HEIGHT").empty());
  assert(labelTile(mismatchedPlan, "ESR") == u8"50m\u03A9");

  // Short names match whole: "Type" never picks up "Mounting Type".
  InventoryItem regulator;
  regulator.category = "Voltage Regulators";
  regulator.parameters = {{"Mounting Type", "Surface Mount"}, {"Output Type", "Fixed"}};
  const auto regulatorPlan = service.buildLabelPlan(regulator);
  assert(labelTile(regulatorPlan, "TYPE") == "Fixed");
  regulator.parameters = {{"Mounting Type", "Surface Mount"}};
  assert(labelTile(service.buildLabelPlan(regulator), "TYPE").empty());

  // A tile value is printed whole or not at all, and ranges keep their
  // meaning: a thousands separator is not a list separator.
  InventoryItem sensor;
  sensor.category = "Sensors";
  sensor.parameters = {{"Output Type", "Pulse Width Modulation, 12-bit"}, {"Resolution", "1,024 steps"}};
  const auto sensorPlan = service.buildLabelPlan(sensor);
  assert(labelTile(sensorPlan, "OUTPUT").empty());
  assert(labelTile(sensorPlan, "RESOLUTION") == "1,024 steps");
  assert(labelTileValue("Polyester, Metallized") == "Polyester");
  assert(labelTileValue("0.472\" (12.50mm)") == "12.5mm");
  assert(labelTileValue(u8"-55\u00B0C ~ 150\u00B0C (TJ)") == u8"-55 to 150\u00B0C");
}

void testDiscreteSemiconductorKinds() {
  LabelPrinterService service(make_unique<MockPrinterBackend>());

  // Real DigiKey scans file diodes and MOSFETs under "Discrete Semiconductor
  // Products"; their kind comes from the parameters.
  InventoryItem schottky;
  schottky.partName = "DIODE SCHOTTKY 60V 5A DO214AB";
  schottky.manufacturer = "Comchip Technology";
  schottky.category = "Discrete Semiconductor Products";
  schottky.sku = "641-1127-1-ND";
  schottky.digikeyPartNumber = "641-1127-1-ND";
  schottky.vendorMetadata.manufacturerPartNumber = "CDBC560-G";
  schottky.machineCode = "0023";
  schottky.parameters = {{"Technology", "Schottky"},
                         {"Voltage - DC Reverse (Vr) (Max)", "60 V"},
                         {"Current - Average Rectified (Io)", "5A"},
                         {"Voltage - Forward (Vf) (Max) @ If", "750 mV @ 5 A"},
                         {"Speed", "Fast Recovery =< 500ns, > 200mA (Io)"},
                         {"Mounting Type", "Surface Mount"},
                         {"Package / Case", "DO-214AB, SMC"},
                         {"Supplier Device Package", "DO-214AB (SMC)"}};
  const auto schottkyPlan = service.buildLabelPlan(schottky, "R3-A3");
  assert(schottkyPlan.mainValue == "CDBC560-G");
  assert(labelTile(schottkyPlan, "REV. VOLTAGE") == "60V");
  assert(labelTile(schottkyPlan, "AVG CURRENT") == "5A");
  assert(labelTile(schottkyPlan, "FORWARD V.") == "750mV");
  assert(labelTile(schottkyPlan, "TECHNOLOGY") == "Schottky");
  const auto schottkyZpl = service.buildZpl(schottky, "R3-A3");
  assert(schottkyZpl.find("641-1127") == string::npos);
  assert(schottkyZpl.find("^FDComchip^FS") != string::npos);

  InventoryItem fet;
  fet.partName = "MOSFET N-CH 30V 5A MICRO3/SOT23";
  fet.manufacturer = "Infineon Technologies";
  fet.category = "Discrete Semiconductor Products";
  fet.sku = "IRLML6344TRPBF";
  fet.vendorMetadata.manufacturerPartNumber = "IRLML6344TRPBF";
  fet.parameters = {{"FET Type", "N-Channel"},
                    {"Drain to Source Voltage (Vdss)", "30 V"},
                    {"Current - Continuous Drain (Id) @ 25\u00B0C", "5A (Ta)"},
                    {"Rds On (Max) @ Id, Vgs", "29mOhm @ 5A, 4.5V"},
                    {"Vgs(th) (Max) @ Id", u8"1.1V @ 10\u00B5A"},
                    {"Gate Charge (Qg) (Max) @ Vgs", "6.8 nC @ 4.5 V"},
                    {"Supplier Device Package", u8"Micro3\u2122/SOT-23"},
                    {"Mounting Type", "Surface Mount"}};
  const auto fetPlan = service.buildLabelPlan(fet, "R6-A2");
  assert(fetPlan.parameters.size() == 4);
  assert(labelTile(fetPlan, "DRAIN-SOURCE V") == "30V");
  assert(labelTile(fetPlan, "DRAIN CURRENT") == "5A");
  assert(labelTile(fetPlan, "ON RESISTANCE") == u8"29m\u03A9");
  assert(labelTile(fetPlan, "GATE THRESHOLD") == "1.1V");
  assert(fetPlan.packageLine == "Micro3");
  assert(service.buildZpl(fet, "R6-A2").find("^FDInfineon^FS") != string::npos);

  // Candidates run from the full name to the shortest.
  const auto names = label_printer_detail::manufacturerCandidates("Infineon Technologies");
  assert(names.size() == 2);
  assert(names[0] == "Infineon Technologies");
  assert(names[1] == "Infineon");
  assert(label_printer_detail::manufacturerCandidates("Nexperia USA Inc.").back() == "Nexperia");
  assert(label_printer_detail::manufacturerCandidates("Murata").size() == 1);
  const auto alpha = label_printer_detail::manufacturerCandidates("Alpha & Omega Semiconductor Inc.");
  assert(alpha.size() == 4);
  assert(alpha[2] == "Alpha & Omega");
  assert(alpha[3] == "Alpha");
  const auto shenzhen = label_printer_detail::manufacturerCandidates("Shenzhen Slkormicro Semicon Co., Ltd.");
  assert(shenzhen.back() == "Slkormicro");
  assert(label_printer_detail::manufacturerCandidates("Texas Instruments").back() == "TI");

  // A DigiKey buck converter mentions "Synchronous Rectifier" and a TVS is
  // named "DIODE": neither may be classified as an ordinary diode.
  InventoryItem buck;
  buck.partName = "IC REG BUCK 3.3V 2A TSOT23-6";
  buck.category = "Integrated Circuits (ICs)";
  buck.parameters = {{"Topology", "Buck"},
                     {"Output Type", "Fixed"},
                     {"Voltage - Input (Max)", "32V"},
                     {"Voltage - Output (Min/Fixed)", "3.3V"},
                     {"Current - Output", "2A"},
                     {"Synchronous Rectifier", "Yes"},
                     {"Type", "Surface Mount"}};
  const auto buckPlan = service.buildLabelPlan(buck);
  assert(labelTile(buckPlan, "OUTPUT VOLTAGE") == "3.3V");
  assert(labelTile(buckPlan, "INPUT VOLTAGE") == "32V");
  assert(labelTile(buckPlan, "OUTPUT CURRENT") == "2A");
  assert(labelTile(buckPlan, "REV. VOLTAGE").empty());

  InventoryItem smdFuse;
  smdFuse.partName = "FUSE BRD MT 500MA 125VAC 63VDC";
  smdFuse.category = "Circuit Protection";
  smdFuse.parameters = {{"Fuse Type", "Board Mount"},
                        {"Current Rating (Amps)", "500 mA"},
                        {"Voltage Rating - AC", "125 V"},
                        {"Voltage Rating - DC", "63 V"},
                        {"Response Time", "Fast Blow"}};
  const auto fusePlan = service.buildLabelPlan(smdFuse);
  assert(fusePlan.parameters.size() == 4);
  assert(labelTile(fusePlan, "DC VOLTAGE") == "63V");
  assert(labelTile(fusePlan, "SPEED") == "Fast Blow");

  InventoryItem timer;
  timer.partName = "IC OSC SNGL TIMER 100KHZ 8-SOIC";
  timer.category = "Integrated Circuits (ICs)";
  timer.parameters = {{"Type", "Surface Mount"},
                      {"Frequency", "100kHz"},
                      {"Voltage - Supply", "4.5V ~ 16V"},
                      {"Operating Temperature", u8"0\u00B0C ~ 70\u00B0C"}};
  const auto timerPlan = service.buildLabelPlan(timer);
  assert(labelTile(timerPlan, "SUPPLY VOLTAGE") == "4.5 to 16V");
  assert(labelTile(timerPlan, "FREQUENCY") == "100kHz");
  assert(labelTile(timerPlan, "REV. VOLTAGE").empty());
  // A hyphen prints wider than a digit; the estimate must not under-count it.
  assert(estimateFont0Width("641-1127-1-ND", 22) > estimateFont0Width("641112711ND", 22) + 20);
}

}  // namespace

void inventatory_test::registerPartDescriptorTests(TestList& tests) {
  tests.add("label", "CategoryHeadersAndPartDescriptors", testCategoryHeadersAndPartDescriptors);
  tests.add("label", "DielectricNeverComesFromMountingType", testDielectricNeverComesFromMountingType);
  tests.add("label", "DiscreteSemiconductorKinds", testDiscreteSemiconductorKinds);
  tests.add("label", "UnitsManufacturersAndPackagesAgree", testUnitsManufacturersAndPackagesAgreeAcrossVendors);
}
