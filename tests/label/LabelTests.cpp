// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// What is printed on a label.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/LabelFixtures.h"
#include "support/TestRegistry.h"
#include "support/VendorParityFixture.h"

#include "app/common/AppActionSupport.h"
#include "core/inventory/Inventory.h"
#include "core/parts/PartDescriptor.h"
#include "label_printer/core/LabelPrinter.h"
#include "label_printer/core/LabelPrinterPrivate.h"
#include "label_printer/layout/LabelPrinterZpl.h"
#include "platform/digikey/DigiKeyApi.h"

#include <regex>

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// The header prints the full part name when the short one cuts words and the full one fits,
// and its title always ends at least one character before the brand mark.
struct HeaderTitle {
  int x = 0;
  int size = 0;
  string text;
};

HeaderTitle labelHeaderTitle(const string& zpl) {
  // The title is the first reversed text field: ^FO<x>,<y>^A0N,<h>,<w>^FR^FD<text>^FS
  static const regex field(R"(\^FO(\d+),\d+\^A0N,(\d+),\d+\^FR\^FD([^\^]*)\^FS)");
  smatch match;
  if (!regex_search(zpl, match, field)) return {};
  return {stoi(match[1]), stoi(match[2]), match[3]};
}

void testLabelHeaderUsesFullNameAndKeepsLogoGap() {
  using label_printer_detail::shortNameCutsWords;
  assert(shortNameCutsWords("Buck-Boost Conv.", "Buck-Boost Converter"));
  assert(shortNameCutsWords("Ceramic Cap", "Ceramic Capacitor"));
  assert(shortNameCutsWords("Temp Sensor", "Temperature Sensor"));
  assert(shortNameCutsWords("Switch Regulator", "Switching Regulator"));
  assert(shortNameCutsWords("Hot-Swap Ctrl.", "Hot-Swap Controller"));
  // Acronyms are the names people use.
  assert(!shortNameCutsWords("LED", "Light-Emitting Diode"));
  assert(!shortNameCutsWords("RTC", "Real-Time Clock"));
  assert(!shortNameCutsWords("OP-AMP", "Operational Amplifier"));
  assert(!shortNameCutsWords("SMD Resistor", "Surface-Mount Resistor"));
  assert(!shortNameCutsWords("BJT NPN", "NPN BJT Transistor"));
  assert(!shortNameCutsWords("Pushbutton", "Pushbutton Switch"));

  LabelPrinterService service(make_unique<MockPrinterBackend>());
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  InventoryItem converter;
  converter.id = "tps63031";
  converter.partName =
      "PMIC DC/DC CONVERTER UIN 1.8\xC3\xB7"
      "5.5VDC UOUT 3.3VDC 0.5A WSON10";
  converter.manufacturer = "TEXAS INSTRUMENTS";
  converter.category = "Integrated Circuits (ICs)";
  converter.quantity = 1;
  converter.parameters = {{"Function", "PMIC"},        {"Type", "DC/DC converter"}, {"Voltage - Input", "1.8 to 5.5V"},
                          {"Output Voltage", "3.3V"},  {"Output Current", "0.5A"},  {"Topology", "buck-boost"},
                          {"Package / Case", "WSON10"}};
  const auto plan = service.buildLabelPlan(converter);
  assert(plan.categoryHeader == "Buck-Boost Conv.");
  assert(plan.categoryHeaderFull == "Buck-Boost Converter");
  const auto title = labelHeaderTitle(service.buildZpl(converter));
  assert(title.text == "BUCK-BOOST CONVERTER");

  // Every header, whatever its length, ends one character of its own size before the mark.
  const int logoX = label_printer_detail::kLabelLeft + label_printer_detail::kLabelWidth -
                    label_printer_detail::kLogoInset - label_printer_detail::kLogoSize;
  for (const char* text : {"BUCK-BOOST CONVERTER", "ALUMINUM ELECTROLYTIC CAPACITOR", "INVENTATORY RACK", "IC",
                           "WWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWW"}) {
    ostringstream out;
    label_printer_detail::writeBrandHeader(out, {text});
    const auto printed = labelHeaderTitle(out.str());
    assert(!printed.text.empty());
    assert(printed.size >= 12);
    assert(printed.size <= 16);
    const auto end = printed.x + estimateFont0Width(printed.text, printed.size);
    const auto gap = logoX - end;
    if (gap < label_printer_detail::headerLogoGap(printed.size)) {
      cerr << "Header \"" << printed.text << "\" at " << printed.size << " leaves " << gap << " dots to the mark\n";
      assert(false);
    }
  }
  // A long full name falls back to the short one rather than shrinking past readable or being cut.
  ostringstream fallback;
  label_printer_detail::writeBrandHeader(fallback, {"WWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWW", "FILM CAP"});
  assert(labelHeaderTitle(fallback.str()).text == "FILM CAP");
}

void testLabelsReadTmeValues() {
  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  // A TME resistance already carries its ohm sign, which must print once.
  InventoryItem resistor;
  resistor.id = "tme-resistor";
  resistor.partName = "Resistor: thick film; 1.5kΩ";
  resistor.category = "Resistors";
  resistor.quantity = 1;
  resistor.parameters = {{"Resistance", u8"1.5kΩ"}, {"Tolerance", "±5%"}};
  assert(service.buildLabelPlan(resistor).mainValue == u8"1.5kΩ");
  // An asymmetric TME tolerance prints as its two limits, not as a truncated range.
  InventoryItem capacitor;
  capacitor.id = "tme-capacitor";
  capacitor.partName = "Capacitor: ceramic; MLCC";
  capacitor.category = "Capacitors";
  capacitor.quantity = 1;
  capacitor.parameters = {{"Capacitance", u8"10µF"}, {"Tolerance", "-20 to 80%"}};
  assert(service.buildLabelPlan(capacitor).mainTolerance == "-20/+80%");
}

// Label tiles follow what each field measures, not the record's parameter order. No caption or
// value is cut short, and descriptive fields (a lens, a size, a status) never become tiles.
void testLabelTilesIgnoreRecordOrder() {
  std::vector<TmeDigiKeyParityExemption> exemptions;
  const auto parts = readTmeDigiKeyParityFixture(exemptions);
  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  const std::vector<std::string> descriptive = {"LENS",      "FEATURE", "DIMENSION", "SIZE",  "MOUNTING", "PACKAGE",
                                                "PACKAGING", "STATUS",  "QUANTITY",  "PRICE", "SERIES",   "RATINGS"};
  for (size_t index = 0; index < parts.size(); ++index) {
    for (const bool isTme : {true, false}) {
      const auto& part = parts[index];
      auto item = parityPlaceholder(isTme ? "Scanned TME Item" : "Scanned DigiKey Item",
                                    "order-" + std::to_string(index) + (isTme ? "-tme" : "-dk"));
      if (isTme) {
        app_actions::mergeTmeMetadata(item, part.tme);
      } else {
        app_actions::mergeDigiKeyMetadata(item, part.digikey);
      }
      auto reversed = item;
      std::reverse(reversed.parameters.begin(), reversed.parameters.end());
      const auto plan = service.buildLabelPlan(item).parameters;
      const auto backward = service.buildLabelPlan(reversed).parameters;
      bool same = plan.size() == backward.size();
      for (size_t tile = 0; same && tile < plan.size(); ++tile) {
        same = plan[tile].caption == backward[tile].caption && plan[tile].value == backward[tile].value;
      }
      if (!same) std::cerr << "RECORD ORDER " << part.mpn << (isTme ? " tme" : " digikey") << "\n";
      assert(same);
      for (const auto& tile : plan) {
        const bool cut = tile.caption.find("...") != std::string::npos || tile.value.find("...") != std::string::npos;
        const bool isDescriptive = std::find(descriptive.begin(), descriptive.end(), tile.caption) != descriptive.end();
        if (cut || isDescriptive)
          std::cerr << "LABEL TILE " << part.mpn << (isTme ? " tme " : " digikey ") << tile.caption << " = "
                    << tile.value << "\n";
        assert(!cut);
        assert(!isDescriptive);
      }
    }
  }
}

void testLabelTilesFollowConcepts() {
  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  const auto tilesOf = [&](const InventoryItem& item) { return service.buildLabelPlan(item).parameters; };
  const auto valueOf = [](const std::vector<LabelParameterTile>& tiles, const std::string& caption) {
    for (const auto& tile : tiles) {
      if (tile.caption == caption) return tile.value;
    }
    return std::string("<none>");
  };

  // An LED's colour is its light's, not its lens's, whichever order the record lists them in.
  InventoryItem led;
  led.id = "led";
  led.partName = "LTST-C170KGKT";
  led.category = "Optoelectronics";
  led.quantity = 1;
  led.parameters = {{"Lens Color", "Colorless"},
                    {"Color", "Green"},
                    {"Voltage - Forward (Vf) (Typ)", "2V"},
                    {"Millicandela Rating", "35mcd"},
                    {"Viewing Angle", "130°"},
                    {"Lens Transparency", "Clear"},
                    {"Size / Dimension", "2.00mm L x 1.25mm W"}};
  auto reversedLed = led;
  std::reverse(reversedLed.parameters.begin(), reversedLed.parameters.end());
  for (const auto* item : {&led, &reversedLed}) {
    const auto tiles = tilesOf(*item);
    assert(valueOf(tiles, "COLOR") == "Green");
    assert(valueOf(tiles, "FORWARD V.") == "2V");
    assert(valueOf(tiles, "INTENSITY") == "35mcd");
    assert(valueOf(tiles, "VIEWING ANGLE") == u8"130°");
    assert(valueOf(tiles, "LENS TRANSPARENCY") == "<none>");
  }

  // Colours start with a capital letter, whichever vendor supplies them.
  InventoryItem tmeLed;
  tmeLed.id = "tme-led";
  tmeLed.partName = "LTST-C170KGKT";
  tmeLed.category = "Optoelectronics";
  tmeLed.quantity = 1;
  tmeLed.parameters = {{"Color", "green"},
                       {"Luminous Intensity", "18 to 35mcd"},
                       {"Voltage - Forward (Vf) (Typ)", "2 to 2.4V"}};
  assert(valueOf(tilesOf(tmeLed), "COLOR") == "Green");

  // Impedance and current get short captions; a tolerance in a frequency field is no frequency.
  InventoryItem filter;
  filter.id = "ferrite";
  filter.partName = "Ferrite bead";
  filter.category = "Filters";
  filter.quantity = 1;
  filter.parameters = {{"Impedance at 100MHz", u8"120Ω"},
                       {"Current Rating (Amps)", "2A"},
                       {"Frequency", "±20ppm"},
                       {"Operating Temperature", "-55 to 125°C"}};
  const auto filterTiles = tilesOf(filter);
  assert(valueOf(filterTiles, "IMPEDANCE") == u8"120Ω");
  assert(valueOf(filterTiles, "RATED CURRENT") == "2A");
  assert(valueOf(filterTiles, "TEMPERATURE") == u8"-55 to 125°C");
  for (const auto& tile : filterTiles) assert(tile.value != "±20ppm");

  // A supply range with a DC qualifier keeps the range and the unit on its tile.
  InventoryItem amplifier;
  amplifier.id = "amplifier";
  amplifier.partName = "TL072CDR";
  amplifier.category = "Integrated Circuits (ICs)";
  amplifier.quantity = 1;
  amplifier.parameters = {{"Voltage - Supply", u8"± 2.25 to 20V DC, 4.5 to 40V"},
                          {"Operating Temperature", "0 to 70°C"}};
  assert(valueOf(tilesOf(amplifier), "SUPPLY VOLTAGE") == u8"± 2.25 to 20V");

  // A timer whose frequency field holds a tolerance is still an IC for its tiles.
  InventoryItem timer;
  timer.id = "timer";
  timer.partName = "NE555 timer oscillator";
  timer.category = "Integrated Circuits (ICs)";
  timer.quantity = 1;
  timer.parameters = {{"Voltage - Supply", "4.5V ~ 16V"}, {"Current - Supply", "10 mA"}, {"Frequency", "±20ppm"}};
  const auto timerTiles = tilesOf(timer);
  assert(valueOf(timerTiles, "SUPPLY VOLTAGE") == "4.5 to 16V");
  assert(valueOf(timerTiles, "CURRENT") == "10mA");
  for (const auto& tile : timerTiles) assert(tile.value != "±20ppm");
}

void testParameterNamesStayApart() {
  // Only "Package" and "Package / Case" name the same thing; the other pairs are distinct.
  assert(!parameterLabelMatches("Lens Color", "Color"));
  assert(!parameterLabelMatches("Mounting Type", "Type"));
  assert(!parameterLabelMatches("Supplier Device Package", "Package"));
  assert(parameterLabelMatches("Package / Case", "Package"));
  assert(parameterLabelMatches("Current - Test", "Current"));

  // An exact name wins over a longer one that starts with it, in any record order.
  InventoryItem item;
  item.parameters = {{"Current - Test", "20mA"}, {"Current", "2A"}};
  assert(parameterValue(item, {"Current"}) == "2A");

  // Merging keeps every parameter; a second one does not overwrite the first.
  InventoryItem diode;
  diode.partName = "1N5819";
  DigiKeyProductDetails details;
  details.parameters = {{"Color", "Green"},
                        {"Lens Color", "Colorless"},
                        {"Type", "Schottky"},
                        {"Mounting Type", "Surface Mount"},
                        {"Supplier Device Package", "SOD-123"},
                        {"Package / Case", "SOD-123F"}};
  app_actions::mergeDigiKeyMetadata(diode, details);
  assert(parameterValue(diode, {"Color"}) == "Green");
  assert(parameterValue(diode, {"Lens Color"}) == "Colorless");
  assert(parameterValue(diode, {"Type"}) == "Schottky");
  assert(parameterValue(diode, {"Mounting Type"}) == "Surface Mount");
  assert(parameterValue(diode, {"Supplier Device Package"}) == "SOD-123");
  assert(parameterValue(diode, {"Package / Case"}) == "SOD-123F");
}

// The package line is never clipped: a long size shows its footprint, a long name its first word.
void testPackageLineIsNeverClipped() {
  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  InventoryItem tactSwitch;
  tactSwitch.id = "tact-switch";
  tactSwitch.partName = "TL3342F160QG";
  tactSwitch.category = "Switches";
  tactSwitch.quantity = 1;
  tactSwitch.parameters = {{"Size / Dimension", "6.6x5.1x1.5mm"}};
  assert(service.buildLabelPlan(tactSwitch).packageLine == "6.6x5.1mm");
  InventoryItem regulator;
  regulator.id = "regulator";
  regulator.partName = "AP63203WU-7";
  regulator.category = "Integrated Circuits (ICs)";
  regulator.quantity = 1;
  regulator.parameters = {{"Package / Case", "14-VFDFN Exposed Pad"}};
  assert(service.buildLabelPlan(regulator).packageLine == "14-VFDFN");
  InventoryItem diode;
  diode.id = "diode";
  diode.partName = "BZX84C5V1-7-F";
  diode.category = "Discrete Semiconductor Products";
  diode.quantity = 1;
  diode.parameters = {{"Package / Case", "SOT-23-6 Thin, TSOT-23-6"}};
  assert(service.buildLabelPlan(diode).packageLine == "SOT-23-6");
  InventoryItem shortName;
  shortName.id = "short";
  shortName.partName = "1N5819";
  shortName.category = "Discrete Semiconductor Products";
  shortName.quantity = 1;
  shortName.parameters = {{"Package / Case", "DO-41"}};
  assert(service.buildLabelPlan(shortName).packageLine == "DO-41");
}

void testCompactPartNameWrapping() {
  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));
  InventoryItem item;
  item.id = "mcu-1";
  item.partName = "STM32G0 demo board";
  item.manufacturer = "STMicroelectronics";
  item.category = "MCUs";
  item.inventatoryId = "Inventatory:M-00045";
  item.quantity = 12;
  item.lastUpdated = 1710000000;
  item.createdAt = 1710000000;
  item.parameters = {
      {"Package / Case", "LQFP-64"},
      {"Operating Voltage", "3.3V"},
      {"Core", "Cortex-M0+"},
      {"Clock Speed", "64MHz"},
      {"Flash", "128KB"},
      {"RAM", "36KB"},
  };

  const auto plan = service.buildLabelPlan(item);
  assert(plan.mainValue == "STM32G0 demo board");
  assert(plan.packageLine.find("LQFP-64") != string::npos);
  assert(plan.manufacturerLine == "STMicroelectronics");
  assert(!plan.mainIsMeasuredValue);
  assert(plan.mainTolerance.empty());
  assert(plan.parameters.size() == 4);
  assert(plan.parameters[0].caption == "CORE");
  assert(plan.parameters[0].value == "Cortex-M0+");
  assert(plan.parameters[1].caption == "CLOCK SPEED");
  assert(plan.parameters[1].value == "64MHz");
  assert(plan.parameters[2].caption == "FLASH / RAM");
  assert(plan.parameters[2].value == "128KB/36KB");
  assert(plan.parameters[3].caption == "SUPPLY VOLTAGE");
  assert(plan.parameters[3].value == "3.3V");
  const auto zpl = service.buildZpl(item);
  // A manufacturer that cannot fit beside the package pill uses its short name.
  assert(zpl.find("^FDSTMicro") == string::npos);
  assert(zpl.find("^FDST^FS") != string::npos);
  const auto pillField = zpl.find("^FR^FDLQFP-64^FS");
  assert(pillField != string::npos);
  // A long part name wraps onto two lines instead of being cut.
  const auto firstLine = zpl.find("^FO", zpl.find("^FX --- Main value ---"));
  assert(firstLine != string::npos);
  const auto firstText = zpl.find("^FD", firstLine) + 3;
  const auto secondLine = zpl.find("^FO", firstText);
  const auto secondText = zpl.find("^FD", secondLine) + 3;
  const auto wrapped = zpl.substr(firstText, zpl.find("^FS", firstText) - firstText) + " " +
                       zpl.substr(secondText, zpl.find("^FS", secondText) - secondText);
  assert(wrapped == "STM32G0 demo board");
}

void testPackageAndMosfetTiles() {
  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));
  InventoryItem item;
  item.id = "mosfet-1";
  item.partName = "N-channel MOSFET";
  item.manufacturer = "Alpha & Omega";
  item.category = "MOSFETs";
  item.sku = "IRLML6344TRPBF";
  item.inventatoryId = "Inventatory:T-00012";
  item.parameters = {
      {"Package / Case", "TO-263-3, D2PAK (2 Leads + Tab)"},
      {"Drain-Source Voltage", "30V"},
      {"Continuous Drain Current", "12A"},
      {"Power - Max", "2W (Ta)"},
  };

  const auto plan = service.buildLabelPlan(item);
  assert(plan.categoryHeader == "N-MOSFET");
  assert(plan.mainValue == "IRLML6344TRPBF");
  assert(plan.packageLine == "TO-263-3");
  assert(plan.manufacturerLine == "Alpha & Omega");
  assert(plan.parameters.size() == 2);
  assert(labelTile(plan, "DRAIN-SOURCE V") == "30V");
  assert(labelTile(plan, "DRAIN CURRENT") == "12A");

  const auto zpl = service.buildZpl(item);
  assert(zpl.find("^FR^FDN-MOSFET^FS") != string::npos);
  assert(zpl.find("^FDIRLML6344TRPBF^FS") != string::npos);
  assert(zpl.find("2W (Ta)") == string::npos);
  assert(zpl.find("TO-263-3,") == string::npos);
  const auto mainField = zpl.find("^FDIRLML6344TRPBF^FS");
  const auto mainFont = zpl.rfind("^A0N,", mainField);
  const auto mainSize = stoi(zpl.substr(mainFont + 5));
  assert(mainSize >= 18);
  assert(mainSize <= 40);
  assert(estimateFont0Width("IRLML6344TRPBF", mainSize) <= 164);
  assert(zpl.find("^FO12,84^A0N,16,16^FR^FDTO-263-3^FS") != string::npos);
  assert(zpl.find("^FDDRAIN-SOURCE V^FS") != string::npos);
  assert(zpl.find("^FD30V^FS") != string::npos);
  assert(zpl.find("^FDDRAIN CURRENT^FS") != string::npos);
  assert(zpl.find("^FD12A^FS") != string::npos);
  // Two tiles fill one row, so the column rule stops after the first row.
  assert(zpl.find("^FO88,112^GB1,33,1^FS") != string::npos);
}

void testLongHeaderKeepsPartName() {
  LabelPrinterService service(make_unique<MockPrinterBackend>());
  InventoryItem longHeader;
  longHeader.partName = "Part number retained as the main value";
  longHeader.labelOverride = "Custom label beyond sixteen";
  const auto zpl = service.buildZpl(longHeader);
  assert(partShortDescription(longHeader) == "Custom label beyond sixteen");
  // The whole override is printed, upper-cased, not cut at sixteen characters.
  assert(zpl.find("^FR^FDCUSTOM LABEL BEYOND SIXTEEN^FS") != string::npos);
  assert(zpl.find("^FO7,0^GB236,22,22,B,4^FS") != string::npos);
}

void testDiodeParameterTiles() {
  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));

  InventoryItem diode;
  diode.id = "diode-1";
  diode.partName = "SS14";
  diode.manufacturer = "Diodes Inc.";
  diode.category = "Schottky Diodes";
  diode.parameters = {{"Forward Voltage", "0.38V"}, {"Reverse Voltage", "40V"}, {"Current", "1A"}};
  const auto diodePlan = service.buildLabelPlan(diode);
  assert(diodePlan.parameters.size() == 3);
  assert(diodePlan.parameters[0].caption == "REV. VOLTAGE");
  assert(diodePlan.parameters[0].value == "40V");
  assert(diodePlan.parameters[1].caption == "AVG CURRENT");
  assert(diodePlan.parameters[1].value == "1A");
  assert(diodePlan.parameters[2].caption == "FORWARD V.");
  assert(diodePlan.parameters[2].value == "380mV");

  InventoryItem connector;
  connector.id = "conn-1";
  connector.partName = "Board header";
  connector.manufacturer = "Harwin";
  connector.category = "Connectors";
  connector.parameters = {{"Pins", "8"}, {"Connector Type", "Header"}, {"Pitch", "2.54mm"}, {"Rows", "2"}};
  const auto connectorPlan = service.buildLabelPlan(connector);
  assert(connectorPlan.parameters.size() == 4);
  assert(labelTile(connectorPlan, "PINS") == "8");
  assert(labelTile(connectorPlan, "TYPE") == "Header");
  assert(labelTile(connectorPlan, "ROWS") == "2");
  assert(labelTile(connectorPlan, "PITCH") == "2.54mm");

  InventoryItem regulator;
  regulator.id = "reg-1";
  regulator.partName = "3.3V LDO";
  regulator.manufacturer = "Microchip";
  regulator.category = "Voltage Regulators";
  regulator.parameters = {{"Output Voltage", "3.3V"},
                          {"Voltage - Input", "5V"},
                          {"Output Current", "1A"},
                          {"Type", "LDO"}};
  const auto regulatorPlan = service.buildLabelPlan(regulator);
  assert(labelTile(regulatorPlan, "OUTPUT VOLTAGE") == "3.3V");
  assert(labelTile(regulatorPlan, "INPUT VOLTAGE") == "5V");
  assert(labelTile(regulatorPlan, "OUTPUT CURRENT") == "1A");
  assert(labelTile(regulatorPlan, "TYPE") == "LDO");

  InventoryItem crystal;
  crystal.id = "xtal-1";
  crystal.partName = "16MHz crystal";
  crystal.manufacturer = "Abracon";
  crystal.category = "Crystals";
  crystal.parameters = {{"Frequency", "16MHz"}, {"Load Capacitance", "18pF"}, {"ESR", "50Ohm"}};
  const auto crystalPlan = service.buildLabelPlan(crystal);
  assert(labelTile(crystalPlan, "FREQUENCY") == "16MHz");
  assert(labelTile(crystalPlan, "LOAD CAP.") == "18pF");
  assert(labelTile(crystalPlan, "ESR") == u8"50\u03A9");
}

void testCapacitorValueAndTiles() {
  LabelPrinterService service(make_unique<MockPrinterBackend>());

  // DigiKey-style MLCC: value as the main text, dielectric and voltage as tiles.
  InventoryItem mlcc;
  mlcc.id = "mlcc-1";
  mlcc.partName = "CAP CER 0.1UF 50V X7R 0402";
  mlcc.manufacturer = "Murata Electronics";
  mlcc.sku = "GRM155R71H104KE14D";
  mlcc.category = "Ceramic Capacitors";
  mlcc.machineCode = "14";
  mlcc.inventatoryId = "Inventatory:C-00014";
  mlcc.parameters = {{"Capacitance", "0.1 \u00B5F"},
                     {"Tolerance", "\u00B110%"},
                     {"Voltage - Rated", "50V"},
                     {"Temperature Coefficient", "X7R"},
                     {"Operating Temperature", "-55\u00B0C ~ 125\u00B0C"},
                     {"Package / Case", "0402 (1005 Metric)"},
                     {"Height - Seated (Max)", "-"},
                     {"Thickness (Max)", "0.022\" (0.55mm)"},
                     {"ESR (Equivalent Series Resistance)", "N/A"}};
  const auto mlccPlan = service.buildLabelPlan(mlcc, "R118-b2");
  assert(mlccPlan.mainIsMeasuredValue);
  // The shared unit rule: the prefix leaving 1 to 999 makes 0.1 uF read as 100 nF.
  assert(mlccPlan.mainValue == "100nF");
  assert(mlccPlan.mainTolerance == u8"\u00B110%");
  assert(mlccPlan.packageLine == "0402");
  assert(mlccPlan.manufacturerLine == "Murata Electronics");
  assert(mlccPlan.parameters.size() == 4);
  assert(labelTile(mlccPlan, "VOLTAGE") == "50V");
  assert(labelTile(mlccPlan, "DIELECTRIC") == "X7R");
  assert(labelTile(mlccPlan, "TEMPERATURE") == u8"-55 to 125\u00B0C");
  assert(labelTile(mlccPlan, "HEIGHT") == "0.55mm");
  assert(labelTile(mlccPlan, "ESR").empty());
  const auto mlccZpl = service.buildZpl(mlcc, "R118-b2");
  assert(mlccZpl.find("^FD-^FS") == string::npos);
  assert(mlccZpl.find("^FDN/A^FS") == string::npos);
  // Printers place labels about 10 dots low: nothing may extend below y 184,
  // and the QR symbol (drawn 10 dots below its origin) must clear the ID.
  for (const auto& zplLabel : {mlccZpl, service.buildZpl(mlcc)}) {
    for (auto at = zplLabel.find("^FO"); at != string::npos; at = zplLabel.find("^FO", at + 3)) {
      const auto comma = zplLabel.find(',', at);
      const auto fieldY = stoi(zplLabel.substr(comma + 1));
      const auto end = zplLabel.find("^FS", at);
      const auto field = zplLabel.substr(at, end - at);
      int fieldBottom = fieldY;
      if (const auto font = field.find("^A0N,"); font != string::npos) {
        fieldBottom = fieldY + stoi(field.substr(font + 5));
      } else if (const auto graphic = field.find("^GB"); graphic != string::npos) {
        fieldBottom = fieldY + stoi(field.substr(field.find(',', graphic) + 1));
      } else if (field.find("^BQN,2,3") != string::npos) {
        fieldBottom = fieldY + 10 + 21 * 3;
        const auto idField = zplLabel.find("^FDC-0014^FS");
        if (idField != string::npos) {
          const auto idOrigin = zplLabel.rfind("^FO", idField);
          assert(stoi(zplLabel.substr(zplLabel.find(',', idOrigin) + 1)) > fieldBottom);
        }
      }
      assert(fieldBottom <= 184);
    }
  }
  assert(mlccZpl.find("GRM155R71H104KE14D") == string::npos);
  // A long manufacturer name is cut to its leading word, not printed smaller.
  assert(mlccZpl.find("^FDMurata^FS") != string::npos);
  assert(mlccZpl.find("^FD100n^FS") != string::npos);
  assert(mlccZpl.find("^FDF^FS") != string::npos);
  assert(mlccZpl.find("^FDC-0014^FS") != string::npos);
  assert(mlccZpl.find("^FDLA,0014^FS") != string::npos);
  assert(mlccZpl.find("^FR^FDR118^FS") != string::npos);
  assert(mlccZpl.find("^FDB2^FS") != string::npos);

  // Supplier package names win over case aliases; nonstandard packages
  // fall back to the metric size.
  InventoryItem mosfet;
  mosfet.category = "MOSFETs";
  mosfet.manufacturer = "Alpha & Omega Semiconductor Inc.";
  mosfet.sku = "AO3400A";
  mosfet.parameters = {{"Package / Case", "TO-236-3, SC-59, SOT-23-3"},
                       {"Supplier Device Package", "SOT-23-3L"},
                       {"Drain to Source Voltage (Vdss)", "30 V"},
                       {"Current - Continuous Drain (Id) @ 25\u00B0C", "5.7A (Ta)"},
                       {"Rds On (Max) @ Id, Vgs", "26.5mOhm @ 5.8A, 10V"},
                       {"Vgs(th) (Max) @ Id", "1.45V @ 250\u00B5A"},
                       {"Gate Charge (Qg) (Max) @ Vgs", "7 nC @ 4.5 V"}};
  const auto mosfetPlan = service.buildLabelPlan(mosfet);
  assert(mosfetPlan.mainValue == "AO3400A");
  assert(!mosfetPlan.mainIsMeasuredValue);
  assert(mosfetPlan.packageLine == "SOT-23-3L");
  assert(mosfetPlan.parameters.size() == 4);
  assert(labelTile(mosfetPlan, "DRAIN-SOURCE V") == "30V");
  assert(labelTile(mosfetPlan, "DRAIN CURRENT") == "5.7A");
  assert(labelTile(mosfetPlan, "ON RESISTANCE") == u8"26.5m\u03A9");
  assert(labelTile(mosfetPlan, "GATE THRESHOLD") == "1.45V");
  assert(labelTile(mosfetPlan, "GATE CHARGE").empty());
  const auto mosfetZpl = service.buildZpl(mosfet);
  // A long manufacturer drops its corporate suffix instead of being cut.
  assert(mosfetZpl.find("^FDAlpha & Omega Semiconductor Inc.^FS") == string::npos);
  assert(mosfetZpl.find("^FDAlpha^FS") != string::npos);
  assert(mosfetZpl.find("Alpha &") == string::npos);

  InventoryItem inductor;
  inductor.category = "Fixed Inductors";
  inductor.manufacturer = "Bourns Inc.";
  inductor.parameters = {
      {"Inductance", "4.7 \u00B5H"},         {"Tolerance", "\u00B120%"},
      {"Current Rating (Amps)", "3A"},       {"Current - Saturation (Isat)", "3.6A"},
      {"DC Resistance (DCR)", "48mOhm Max"}, {"Shielding", "Shielded"},
      {"Package / Case", "Nonstandard"},     {"Size / Dimension", "0.157\" L x 0.157\" W (4.00mm x 4.00mm)"}};
  const auto inductorPlan = service.buildLabelPlan(inductor);
  assert(inductorPlan.mainValue == u8"4.7\u00B5H");
  assert(inductorPlan.packageLine == "4x4mm");
  assert(labelTile(inductorPlan, "RATED CURRENT") == "3A");
  assert(labelTile(inductorPlan, "SAT. CURRENT") == "3.6A");
  assert(labelTile(inductorPlan, "DC RESISTANCE") == u8"48m\u03A9");
  assert(labelTile(inductorPlan, "SHIELDING") == "Shielded");

  // ICs print the manufacturer part number rather than the distributor description.
  InventoryItem mcu;
  mcu.category = "Microcontrollers";
  mcu.partName = "IC MCU 32BIT 64KB FLASH 32LQFP";
  mcu.sku = "STM32G031K8T6";
  mcu.parameters = {{"Program Memory Size", "64KB (64K x 8)"}, {"RAM Size", "8K x 8"}};
  const auto mcuPlan = service.buildLabelPlan(mcu);
  assert(mcuPlan.mainValue == "STM32G031K8T6");
  assert(labelTile(mcuPlan, "FLASH / RAM") == "64KB/8K");

  // Parts without a manufacturer leave the line empty instead of repeating the name.
  InventoryItem anonymous;
  anonymous.partName = "Mystery board";
  assert(service.buildLabelPlan(anonymous).manufacturerLine.empty());

  // Tile values drop vendor qualifiers and marks.
  assert(labelTileValue("0.1W, 1/10W") == "100mW");
  assert(labelTileValue(u8"ARM\u00AE Cortex\u00AE-M0+") == "Cortex-M0+");
  assert(labelTileValue("1.7V ~ 3.6V") == "1.7 to 3.6V");
  assert(labelTileValue("2.7V ~ 5.5V") == "2.7 to 5.5V");
  assert(labelTileValue("8 ~ 12") == "8 to 12");
  assert(labelTileValue("500 mV @ 3 A") == "500mV");

  // Width fitting steps down, then shortens; nothing exceeds the box.
  const auto fits = fitFont0Text("SS34", 166, {40, 36});
  assert(fits.size == 40);
  assert(fits.text == "SS34");
  const auto steps = fitFont0Text("STM32G031K8T6", 166, {40, 36, 32, 28, 26, 24, 22});
  assert(steps.size < 40);
  assert(steps.text == "STM32G031K8T6");
  assert(steps.width <= 166);
  const auto shortened = fitFont0Text("A very long manufacturer name that cannot fit", 60, {16, 12});
  assert(shortened.size == 12);
  assert(shortened.width <= 60);
  assert(shortened.text.size() > 3);
  assert(shortened.text.compare(shortened.text.size() - 3, 3, "...") == 0);
  const auto utf8 = fitFont0Text(u8"\u03A9\u03A9\u03A9\u03A9\u03A9\u03A9\u03A9\u03A9", 20, {12});
  // At size 12, one omega plus the ellipsis (18 dots) fits in 20. A cut inside omega must fail.
  assert(utf8.size == 12);
  assert(utf8.width == 18);
  assert(utf8.text == u8"\u03A9...");
  assert(fitFont0Text("", 100, {12}).text.empty());
}

void testFont0TruncationMatchesSearch() {
  // Text that fits is returned unchanged, with its estimated width.
  const auto unchanged = fitFont0Text("SS34", 166, {40, 36});
  assert(unchanged.text == "SS34");
  assert(unchanged.size == 40);
  assert(unchanged.width == 85);

  // Longest prefix whose width plus "..." fits. The values must not change with the search.
  const auto manufacturer = fitFont0Text("A very long manufacturer name that cannot fit", 60, {16, 12});
  assert(manufacturer.text == "A very lon...");
  assert(manufacturer.size == 12);
  assert(manufacturer.width == 60);
  const auto part = fitFont0Text("Texas Instruments LM358 dual op-amp, 8-pin SOIC", 100, {16, 14, 12});
  assert(part.text == "Texas Instrumen...");
  assert(part.size == 12);
  assert(part.width == 95);
  const auto rack = fitFont0Text("R1234567890ABCDEF", 30, {17, 16, 15, 14, 13});
  assert(rack.text == "R1...");
  assert(rack.size == 13);
  assert(rack.width == 25);
  // A cut ending in a space is measured without it ("Wa Wb..." fits, "Wa Wb ..." would not).
  const auto spaced = fitFont0Text("Wa Wb Wc Wd", 50, {12});
  assert(spaced.text == "Wa Wb...");
  assert(spaced.size == 12);
  assert(spaced.width == 43);
  const auto spacedWide = fitFont0Text("MMM MMMM", 45, {12});
  assert(spacedWide.text == "MMM...");
  assert(spacedWide.width == 39);
  // Multi-byte characters are removed whole.
  const auto euro = fitFont0Text(u8"€€€€€€", 30, {12});
  assert(euro.text == u8"€€...");
  assert(euro.size == 12);
  assert(euro.width == 25);
  // When even the ellipsis is too wide, the bare ellipsis is returned.
  const auto nothingFits = fitFont0Text("abc", 2, {12});
  assert(nothingFits.text == "...");
  assert(nothingFits.size == 12);
  assert(nothingFits.width == 11);

  // A 1 MiB name must finish quickly and still fit the box, with the ellipsis at the end.
  string megabyte;
  while (megabyte.size() < (1u << 20)) megabyte += "Resistor 10k 1% 0603 MM ";
  megabyte.resize(1u << 20);
  const auto longName = fitFont0Text(megabyte, 166, {40, 36, 32, 28, 26, 24, 22});
  assert(longName.width <= 166);
  assert(longName.text.size() > 3);
  assert(longName.text.compare(0, 8, "Resistor") == 0);
  assert(longName.text.compare(longName.text.size() - 3, 3, "...") == 0);

  // The same for a 1 MiB name of two-byte characters: the cut never splits a character.
  string omegas;
  while (omegas.size() < (1u << 20)) omegas += u8"Ω";
  const auto longOmegas = fitFont0Text(omegas, 60, {12});
  assert(longOmegas.width <= 60);
  assert(longOmegas.size == 12);
  assert(longOmegas.text.compare(longOmegas.text.size() - 3, 3, "...") == 0);
  assert((longOmegas.text.size() - 3) % 2 == 0);

  // A 1 MiB string's estimate must not overflow: 78 hundredths per "M" at size 40.
  assert(estimateFont0Width(string(1u << 20, 'M'), 40) == 32715572);
}

void testLabelTextScannersAreLinear() {
  // Bracketed metric in a tile value; a non-matching suffix must not match.
  assert(labelTileValue("0.472\" (12.50 mm)") == "12.5mm");
  assert(labelTileValue("0.472\" (12.50 mmx)") != "12.5mm");

  // Size line: the leftmost "N mm x N mm" wins, and a fraction can start a later match.
  InventoryItem footprint;
  footprint.parameters = {{"Size / Dimension", "0.157\" L x 0.157\" W (4.00mm x 4.00mm)"}};
  assert(label_printer_detail::shortPackageLine(footprint) == "4x4mm");
  footprint.parameters = {{"Size / Dimension", "2.50 mm X 1.00mm"}};
  assert(label_printer_detail::shortPackageLine(footprint) == "2.5x1mm");
  footprint.parameters = {{"Size / Dimension", "1.2.5 mm x 3mm"}};
  assert(label_printer_detail::shortPackageLine(footprint) == "2.5x3mm");

  // Unit checks (the tile for a rated voltage): accepted units and rejected trailing letters.
  const auto voltageTile = [](const string& rated) {
    InventoryItem capacitor;
    capacitor.category = "Aluminum Electrolytic Capacitors";
    capacitor.parameters = {{"Capacitance", u8"100 µF"}, {"Voltage - Rated", rated}};
    LabelPrinterService service(make_unique<MockPrinterBackend>());
    return labelTile(service.buildLabelPlan(capacitor), "VOLTAGE");
  };
  assert(!voltageTile("16 V").empty());
  assert(!voltageTile("16V").empty());
  assert(!voltageTile("16 VDC").empty());
  assert(!voltageTile("16 Vdc").empty());
  assert(voltageTile("16 VDCX").empty());
  assert(voltageTile("16 Vx").empty());
  assert(voltageTile("16 F").empty());
  assert(voltageTile("V16").empty());

  // Hostile inputs must return quickly, without recursion, and without a match.
  const string digits(1000000, '7');
  assert(labelTileValue("\"(" + digits + ")").find("mm") == string::npos);
  footprint.parameters = {{"Size / Dimension", digits}};
  assert(label_printer_detail::shortPackageLine(footprint).find("mm") == string::npos);
  footprint.parameters = {{"Size / Dimension", digits + " mm x 2mm"}};
  const auto longSize = label_printer_detail::shortPackageLine(footprint);
  // A size too long for the line is left off rather than clipped, so the line is empty or whole.
  assert(longSize.size() <= 12);
  assert(longSize.find("...") == string::npos);
  assert(voltageTile(digits).empty());
  assert(voltageTile("1" + string(1000000, ' ')).empty());
}

void testParameterLabelMatchingIgnoresNonAscii() {
  // A parameter name without ASCII letters/digits must not match every lookup.
  assert(!parameterLabelMatches("\xE7\x94\xB5\xE5\xAE\xB9", "Package"));  // CJK name
  assert(!parameterLabelMatches("Package", "\xE7\x94\xB5\xE5\xAE\xB9"));
  assert(!parameterLabelMatches("", "Package"));
  assert(parameterLabelMatches("Package / Case", "Package"));
  assert(parameterLabelMatches("Capacitance", "capacitance"));
}

// Spelled-out captions are the point of the standard names, so each must print whole in a tile.
void testLabelCaptionsFitWhole() {
  for (const auto& [shortForm, text] : label_printer_detail::standardParameterCaptions()) {
    const auto fitted = label_printer_detail::fitFont0Text(text, label_printer_detail::kLabelTileWidth, {12, 11, 10});
    if (fitted.text != text) std::cerr << "CAPTION CUT " << shortForm << " -> " << text << "\n";
    assert(fitted.text == text);
  }
  assert(label_printer_detail::standardParameterCaption("Z") == "IMPEDANCE");
  assert(label_printer_detail::standardParameterCaption("UNLISTED") == "UNLISTED");
}

void testLabelSpecificParameterNamesWin() {
  using inventatory::label_printer_detail::shortParameterLabel;
  // Each name contains a general word whose rule must not claim it first.
  assert(shortParameterLabel("Load Capacitance") == "CL");
  assert(shortParameterLabel("Peak Pulse Power") == "Ppp");
  assert(shortParameterLabel("Temperature Coefficient") == "Tempco");
  assert(shortParameterLabel("Clock Frequency") == "Clk");
  assert(shortParameterLabel("Capacitance") == "C");
  assert(shortParameterLabel("Power (Watts)") == "Pwr");
  assert(shortParameterLabel("Operating Temperature") == "Temp");
  assert(shortParameterLabel("Frequency") == "F");
}

#ifndef _WIN32
// lpstat reads a name that starts with a dash as an option, for example to ask another computer.
void testAPrinterNameIsNotAnOption() {
  const auto backend = createPlatformPrinterBackend();
  assert(backend->probePrinter("-h").message == "Choose your label printer first");
  string error;
  assert(!backend->sendRawJob("-h", "label", "^XA^XZ", &error));
  assert(error == "the label can't be printed like this");
}
#endif

}  // namespace

void inventatory_test::registerLabelTests(TestList& tests) {
  tests.add("label", "LabelTextScannersAreLinear", testLabelTextScannersAreLinear);
  tests.add("label", "CompactPartNameWrapping", testCompactPartNameWrapping);
  tests.add("label", "PackageAndMosfetTiles", testPackageAndMosfetTiles);
  tests.add("label", "LongHeaderKeepsPartName", testLongHeaderKeepsPartName);
  tests.add("label", "DiodeParameterTiles", testDiodeParameterTiles);
  tests.add("label", "CapacitorValueAndTiles", testCapacitorValueAndTiles);
  tests.add("label", "Font0TruncationMatchesSearch", testFont0TruncationMatchesSearch);
  tests.add("label", "ParameterLabelMatchingIgnoresNonAscii", testParameterLabelMatchingIgnoresNonAscii);
  tests.add("label", "LabelSpecificParameterNamesWin", testLabelSpecificParameterNamesWin);
  tests.add("label", "LabelsReadTmeValues", testLabelsReadTmeValues);
  tests.add("label", "LabelHeaderUsesFullNameAndKeepsLogoGap", testLabelHeaderUsesFullNameAndKeepsLogoGap);
  tests.add("label", "LabelTilesIgnoreRecordOrder", testLabelTilesIgnoreRecordOrder);
  tests.add("label", "LabelTilesFollowConcepts", testLabelTilesFollowConcepts);
  tests.add("label", "ParameterNamesStayApart", testParameterNamesStayApart);
  tests.add("label", "PackageLineIsNeverClipped", testPackageLineIsNeverClipped);
  tests.add("label", "LabelCaptionsFitWhole", testLabelCaptionsFitWhole);
#ifndef _WIN32
  tests.add("label", "APrinterNameIsNotAnOption", testAPrinterNameIsNotAnOption);
#endif
}
