// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Reading a parts list: KiCad, EasyEDA and Altium files, values and packages.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/BomFixtures.h"
#include "support/TestRegistry.h"

#include "core/bom/BomMatch.h"
#include "core/bom/BomVendorMatch.h"
#include "core/inventory/Inventory.h"
#include "import/altium/AltiumBom.h"
#include "import/bom/BomImport.h"
#include "import/csv/CsvFormat.h"
#include "import/csv/CsvReader.h"
#include "import/easyeda/EasyEdaBom.h"
#include "import/kicad/KicadBom.h"

#include <chrono>

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

void testKicadBomQuantityAndDuplicateDesignators() {
  // Quantity 1 for two designators: plan both and ask for confirmation, as Altium and EasyEDA do.
  const auto conflict = parseKicadBomText("Reference,Value,Footprint,Quantity\nR1 R2,10k,R_0603,1\n", "q");
  assert(conflict.ok);
  assert(conflict.lines.size() == 1);
  assert(conflict.lines.front().quantityPerBoard == 2);
  assert(conflict.lines.front().quantityConflict);
  assert(conflict.warnings.size() == 1);

  // A designator on two rows would be bought twice: the file is refused.
  const auto duplicate = parseKicadBomText("Reference,Value,Footprint,Quantity\nR1,10k,R_0603,1\nR1,1k,R_0603,1\n",
                                           "d");
  assert(!duplicate.ok);
  assert(duplicate.error.find("R1") != string::npos);
}

void testKicadBomParsing() {
  const auto bom = parseKicadBomText(kicadBom, "Astro Arrow");
  assert(bom.ok);
  assert(bom.projectName == "Astro Arrow");
  // Seven orderable rows: the REF** test-point row is excluded.
  assert(bom.lines.size() == 7);
  assert(bom.notBought.size() == 1);
  assert(bom.lines.front().designators.size() == 6);
  assert(bom.lines.front().designators.front() == "C1");
  assert(bom.lines.front().designators.back() == "C25");
  assert(bom.lines.front().quantityPerBoard == 6);
  assert(bom.lines.front().designation == "1uF");
  assert(bom.lines.front().footprint == "C_0603_1608Metric");
  // Lenient quote recovery keeps this row from swallowing the rest of the file.
  const auto epaper = find_if(bom.lines.begin(), bom.lines.end(), [](const BomLine& line) {
    return !line.designators.empty() && line.designators.front() == "U2";
  });
  assert(epaper != bom.lines.end());
  assert(epaper->designation == "2.13\" ePaper");
  assert(epaper->quantityPerBoard == 1);

  assert(isNonOrderableDesignator("REF**", "TestPoint_Bridge"));
  assert(isNonOrderableDesignator("H1", "MountingHole_3.2mm"));
  assert(isNonOrderableDesignator("TP4", ""));
  assert(!isNonOrderableDesignator("U3", "ESP32-S3-WROOM-1"));
  assert(!isNonOrderableDesignator("HDR1", "PinHeader_1x04"));

  assert(projectNameFromPath("C:/tmp/Astro_Arrow_PCB_R1_2.1.csv") == "Astro Arrow PCB R1 2.1");

  const auto inferred = parseKicadBomText("Designator,Designation\nR1 R2,10k\n", "inferred");
  assert(inferred.ok);
  assert(inferred.lines.front().quantityPerBoard == 2);
  const auto malformed = parseKicadBomText("Designator,Designation,Quantity\nR1 R2,10k,two\n", "malformed");
  assert(!malformed.ok);
  assert(!malformed.warnings.empty());
  const auto explicitQuantity = parseKicadBomText("Designator,Designation,Quantity\nR1 R2,10k,7\n", "explicit");
  assert(explicitQuantity.ok);
  assert(explicitQuantity.lines.front().quantityPerBoard == 7);

  // A part row without a value is reported and skipped; the rest of the BOM still imports.
  const auto noValue = parseKicadBomText("Designator,Designation,Footprint\nR1,10k,R_0603\nC1 C2,,C_0603\n",
                                         "no value");
  assert(noValue.ok);
  assert(noValue.lines.size() == 1U);
  assert(noValue.warnings.size() == 1U);
  assert(noValue.warnings.front() == "Row 3: no value for C1,C2");
  // A non-orderable row without a value is still only a warning.
  const auto holeNoValue =
      parseKicadBomText("Designator,Designation,Footprint\nR1,10k,R_0603\nH1,,MountingHole_3.2mm\n", "hole");
  assert(holeNoValue.ok);
  assert(holeNoValue.lines.size() == 1U);
  assert(holeNoValue.notBought.size() == 1U);
  assert(holeNoValue.notBought.front() == "Row 3: H1 is nothing you buy");
  // A row with no designators is not a part and is still skipped.
  const auto blankRow = parseKicadBomText("Designator,Designation\nR1,10k\n,\n", "blank");
  assert(blankRow.ok);
  assert(blankRow.lines.size() == 1U);
  assert(blankRow.warnings.empty());
}

void testKicadBomAnyLanguage() {
  // A KiCad set to Polish names the columns Id;Oznaczenie;Footprint;Liczba;Oznaczenie (twice). The columns are
  // found from their cells, not their names.
  const string polish =
      "\"Id\";\"Oznaczenie\";\"Footprint\";\"Liczba\";\"Oznaczenie\";\"Dostawca i numer artykułu\";\n"
      "1;\"C1, C5, C7\";\"C_0603_1608Metric\";3;\"100nF\";;;\n"
      "2;\"J1\";\"PinHeader_1x02_P1.27mm_Vertical\";1;\"RESET\";;;\n"
      "3;\"R2, R6\";\"R_0603_1608Metric\";2;\"10k\";;;\n"
      "4;\"U1\";\"SOIC-8_5.3x5.3mm_P1.27mm\";1;\"W25Q128JVSIQ\";;;\n";
  assert(detectCsvFormat(polish) == CsvFormat::KicadBom);
  const auto bom = parseBomText(polish, "Polish");
  assert(bom.ok);
  assert(bom.lines.size() == 4U);
  assert(bom.lines.front().designators.size() == 3U);
  assert(bom.lines.front().designation == "100nF");
  assert(bom.lines.front().footprint == "C_0603_1608Metric");
  assert(bom.lines.front().quantityPerBoard == 3);
  assert(bom.lines.back().designation == "W25Q128JVSIQ");

  // Columns in another order, with a datasheet link column and no quantity.
  const auto reordered = parseBomText(
      "Wartość,Karta,Obudowa,Elementy\n"
      "10k,https://x/y.pdf,R_0603,\"R1 R2 R3\"\n"
      "1uF,https://x/z.pdf,C_0603,C4\n",
      "order");
  assert(reordered.ok && reordered.lines.size() == 2U);
  assert(reordered.lines.front().designation == "10k");
  assert(reordered.lines.front().quantityPerBoard == 3);

  // The real export that failed on 2026-11-23.
  string exported;
  string error;
  assert(readCsvFile(filesystem::path(Inventatory_TEST_SOURCE_DIR) / "tests" / "fixtures" / "kicad-polish-headers.csv",
                     exported, error));
  const auto real = parseKicadBomText(exported, "kicad polish headers");
  assert(real.ok);
  assert(real.lines.size() == 51U);  // JP1 is a solder jumper, not a part to buy
  assert(real.warnings.empty());
  assert(real.notBought.size() == 1U);
}

void testElectricalValueParsing() {
  const auto value = [](const string& text, ValueKind expected) {
    ValueKind kind = ValueKind::None;
    const auto parsed = parseElectricalValue(text, kind);
    assert(parsed.has_value());
    assert(kind == expected);
    return *parsed;
  };
  const auto near = [](double lhs, double rhs) { return fabs(lhs - rhs) <= fabs(rhs) * 1e-9 + 1e-18; };

  assert(near(value("1uF", ValueKind::Capacitance), 1e-6));
  assert(near(value("100nF", ValueKind::Capacitance), 1e-7));
  assert(near(value("0.01uF", ValueKind::Capacitance), 1e-8));
  assert(near(value("330nF", ValueKind::Capacitance), 3.3e-7));
  assert(near(value("0.47uF", ValueKind::Capacitance), 4.7e-7));
  assert(near(value("22uF", ValueKind::Capacitance), 2.2e-5));
  assert(near(value("10K", ValueKind::Resistance), 1e4));
  assert(near(value("500k", ValueKind::Resistance), 5e5));
  assert(near(value("2M", ValueKind::Resistance), 2e6));
  // Under an explicit ohm unit a lowercase m is milli and only an uppercase M is mega.
  assert(near(value("10mOhm", ValueKind::Resistance), 1e-2));
  assert(near(value("0.01R", ValueKind::Resistance), 1e-2));
  assert(near(value("10 MOhms", ValueKind::Resistance), 1e7));
  assert(near(value("10MOhm", ValueKind::Resistance), 1e7));
  // The micro and ohm signs read as the ASCII units.
  assert(near(value("0.1\xC2\xB5"
                    "F",
                    ValueKind::Capacitance),
              1e-7));
  assert(near(value("0.1\xCE\xBC"
                    "F",
                    ValueKind::Capacitance),
              1e-7));
  assert(near(value("10k\xCE\xA9", ValueKind::Resistance), 1e4));
  assert(near(value("10m\xE2\x84\xA6", ValueKind::Resistance), 1e-2));
  assert(near(value("280R", ValueKind::Resistance), 280.0));
  assert(near(value("270 ohm", ValueKind::Resistance), 270.0));
  // Leading R is RKM notation for a sub-ohm value.
  assert(near(value("R280", ValueKind::Resistance), 0.28));
  assert(near(value("4R7", ValueKind::Resistance), 4.7));
  assert(near(value("4.7uH", ValueKind::Inductance), 4.7e-6));
  assert(near(value("32.768KHz", ValueKind::Frequency), 32768.0));

  ValueKind kind = ValueKind::None;
  assert(!parseElectricalValue("ESP32-S3-WROOM-1", kind).has_value());
  assert(!parseElectricalValue("RGBW_Strip", kind).has_value());
  assert(!parseElectricalValue("", kind).has_value());

  // Real RKM resistor notation keeps working.
  assert(near(value("4R7", ValueKind::Resistance), 4.7));
  assert(near(value("4K7", ValueKind::Resistance), 4700.0));
  assert(near(value("2M2", ValueKind::Resistance), 2.2e6));
  assert(near(value("100", ValueKind::Resistance), 100.0));
  assert(near(value("4.7mF", ValueKind::Capacitance), 4.7e-3));
  // Unitless designations, package codes and capacitor markers are not ohms.
  assert(!parseElectricalValue("M3", kind).has_value());
  assert(!parseElectricalValue("M4", kind).has_value());
  assert(!parseElectricalValue("K4", kind).has_value());
  assert(!parseElectricalValue("G1", kind).has_value());
  assert(!parseElectricalValue("U1", kind).has_value());
  assert(!parseElectricalValue("4u7", kind).has_value());
  assert(!parseElectricalValue("4n7", kind).has_value());
  assert(!parseElectricalValue("100n", kind).has_value());
  assert(!parseElectricalValue("1e3", kind).has_value());
  for (const char* chipCode : {"0402", "0603", "0805", "1206", "1210", "2010", "2512", "01005"}) {
    assert(!parseElectricalValue(chipCode, kind).has_value());
  }
  assert(near(value("4u7F", ValueKind::Capacitance), 4.7e-6));

  assert(looksLikePartNumber("ESP32-S3-WROOM-1"));
  assert(looksLikePartNumber("AP63203WU"));
  assert(!looksLikePartNumber("100nF"));
  assert(!looksLikePartNumber("10K"));
}

void testPackageFromFootprint() {
  assert(packageFromFootprint("C_0603_1608Metric") == "0603");
  assert(packageFromFootprint("R_0603_1608Metric") == "0603");
  assert(packageFromFootprint("LED_0603_1608Metric_Pad1.05x0.95mm_HandSolder") == "0603");
  assert(packageFromFootprint("Fuse_1206_3216Metric") == "1206");
  assert(packageFromFootprint("TSOT-23-6") == "TSOT-23-6");
  assert(packageFromFootprint("D_SOD-123") == "SOD-123");
  assert(packageFromFootprint("D_SMA_Handsoldering") == "SMA");
  assert(packageFromFootprint("R_Axial_DIN0207_L6.3mm_D2.5mm_P7.62mm_Horizontal") == "Axial");
  assert(packageFromFootprint("SOIC-8_3.9x4.9mm_P1.27mm") == "SOIC-8");
  assert(packageFromFootprint("HTSSOP-16-1EP_4.4x5mm_P0.65mm_EP3.4x5mm") == "HTSSOP-16-1EP");
  assert(packageFromFootprint("CP_Radial_D5.0mm_P2.50mm") == "Radial 5.0mm");
  assert(packageFromFootprint("JST_PH_B3B-PH-K_1x03_P2.00mm_Vertical") == "JST PH 3");
  assert(packageFromFootprint("") == "");

  assert(packageMatches("0603", "0603 (1608 Metric)"));
  assert(!packageMatches("0603", "0805"));
  assert(packageMatches("SOT-23-6", "SOT-23-6"));
  // Short tokens must not match by substring, or "TO" would swallow the world.
  assert(!packageMatches("TO", "TO-220-3"));
  assert(!packageMatches("0603", ""));
}

void testEasyEdaAndIpcPackageNames() {
  // EasyEDA and JLCPCB footprints lead with the chip code.
  assert(packageFromFootprint("R0402") == "0402");
  assert(packageFromFootprint("C0402") == "0402");
  assert(packageFromFootprint("C0402_NEW") == "0402");
  assert(packageFromFootprint("C0603") == "0603");
  // IPC-7351 names carry the metric size between the letters and an X.
  assert(packageFromFootprint("CAPC1608X90N") == "0603");
  assert(packageFromFootprint("RESC2012X70N") == "0805");
  assert(packageFromFootprint("CAPC3216X180N") == "1206");
  // Other packages keep the name KiCad and EasyEDA give them.
  assert(packageFromFootprint("SOT-23-3") == "SOT-23-3");
  assert(packageFromFootprint("LED-SMD_L3.5-W3.5-P1.10-BR") == "LED-SMD");
  assert(packageFromFootprint("CASTELLATED_PAD_2") == "CASTELLATED");

  // The EasyEDA footprint of a chip matches the same chip in stock, and not another size.
  assert(packageMatches(packageFromFootprint("R0402"), "0402 (1005 Metric)"));
  assert(packageMatches(packageFromFootprint("CAPC1608X90N"), "0603 (1608 Metric)"));
  assert(!packageMatches(packageFromFootprint("C0402"), "0603 (1608 Metric)"));
  assert(!packageMatches("0402", "0201 (0603 Metric)"));
  // Chip codes must be the same chip, not merely contain the same digits.
  assert(packageMatches("0603", "0603 (1608 Metric)"));
  assert(!packageMatches("0603", "0805 (2012 Metric)"));
}

// Stock covering the KiCad matching cases: value, package and part number.
vector<InventoryItem> characterisationStock() {
  InventoryItem cap;
  cap.id = "cap-100nf-0603";
  cap.partName = "CAP CER 100NF 50V X7R 0603";
  cap.category = "Capacitors";
  cap.quantity = 340;
  cap.parameters = {{"Capacitance", "100 nF"}, {"Package / Case", "0603 (1608 Metric)"}};

  InventoryItem wrongPackage = cap;
  wrongPackage.id = "cap-100nf-0805";
  wrongPackage.partName = "CAP CER 100NF 50V X7R 0805";
  wrongPackage.quantity = 9000;
  wrongPackage.parameters = {{"Capacitance", "100 nF"}, {"Package / Case", "0805 (2012 Metric)"}};

  InventoryItem noPackage = cap;
  noPackage.id = "cap-100nf-unknown";
  noPackage.partName = "Bulk 100nF";
  noPackage.quantity = 5;
  noPackage.parameters = {{"Capacitance", "100 nF"}};

  InventoryItem oneMicro = cap;
  oneMicro.id = "cap-1uf-0603";
  oneMicro.partName = "CAP CER 1UF 25V X7R 0603";
  oneMicro.quantity = 1;
  oneMicro.parameters = {{"Capacitance", "1 uF"}, {"Package / Case", "0603 (1608 Metric)"}};

  InventoryItem module;
  module.id = "esp32-module";
  module.partName = "IC RF TXRX+MCU MODULE";
  module.category = "Integrated Circuits";
  module.quantity = 7;
  module.sku = "ESP32-S3-WROOM-1-N16R8";

  InventoryItem exactModule;
  exactModule.id = "esp32-exact";
  exactModule.partName = "Espressif module";
  exactModule.category = "Integrated Circuits";
  exactModule.quantity = 1;
  exactModule.sku = "ESP32-S3-WROOM-1";

  return {cap, wrongPackage, noPackage, oneMicro, module, exactModule};
}

// One line per BOM match: key, quantities, chosen item, candidates with scores, and the totals.
string describeBomAnalysis(const BomAnalysis& analysis) {
  string text;
  for (const auto& match : analysis.matches) {
    const auto& line = analysis.lines[match.lineIndex];
    text += bomLineKey(line) + " | needed " + to_string(match.needed) + " | available " + to_string(match.available) +
            " | sufficient " + (match.sufficient ? "yes" : "no") + " | chosen " + match.chosenItemId() + " |";
    for (const auto& candidate : match.candidates) text += " " + candidate.itemId + ":" + to_string(candidate.score);
    text += "\n";
  }
  text += "ready " + to_string(analysis.readyCount) + " short " + to_string(analysis.shortCount) + " pieces " +
          to_string(analysis.totalPieces) + "\n";
  return text;
}

void testKicadBomCharacterisation() {
  // KiCad lines have no supplier identity, so a change here loses saved answers unless the store brings them along.
  // Intended changes: the 100nF line now needs confirmation (two equal parts), and "esp32-module"
  // is not a candidate, since a part number matches a whole word, not a substring of "...-N16R8".
  const auto bom = parseKicadBomText(kicadBom, "Astro Arrow");
  const auto analysis = analyzeBom(bom, characterisationStock(), 1, {});
  const string expected =
      R"SNAP(1uf|c06031608metric | needed 6 | available 1 | sufficient no | chosen cap-1uf-0603 | cap-1uf-0603:90
100nf|c06031608metric | needed 2 | available 340 | sufficient no | chosen cap-100nf-0603 | cap-100nf-0603:90 cap-100nf-unknown:70
0.01uf|c06031608metric | needed 1 | available 0 | sufficient no | chosen  |
100uf|cpradiald50mmp250mm | needed 2 | available 0 | sufficient no | chosen  |
10k|r06031608metric | needed 1 | available 0 | sufficient no | chosen  |
2.13epaper|jstphb8bphk1x08p200mmvertical | needed 1 | available 0 | sufficient no | chosen  |
esp32s3wroom1|esp32s3wroom1 | needed 1 | available 1 | sufficient yes | chosen esp32-exact | esp32-exact:100
ready 1 short 5 pieces 14
)SNAP";
  const string actual = describeBomAnalysis(analysis);
  if (actual != expected) {
    fputs(actual.c_str(), stderr);
    assert(false);
  }
}

// Synthetic EasyEDA Standard BOM: UTF-8 with a byte order mark, tab delimited, quoted cells.
// The Ohm sign is U+03A9 (bytes CE A9), as EasyEDA writes it.
const string easyedaBom =
    "\xEF\xBB\xBF"
    "ID\tName\tDesignator\tFootprint\tQuantity\tSupplier\tSupplier Part\tPrice\n"
    "\"1\"\t\"100nF\"\t\"C1,C3,C4,C6\"\t\"C0402\"\t\"4\"\t\"LCSC\"\t\"C60474\"\t\"0.001\"\n"
    "\"2\"\t\"10k\xCE\xA9\"\t\"R1\"\t\"R0402\"\t\"1\"\t\"LCSC\"\t\"C25744\"\t\"0.001\"\n"
    "\"3\"\t\"Castellated_Pad x1\"\t\"+5V,GND,BI\"\t\"CASTELLATED_PAD_2\"\t\"3\"\t\"\"\t\"\"\t\"\"\n"
    "\"4\"\t\"ESP32-S3-WROOM-1\"\t\"U1\"\t\"ESP32-S3-WROOM-1\"\t\"1\"\t\"DigiKey\"\t\"1965-ESP32S3\"\t\"5.50\"\n";

void testEasyEdaBomParsing() {
  assert(detectCsvFormat(easyedaBom) == CsvFormat::EasyEdaBom);
  const auto bom = parseBomText(easyedaBom, "Rydful");
  assert(bom.ok);
  assert(bom.projectName == "Rydful");
  // Three orderable rows; the castellated pads lack a supplier part, so nobody buys them.
  assert(bom.lines.size() == 3);
  assert(bom.notBought.size() == 1);
  assert(bom.notBought.front().find("Castellated_Pad x1 is nothing you buy") != string::npos);

  const auto& capacitors = bom.lines[0];
  assert(capacitors.designators == (vector<string>{"C1", "C3", "C4", "C6"}));
  assert(capacitors.quantityPerBoard == 4);
  assert(capacitors.designation == "100nF");
  assert(capacitors.footprint == "C0402");
  assert(capacitors.supplier == "LCSC");
  assert(capacitors.supplierPartNumber == "C60474");
  assert(capacitors.manufacturerPartNumber.empty());
  assert(!capacitors.quantityConflict);

  assert(bom.lines[1].designation == "10k\xCE\xA9");
  assert(bom.lines[1].footprint == "R0402");
  ValueKind kind = ValueKind::None;
  const auto resistance = parseElectricalValue(bom.lines[1].designation, kind);
  assert(resistance.has_value());
  assert(kind == ValueKind::Resistance);
  assert(fabs(*resistance - 10000.0) < 1e-6);

  const auto& module = bom.lines[2];
  assert(module.supplier == "DigiKey");
  assert(module.supplierPartNumber == "1965-ESP32S3");
  assert(module.designators == vector<string>{"U1"});
}

void testEasyEdaBomRefusesAmbiguousRows() {
  const string header = "Name\tDesignator\tFootprint\tQuantity\tSupplier Part\n";

  // A repeated designator would count one physical part twice, so the whole file is refused.
  const auto duplicate = parseEasyEdaBomText(header + "100nF\tC1,C2\tC0402\t2\tC60474\n" +
                                                 "10k\tC2\tR0402\t1\tC25744\n",
                                             "duplicate");
  assert(!duplicate.ok);
  assert(duplicate.error.find("Designator C2 is in the rows 2 and 3") != string::npos);

  // A row without a name or designator cannot be placed or priced, so it is refused, not dropped.
  const auto noName = parseEasyEdaBomText(header + "\tR1\tR0402\t1\tC25744\n", "no name");
  assert(!noName.ok);
  assert(noName.error.find("the value is missing for R1") != string::npos);
  const auto noDesignator = parseEasyEdaBomText(header + "10k\t\tR0402\t1\tC25744\n", "no designator");
  assert(!noDesignator.ok);
  assert(noDesignator.error.find("the reference is missing") != string::npos);

  // A quantity that is not a whole number means the export is damaged.
  const auto badQuantity = parseEasyEdaBomText(header + "10k\tR1\tR0402\ttwo\tC25744\n", "bad quantity");
  assert(!badQuantity.ok);
  assert(badQuantity.error.find("isn't a whole number") != string::npos);

  const auto noNameColumn = parseEasyEdaBomText("Designator\tFootprint\tQuantity\nR1\tR0402\t1\n", "no column");
  assert(!noNameColumn.ok);
  assert(noNameColumn.error.find("one of the columns Name") != string::npos);

  // A mismatched Quantity stays visible; demand is never less than the designators placed.
  const auto mismatch = parseEasyEdaBomText(header + "10k\tR1,R2,R3\tR0402\t2\tC25744\n", "mismatch");
  assert(mismatch.ok);
  assert(mismatch.lines.size() == 1);
  assert(mismatch.lines.front().quantityConflict);
  assert(mismatch.lines.front().quantityPerBoard == 3);
  assert(mismatch.warnings.size() == 1);

  const auto matching = parseEasyEdaBomText(header + "10k\tR1,R2\tR0402\t2\tC25744\n", "matching");
  assert(matching.ok);
  assert(!matching.lines.front().quantityConflict);
  assert(matching.lines.front().quantityPerBoard == 2);
}

void testEasyEdaRowWithPartNumberKept() {
  const string header = "Name\tDesignator\tFootprint\tQuantity\tSupplier\tSupplier Part\n";
  // A row with an LCSC part number is kept; the same row without one is skipped with a warning.
  const string rowWithPart = header + "Standoff M3\tH1\tMountingHole_3.2mm\t1\tLCSC\tC12345\n";
  const auto bomKept = parseEasyEdaBomText(rowWithPart, "kept");
  assert(bomKept.ok);
  assert(bomKept.lines.size() == 1);
  assert(bomKept.warnings.empty());
  assert(bomKept.lines.front().designators == vector<string>{"H1"});
  assert(bomKept.lines.front().supplierPartNumber == "C12345");
  assert(bomKept.lines.front().supplier == "LCSC");

  const string rowWithoutPart = header + "Standoff M3\tH1\tMountingHole_3.2mm\t1\t\t\n";
  const auto bomSkipped = parseEasyEdaBomText(rowWithoutPart, "skipped");
  assert(!bomSkipped.ok);
  assert(bomSkipped.lines.empty());
  assert(bomSkipped.notBought.size() == 1);
  assert(bomSkipped.notBought.front().find("Standoff M3 is nothing you buy") != string::npos);

  // With another orderable row, the BOM succeeds, keeps that row, and warns.
  const string mixed = rowWithoutPart + "10k\tR1\tR0402\t1\tLCSC\tC25744\n";
  const auto bomMixed = parseEasyEdaBomText(mixed, "mixed");
  assert(bomMixed.ok);
  assert(bomMixed.lines.size() == 1);
  assert(bomMixed.lines.front().designators == vector<string>{"R1"});
  assert(bomMixed.notBought.size() == 1);
  assert(bomMixed.notBought.front().find("Standoff M3 is nothing you buy") != string::npos);
}

void testEasyEdaProDialectDetectionAndParsing() {
  const string proBom =
      "No.,Quantity,Comment,Designator,Footprint,Value,Manufacturer Part,Manufacturer,Supplier Part,Supplier\n"
      "1,1,100nF 50V,C1,0402,100nF,CL05B104KO5NNNC,Samsung,C60474,LCSC\n"
      "2,2,10k 1%,R1 R2,0402,10k,RC0402FR-0710KL,Yageo,C25744,LCSC\n";

  // Detected as EasyEdaBom before KiCad
  assert(detectCsvFormat(proBom) == CsvFormat::EasyEdaBom);

  // Parsed with part numbers and value priority (Value over Comment)
  const auto bom = parseEasyEdaBomText(proBom, "ProProject");
  assert(bom.ok);
  assert(bom.lines.size() == 2);
  assert(bom.lines[0].designators == vector<string>{"C1"});
  assert(bom.lines[0].designation == "100nF");
  assert(bom.lines[0].footprint == "0402");
  assert(bom.lines[0].manufacturerPartNumber == "CL05B104KO5NNNC");
  assert(bom.lines[0].supplierPartNumber == "C60474");
  assert(bom.lines[0].supplier == "LCSC");
  assert(bom.lines[0].quantityPerBoard == 1);

  assert(bom.lines[1].designators == vector<string>{"R1", "R2"});
  assert(bom.lines[1].designation == "10k");
  assert(bom.lines[1].manufacturerPartNumber == "RC0402FR-0710KL");
  assert(bom.lines[1].supplierPartNumber == "C25744");
  assert(bom.lines[1].quantityPerBoard == 2);

  // Rejects a duplicated designator across rows
  const string duplicateProBom = proBom + "3,1,100nF,C1,0402,100nF,CL05B104KO5NNNC,Samsung,C60474,LCSC\n";
  const auto duplicate = parseEasyEdaBomText(duplicateProBom, "DuplicatePro");
  assert(!duplicate.ok);
  assert(duplicate.error.find("Designator C1 is in the rows 2 and 4") != string::npos);

  // Plain KiCad header files without part-number columns are still KicadBom
  const string plainKicad =
      "Designator,Footprint,Value,Quantity\n"
      "C1,C_0402,100nF,1\n";
  assert(detectCsvFormat(plainKicad) == CsvFormat::KicadBom);
  assert(detectCsvFormat(kicadBom) == CsvFormat::KicadBom);

  const string kicadWithComment =
      "Reference,Footprint,Comment,Quantity\n"
      "R1,R_0402,10k,1\n";
  assert(detectCsvFormat(kicadWithComment) == CsvFormat::KicadBom);
}

void testBomDialectDetection() {
  assert(detectCsvFormat(kicadBom) == CsvFormat::KicadBom);
  assert(detectCsvFormat(easyedaBom) == CsvFormat::EasyEdaBom);
  // Designator and footprint but no readable value column: a BOM problem, not a DigiKey one.
  assert(detectCsvFormat("Designator\tFootprint\tQuantity\nR1\tR0402\t1\n") == CsvFormat::BomMissingValue);
  assert(detectCsvFormat("alpha,beta\n1,2\n") == CsvFormat::Unknown);
  // Each dialect is parsed by its own reader, and the KiCad path is unchanged.
  assert(parseBomText(easyedaBom, "x").lines.size() == 3);
  assert(parseBomText(kicadBom, "x").lines.size() == 7);
}

// Reads a synthetic Altium fixture; its SYNTHETIC notice line is dropped before parsing.
string readAltiumFixture(const string& name) {
  const auto path = filesystem::path(Inventatory_TEST_SOURCE_DIR) / "tests" / "fixtures" / name;
  ifstream input(path);
  assert(input.good());
  string line;
  const bool notice = static_cast<bool>(getline(input, line));
  assert(notice);
  assert(line.rfind("# REAL", 0) == 0 || line.rfind("# SYNTHETIC", 0) == 0);
  string text;
  while (getline(input, line)) text += line + "\n";
  return text;
}

bool altiumWarningContains(const vector<string>& warnings, const string& text) {
  return any_of(warnings.begin(), warnings.end(),
                [&](const string& warning) { return warning.find(text) != string::npos; });
}

void testAltiumExportsParse() {
  // The default layout, a Value column, a comma-only row after the header, UTF-8 text, multi-channel
  // designators and an LCSC part number column.
  for (const char* name : {"altium-real-gbpp.csv", "altium-real-ledsp.csv", "altium-multichannel.csv"}) {
    const auto bom = parseBomText(readAltiumFixture(name), name);
    assert(bom.ok);
    assert(!bom.lines.empty());
    for (const auto& line : bom.lines) {
      assert(!line.designation.empty());
      assert(!line.designators.empty());
      assert(!line.footprint.empty());
    }
  }
  const auto ledsp = parseBomText(readAltiumFixture("altium-real-ledsp.csv"), "ledsp");
  assert(ledsp.ok);
  assert(ledsp.lines.front().designation == "2u2");
  assert(ledsp.lines.front().quantityPerBoard == 10);
  assert(ledsp.lines.front().supplier == "LCSC");
  assert(ledsp.lines.front().supplierPartNumber == "C23630");
  const auto channels = parseBomText(readAltiumFixture("altium-multichannel.csv"), "channels");
  assert(channels.ok);
  assert(channels.lines.size() == 10);
  assert(channels.lines[1].designators.size() == 6);
  assert(channels.lines[1].designators.front() == "C3_S1");
}

void testAltiumReadsPartNumberParameters() {
  const auto bom = parseBomText(
      "LibRef,Internal PN,Quantity,Designator,Description,Footprint,Comment,MFG,MPN\n"
      ",,,,,,,,\n"
      "ANT-A-1JB,CON-0006,1,ANT_UFL,,UFL,ANT-A-1JB,Amphenol,A-1JB\n",
      "parameters");
  assert(bom.ok);
  assert(bom.lines.size() == 1);
  assert(bom.lines.front().manufacturerPartNumber == "A-1JB");
}

void testAltiumSkipsHeadingRows() {
  const auto bom = parseAltiumBomText(
      "Comment,Designator,Footprint,LibRef,Quantity\n"
      "10k,R1,R0402,RES,1\n"
      "\"Through Hole Items \",,,,\n"
      "USB-C,J2,USB_C,USB,1\n",
      "headings");
  assert(bom.ok);
  assert(bom.lines.size() == 2);
  assert(
      altiumWarningContains(bom.notBought, "Row 3: \"Through Hole Items\" has no designator and looks like a heading"));
  // A row with a footprint but no designator is still a part that lost its designator.
  const auto lost = parseAltiumBomText("Comment,Designator,Footprint,LibRef\n10k,,R0402,RES\n", "lost");
  assert(!lost.ok);
  assert(lost.error.rfind("Row 2: the reference is missing", 0) == 0);
}

void testExcelWorkbookIsNamedNotMisread() {
  string text, error;
  assert(!decodeCsvBytes(string("PK\x03\x04\x14\x00\x00\x00", 8), text, error));
  assert(error.find("Excel file") != string::npos);
  error.clear();
  assert(!decodeCsvBytes(string("\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8), text, error));
  assert(error.find("Excel file") != string::npos);
}

void testAltiumDefaultFixtureParses() {
  const auto text = readAltiumFixture("altium-default.csv");
  // The Import screen sends an Altium export to the BOM flow, as it does a KiCad BOM.
  assert(detectCsvFormat(text) == CsvFormat::KicadBom);
  const auto bom = parseBomText(text, "Altium sample");
  assert(bom.ok);
  assert(bom.projectName == "Altium sample");
  assert(bom.lines.size() == 3);

  // A quoted Comment keeps its comma, and the quoted designators split into one designator each.
  const auto& resistors = bom.lines[0];
  assert(resistors.designation == "10k, 1%");
  assert(resistors.designators == (vector<string>{"R1", "R2"}));
  assert(resistors.footprint == "R0402");
  assert(resistors.quantityPerBoard == 2);
  assert(!resistors.quantityConflict);

  const auto& capacitors = bom.lines[1];
  assert(capacitors.designation == "100nF");
  assert(capacitors.designators == (vector<string>{"C1", "C3", "C4"}));
  assert(capacitors.quantityPerBoard == 3);

  // A blank Quantity counts the designators placed.
  const auto& led = bom.lines[2];
  assert(led.designation == "LED");
  assert(led.designators == (vector<string>{"D1"}));
  assert(led.quantityPerBoard == 1);
  assert(!led.quantityConflict);

  // Test point, mounting hole and fiducial rows are never bought, so they are left out.
  assert(bom.warnings.empty());
  assert(bom.notBought.size() == 3);
  assert(altiumWarningContains(bom.notBought, "(TP1) is nothing you buy"));
  assert(altiumWarningContains(bom.notBought, "(MH1) is nothing you buy"));
  assert(altiumWarningContains(bom.notBought, "(FID1) is nothing you buy"));
}

void testAltiumSupplierFixtureFillsSupplierColumns() {
  const auto bom = parseBomText(readAltiumFixture("altium-supplier.csv"), "Altium supplier");
  assert(bom.ok);
  assert(bom.lines.size() == 3);

  // Supplier columns are read by name, and the supplier name is kept as the file gives it.
  const auto& resistors = bom.lines[0];
  assert(resistors.supplier == "Mouser");
  assert(resistors.supplierPartNumber == "999-SYN-RES-10K");
  assert(resistors.manufacturerPartNumber == "SYN-RES-10K");
  assert(bom.lines[1].supplier == "DigiKey");
  assert(bom.lines[1].supplierPartNumber == "1000-SYN-CAP-100N");

  // A row whose supplier columns are blank leaves them empty.
  const auto& mcu = bom.lines[2];
  assert(mcu.designation == "Synthetic microcontroller");
  assert(mcu.supplier.empty());
  assert(mcu.supplierPartNumber.empty());
  assert(mcu.manufacturerPartNumber == "SYN-MCU-0001");
}

void testAltiumQuotedCellsKeepCommas() {
  const auto bom = parseAltiumBomText("Comment,Designator,Footprint,LibRef\n\"10k, 1%\",\"R1,R2\",R0402,SYN_RES\n",
                                      "quoted");
  assert(bom.ok);
  assert(bom.lines.size() == 1);
  assert(bom.lines.front().designation == "10k, 1%");
  assert(bom.lines.front().designators == (vector<string>{"R1", "R2"}));
  assert(bom.lines.front().quantityPerBoard == 2);
}

void testAltiumRefusesAmbiguousRows() {
  const string header = "Comment,Designator,Footprint,Quantity\n";

  // A repeated designator would count one part twice, so the whole file is refused.
  const auto duplicate = parseAltiumBomText(header + "100nF,\"C1,C2\",C0402,2\n10k,C2,R0402,1\n", "duplicate");
  assert(!duplicate.ok);
  assert(duplicate.error.find("Designator C2 is in the rows 2 and 3") != string::npos);

  // A row with no designator cannot be placed, so it is refused rather than dropped.
  const auto noDesignator = parseAltiumBomText(header + "10k,,R0402,1\n", "no designator");
  assert(!noDesignator.ok);
  assert(noDesignator.error.find("the reference is missing") != string::npos);

  // A row with no value cannot be priced or matched, so it is refused too.
  const auto noValue = parseAltiumBomText(header + ",R1,R0402,1\n", "no value");
  assert(!noValue.ok);
  assert(noValue.error.find("the value is missing for ") != string::npos);
  const auto emptyName = parseAltiumBomText("Comment,Description,Designator,Name,LibRef,Quantity\n,,R1,,,1\n",
                                            "empty name");
  assert(!emptyName.ok);
  assert(emptyName.error.find("the value is missing for ") != string::npos);

  // A quantity that is not a whole number means the export is damaged.
  const auto badQuantity = parseAltiumBomText(header + "10k,R1,R0402,two\n", "bad quantity");
  assert(!badQuantity.ok);
  assert(badQuantity.error.find("isn't a whole number") != string::npos);

  // A cell past the last column means a misread quote: the row is refused. Empty ones are fine.
  const auto shifted = parseAltiumBomText(header + "10k,R1,R0402,1,extra\n", "shifted");
  assert(!shifted.ok);
  assert(shifted.error.find("has a cell past the last column") != string::npos);
  const auto trailingCommas = parseAltiumBomText(header + "10k,R1,R0402,1,,\n", "trailing commas");
  assert(trailingCommas.ok);
  assert(trailingCommas.lines.size() == 1);

  // A part with a part number but no designator is still refused, so a total row cannot hide it.
  const auto partWithoutDesignator = parseAltiumBomText("Comment,Designator,Manufacturer Part Number 1\n,,SYN-PART-1\n",
                                                        "part without designator");
  assert(!partWithoutDesignator.ok);
  assert(partWithoutDesignator.error.find("the reference is missing") != string::npos);
}

void testAltiumHeaderErrors() {
  const auto noDesignatorColumn = parseAltiumBomText("Comment,Footprint,Quantity\n10k,R0402,1\n",
                                                     "no designator column");
  assert(!noDesignatorColumn.ok);
  assert(noDesignatorColumn.error.find("the column Designator is missing") != string::npos);

  const auto noValueColumn = parseAltiumBomText("Designator,Footprint,Quantity\nR1,R0402,1\n", "no value column");
  assert(!noValueColumn.ok);
  assert(noValueColumn.error.find("Comment and Description") != string::npos);

  // Description stands in for Comment when a report has no Comment column.
  const auto described = parseAltiumBomText("Description,Designator,Footprint\nSynthetic resistor,R1,R0402\n",
                                            "described");
  assert(described.ok);
  assert(described.lines.size() == 1);
  assert(described.lines.front().designation == "Synthetic resistor");
}

void testAltiumEmptyCommentFallsBackPerRow() {
  // Real exports leave Comment empty on some rows; each such row takes its own Value, Description or LibRef.
  const auto bom = parseAltiumBomText(
      "Comment,Description,Designator,Footprint,LibRef,Quantity,Value\n"
      "10k,Synthetic resistor,R1,R0402,SYN_RES,1,\n"
      ",Synthetic op amp,U1,SOIC8,SYN_IC,1,\n"
      ",Synthetic capacitor,C1,C0603,SYN_CAP,1,2.2uF\n"
      ",,D1,SOD123,SYN-ZENER-1,1,\n",
      "fallback");
  assert(bom.ok);
  assert(bom.lines.size() == 4);
  assert(bom.lines[0].designation == "10k");
  assert(bom.lines[1].designation == "Synthetic op amp");
  assert(bom.lines[2].designation == "2.2uF");
  assert(bom.lines[3].designation == "SYN-ZENER-1");
}

void testAltiumValueColumnStaysAltium() {
  // Altium parts often carry a Value parameter; LibRef still marks the file as Altium, so Comment is read.
  const string withValue =
      "Comment,Description,Designator,Footprint,LibRef,Quantity,Value\n"
      "0.1uF,Synthetic capacitor,C1,C0603,SYN_CAP,1,\n";
  assert(detectCsvFormat(withValue) == CsvFormat::KicadBom);
  const auto bom = parseBomText(withValue, "value column");
  assert(bom.ok);
  assert(bom.lines.size() == 1);
  assert(bom.lines.front().designation == "0.1uF");

  // Without a Footprint column the file is still found to be a BOM.
  const string noFootprint = "Quantity,Designator,Value,Comment,Description,LibRef\n1,R1,10k,,Synthetic,SYN_RES\n";
  assert(detectCsvFormat(noFootprint) == CsvFormat::KicadBom);
  const auto noFootprintBom = parseBomText(noFootprint, "no footprint");
  assert(noFootprintBom.ok);
  assert(noFootprintBom.lines.front().designation == "10k");

  // A KiCad BOM with Value and no Altium-only column stays on the KiCad parser.
  const string kicadWithDescription =
      "Designator,Value,Description,Footprint,Manufacturer Part Number\nR1,10k,Synthetic,R0402,SYN-RES\n";
  const auto kicad = parseBomText(kicadWithDescription, "kicad");
  assert(kicad.ok);
  assert(kicad.lines.front().manufacturerPartNumber.empty());
}

void testBomRowLabelsCountBlankLines() {
  // The reader reports the file line each row starts on, counting blank lines and quoted line breaks.
  string error;
  vector<size_t> rowLines;
  const auto rows = parseCsv("a,b\n\n\"x\ny\",1\nz,2\n", ',', error, (numeric_limits<size_t>::max)(), &rowLines);
  assert(error.empty());
  assert(rows.size() == 3);
  assert(rowLines == (vector<size_t>{1, 3, 5}));

  // Altium exports put a blank line after the header; messages name the line the user sees.
  const auto altium = parseAltiumBomText("Comment,Designator,Footprint,Quantity\n\n10k,R1,R0402,1\n100nF,,C0402,1\n",
                                         "blank line");
  assert(!altium.ok);
  assert(altium.error.rfind("Row 4: the reference is missing", 0) == 0);
  const auto kicad = parseKicadBomText("Reference,Value,Footprint,Qty\n\nR1,,R0402,1\n", "blank line");
  assert(!kicad.ok);
  assert(!kicad.warnings.empty());
  assert(kicad.warnings.front().rfind("Row 3: no value", 0) == 0);
}

void testAltiumQuantityConflictIsKept() {
  const string header = "Comment,Designator,Footprint,Quantity\n";

  // A mismatched Quantity stays visible; demand is never less than the designators placed.
  const auto mismatch = parseAltiumBomText(header + "10k,\"R1,R2,R3\",R0402,2\n", "mismatch");
  assert(mismatch.ok);
  assert(mismatch.lines.size() == 1);
  assert(mismatch.lines.front().quantityConflict);
  assert(mismatch.lines.front().quantityPerBoard == 3);
  assert(mismatch.warnings.size() == 1);

  const auto matching = parseAltiumBomText(header + "10k,\"R1,R2\",R0402,2\n", "matching");
  assert(matching.ok);
  assert(!matching.lines.front().quantityConflict);
  assert(matching.lines.front().quantityPerBoard == 2);
}

void testAltium365ExportReachesAltiumParser() {
  // An Altium 365 export has no Comment column, so its value comes from Description.
  const auto text = readAltiumFixture("altium-365.csv");
  assert(detectCsvFormat(text) == CsvFormat::KicadBom);
  const auto bom = parseBomText(text, "Altium 365");
  assert(bom.ok);
  assert(bom.lines.size() == 4);

  // The resistors have two designators and the Mouser supplier columns.
  const auto& resistors = bom.lines[0];
  assert(resistors.designation == "Synthetic resistor, 10k 1%");
  assert(resistors.designators == (vector<string>{"R1", "R2"}));
  assert(resistors.quantityPerBoard == 2);
  assert(!resistors.quantityConflict);
  assert(resistors.supplier == "Mouser");
  assert(resistors.supplierPartNumber == "999-SYN-RES-10K");

  // A \" inside a quoted cell stays a quote, and later cells keep their own columns.
  const auto& header = bom.lines[1];
  assert(header.designation == "10 Pin Shrouded Header, 0.050\", Key Pin 7");
  assert(header.designators == (vector<string>{"J4"}));
  assert(header.quantityPerBoard == 1);
  assert(header.supplier == "Digikey");
  assert(header.supplierPartNumber == "SYN-HDR-1000-ND");
  assert(header.manufacturerPartNumber == "SYN-HDR-10");

  // The microcontroller has no supplier, so its supplier columns stay empty.
  const auto& mcu = bom.lines[2];
  assert(mcu.designators == (vector<string>{"U1"}));
  assert(mcu.supplier.empty());

  // A row with an empty Description takes its Name as the part name, as an EasyEDA row does.
  const auto& connector = bom.lines[3];
  assert(connector.designation == "SYN-CONN-0001");
  assert(connector.designators == (vector<string>{"P7"}));
  assert(connector.supplier == "Digikey");
  assert(connector.supplierPartNumber == "SYN-CONN-1000-ND");

  // The total at the foot holds a price and no part, so it is neither a line nor a warning.
  assert(bom.warnings.empty());
}

void testAltiumBackslashQuotes() {
  // In the backslash reader, \" is one quote, and the cell ends at its real closing quote.
  string error;
  const auto escaped = parseCsvBackslashQuotes("\"0.050\\\", key\",x\n", ',', error);
  assert(error.empty());
  assert(escaped.size() == 1);
  assert(escaped.front().size() == 2);
  assert(escaped.front()[0] == "0.050\", key");
  assert(escaped.front()[1] == "x");

  // The shared reader still ends the cell at the backslash.
  const auto shared = parseCsv("\"0.050\\\", key\",x\n", ',', error);
  assert(error.empty());
  assert(shared.size() == 1);
  assert(shared.front().size() == 3);
  assert(shared.front()[0] == "0.050\\");
}

void testAltiumDetectionKeepsOtherDialects() {
  // An Altium export reaches the Altium parser: only that parser reads the Supplier 1 columns.
  const auto altium = readAltiumFixture("altium-supplier.csv");
  const auto altiumBom = parseBomText(altium, "dispatch");
  assert(altiumBom.ok);
  assert(altiumBom.lines.front().supplierPartNumber == "999-SYN-RES-10K");
  const auto kicadReading = parseKicadBomText(altium, "dispatch");
  assert(kicadReading.ok);
  assert(kicadReading.lines.front().supplierPartNumber.empty());

  // A KiCad BOM stays on the KiCad parser, with the same lines and warnings.
  const auto viaDispatch = parseBomText(kicadBom, "kicad");
  const auto direct = parseKicadBomText(kicadBom, "kicad");
  assert(viaDispatch.ok == direct.ok);
  assert(viaDispatch.lines.size() == direct.lines.size());
  for (size_t index = 0; index < direct.lines.size(); ++index) {
    const auto& got = viaDispatch.lines[index];
    const auto& want = direct.lines[index];
    assert(got.designators == want.designators);
    assert(got.designation == want.designation);
    assert(got.footprint == want.footprint);
    assert(got.quantityPerBoard == want.quantityPerBoard);
    assert(got.supplier == want.supplier);
    assert(got.supplierPartNumber == want.supplierPartNumber);
  }
  assert(viaDispatch.warnings == direct.warnings);

  // An EasyEDA export still goes to the EasyEDA parser.
  assert(detectCsvFormat(easyedaBom) == CsvFormat::EasyEdaBom);
  assert(parseBomText(easyedaBom, "easyeda").lines.size() == 3);

  // A file with a KiCad-only Qty column is not Altium, even with Altium-shaped columns.
  const string withQty = "Comment,Designator,Footprint,Description,Qty,Supplier 1\n10k,R1,R0402,Synthetic,1,Mouser\n";
  const auto kicadShaped = parseBomText(withQty, "qty");
  assert(kicadShaped.ok);
  assert(kicadShaped.lines.size() == 1);
  assert(kicadShaped.lines.front().supplier.empty());
}

void testBomLineKeysSeparateEasyEdaParts() {
  // Rows differing only by LCSC number are different parts, with different keys.
  const auto first = bomTestLine("10k\xCE\xA9", "R0402", 1, "LCSC", "C25744");
  const auto second = bomTestLine("10k\xCE\xA9", "R0402", 1, "LCSC", "C25745");
  assert(bomLineKey(first) != bomLineKey(second));
  // A KiCad line has no supplier identity, so its key stays as it was.
  assert(bomLineKey(bomTestLine("10k", "R_0402_1005Metric", 1)) == "10k|r04021005metric");

  // A confirmation for one row never applies to the other.
  InventoryItem reel;
  reel.id = "res-reel";
  reel.partName = "RES 10K 1% 0402";
  reel.quantity = 40;
  reel.parameters = {{"Resistance", "10 kOhms"}, {"Package / Case", "0402 (1005 Metric)"}};
  const auto file = bomTestFile({first, second});
  const map<string, string> confirmations = {
      {bomLineKey(first), encodeBomConfirmation({reel.id, bomItemFingerprint(reel)})}};
  const auto analysis = analyzeBom(file, {reel}, 1, confirmations);
  assert(analysis.matches[0].confirmed);
  assert(!analysis.matches[1].confirmed);
}

void testBomFootprintHugeCountsDoNotThrow() {
  // A footprint name with an absurd pin or position count must not throw out of the matcher.
  for (const string footprint : {"Package_SO:SOIC-99999999999_3.9x4.9mm", "SOP65P640X120-99999999999N",
                                 "PinHeader_1x99999999999_P2.54mm_Vertical"}) {
    (void)bomPartSpec(syntheticBomLine("LM358", footprint));
    (void)bomPickerQuery(syntheticBomLine("LM358", footprint));
  }
}

// std::regex crashed on a value with a million digit groups.
void testAVeryLongValueIsNoValue() {
  ValueKind kind = ValueKind::None;
  for (const size_t groups : {30U, 200000U}) {
    string text = "1";
    for (size_t group = 0; group < groups; ++group) text += ",000";
    assert(!parseElectricalValue(text, kind).has_value());
    assert(kind == ValueKind::None);
  }
  // Putting "u" in place of each of these signs took a minute.
  string signs;
  for (int sign = 0; sign < 2000000; ++sign) signs += "\xC2\xB5";
  const auto start = chrono::steady_clock::now();
  assert(!parseElectricalValue(signs, kind).has_value());
  assert(chrono::steady_clock::now() - start < chrono::seconds(10));
}

void testDecimalCommaValues() {
  ValueKind kind = ValueKind::None;
  const auto parsed = [&kind](const char* text) { return parseElectricalValue(text, kind); };
  // "0,33uF" is 0.33 uF (330 nF), not 33 uF; "4,7k" is 4.7 kOhm.
  const auto thirtyThree = parsed("0,33uF");
  assert(thirtyThree.has_value());
  assert(kind == ValueKind::Capacitance);
  assert(fabs(*thirtyThree - 0.33e-6) < 1e-15);
  const auto spaced = parsed("0,33 uF");
  assert(spaced.has_value());
  assert(fabs(*spaced - 0.33e-6) < 1e-15);
  const auto fourK7 = parsed("4,7k");
  assert(fourK7.has_value());
  assert(kind == ValueKind::Resistance);
  assert(fabs(*fourK7 - 4700.0) < 1e-9);
  const auto noLeadingDigit = parsed(",33uF");
  assert(noLeadingDigit.has_value());
  assert(fabs(*noLeadingDigit - 0.33e-6) < 1e-15);
  // A comma that groups thousands stays a group, with or without a unit after it.
  const auto tenThousand = parsed("10,000");
  assert(tenThousand.has_value());
  assert(fabs(*tenThousand - 10000.0) < 1e-9);
  const auto pico = parsed("1,000pF");
  assert(pico.has_value());
  assert(kind == ValueKind::Capacitance);
  assert(fabs(*pico - 1e-9) < 1e-21);
  const auto millions = parsed("4,700,000");
  assert(millions.has_value());
  assert(fabs(*millions - 4.7e6) < 1e-3);
  // Other commas are refused, and a dot still works.
  assert(!parsed("1,2,3").has_value());
  assert(!parsed("4,").has_value());
  const auto dotted = parsed("0.033uF");
  assert(dotted.has_value());
  assert(fabs(*dotted - 0.033e-6) < 1e-15);
}

void testBomFootprintLibraryPrefix() {
  // KiCad writes the footprint with its library in front: "Capacitor_SMD:C_0603_1608Metric". The library name must
  // not hide the part kind, the package or the IC family.
  const auto cap = syntheticBomLine("330nF", "Capacitor_SMD:C_0603_1608Metric");
  assert(bomPartSpec(cap).kind == BomPartKind::Capacitor);
  assert(bomPartSpec(cap).chipCode == "0603");
  assert(packageFromFootprint("Capacitor_SMD:C_0603_1608Metric") == "0603");
  assert(bomPickerReading(cap, "0,33 uF 0603 (1608 Metric)") == "330nF");
  assert(bomPickerQueries(cap, "0,33 uF 0603 (1608 Metric)") ==
         bomPickerQueries(syntheticBomLine("330nF", "C_0603_1608Metric"), "0,33 uF 0603 (1608 Metric)"));

  const auto resistor = syntheticBomLine("10k", "Resistor_SMD:R_0603_1608Metric");
  assert(bomPartSpec(resistor).kind == BomPartKind::Resistor);
  assert(bomPartSpec(resistor).value.has_value());

  const auto ic = syntheticBomLine("STM32F030", "Package_SO:SOIC-8_3.9x4.9mm_P1.27mm");
  assert(bomPartSpec(ic).icFamily == "SOIC");
  assert(bomPartSpec(ic).icPins == 8);
}

// R1 can be bought, the test point next to it cannot.
void testARowWithATestPointKeepsItsResistor() {
  const auto bom = parseBomText(
      "\"Id\";\"Designator\";\"Footprint\";\"Quantity\";\"Designation\";\"Supplier and ref\";\n"
      "1;\"R1, TP1\";\"R_0603_1608Metric\";2;\"10K\";;;\n",
      "mixed");
  assert(bom.lines.size() == 1);
  assert(bom.lines.front().quantityPerBoard >= 1);
}

// A part marked DNP stays off the board, so it is not counted or bought. MK is a microphone.
void testNotFittedPartsAreLeftOut() {
  const auto designators = [](const KicadBomFile& bom) {
    vector<string> all;
    for (const auto& line : bom.lines) all.push_back(join(line.designators, ','));
    return all;
  };
  const auto kicad = parseKicadBomText(
      "Reference,Value,Footprint,Quantity,DNP\n"
      "R1,10k,R_0603,1,\nR2,1k,R_0603,1,DNP\nR3,47R,R_0603,1,no\nR4,100R DNP,R_0603,1,\n"
      "MK1,ICS-43434,Sensor_Audio:InvenSense_ICS-43434,1,\nR5,2k,R_0603,1,-\n",
      "k");
  assert(kicad.ok);
  assert(designators(kicad) == (vector<string>{"R1", "R3", "MK1", "R5"}));
  assert(kicad.notBought.size() == 2);

  const auto altium = parseAltiumBomText(
      "Designator,Comment,Footprint,Quantity,Fitted\nR1,10k,0603,1,Fitted\nR2,1k,0603,1,Not Fitted\n", "a");
  assert(altium.ok);
  assert(designators(altium) == vector<string>{"R1"});

  const auto easyeda =
      parseEasyEdaBomText("Designator,Name,Footprint,Quantity,DNP\nR1,10k,R0603,1,\nR2,1k,R0603,1,yes\n", "e");
  assert(easyeda.ok);
  assert(designators(easyeda) == vector<string>{"R1"});
}

}  // namespace

void inventatory_test::registerBomReadingTests(TestList& tests) {
  tests.add("bom", "NotFittedPartsAreLeftOut", testNotFittedPartsAreLeftOut);
  tests.add("bom", "KicadBomParsing", testKicadBomParsing);
  tests.add("bom", "KicadBomQuantityAndDuplicateDesignators", testKicadBomQuantityAndDuplicateDesignators);
  tests.add("bom", "KicadBomAnyLanguage", testKicadBomAnyLanguage);
  tests.add("bom", "ElectricalValueParsing", testElectricalValueParsing);
  tests.add("bom", "PackageFromFootprint", testPackageFromFootprint);
  tests.add("bom", "EasyEdaAndIpcPackageNames", testEasyEdaAndIpcPackageNames);
  tests.add("bom", "KicadBomCharacterisation", testKicadBomCharacterisation);
  tests.add("bom", "EasyEdaBomParsing", testEasyEdaBomParsing);
  tests.add("bom", "EasyEdaBomRefusesAmbiguousRows", testEasyEdaBomRefusesAmbiguousRows);
  tests.add("bom", "EasyEdaRowWithPartNumberKept", testEasyEdaRowWithPartNumberKept);
  tests.add("bom", "EasyEdaProDialectDetectionAndParsing", testEasyEdaProDialectDetectionAndParsing);
  tests.add("bom", "BomDialectDetection", testBomDialectDetection);
  tests.add("bom", "BomLineKeysSeparateEasyEdaParts", testBomLineKeysSeparateEasyEdaParts);
  tests.add("bom", "AltiumDefaultFixtureParses", testAltiumDefaultFixtureParses);
  tests.add("bom", "AltiumExportsParse", testAltiumExportsParse);
  tests.add("bom", "AltiumReadsPartNumberParameters", testAltiumReadsPartNumberParameters);
  tests.add("bom", "AltiumSkipsHeadingRows", testAltiumSkipsHeadingRows);
  tests.add("bom", "ExcelWorkbookIsNamedNotMisread", testExcelWorkbookIsNamedNotMisread);
  tests.add("bom", "AltiumSupplierFixtureFillsSupplierColumns", testAltiumSupplierFixtureFillsSupplierColumns);
  tests.add("bom", "AltiumQuotedCellsKeepCommas", testAltiumQuotedCellsKeepCommas);
  tests.add("bom", "AltiumRefusesAmbiguousRows", testAltiumRefusesAmbiguousRows);
  tests.add("bom", "AltiumHeaderErrors", testAltiumHeaderErrors);
  tests.add("bom", "AltiumEmptyCommentFallsBackPerRow", testAltiumEmptyCommentFallsBackPerRow);
  tests.add("bom", "AltiumValueColumnStaysAltium", testAltiumValueColumnStaysAltium);
  tests.add("bom", "BomRowLabelsCountBlankLines", testBomRowLabelsCountBlankLines);
  tests.add("bom", "AltiumQuantityConflictIsKept", testAltiumQuantityConflictIsKept);
  tests.add("bom", "AltiumDetectionKeepsOtherDialects", testAltiumDetectionKeepsOtherDialects);
  tests.add("bom", "Altium365ExportReachesAltiumParser", testAltium365ExportReachesAltiumParser);
  tests.add("bom", "AltiumBackslashQuotes", testAltiumBackslashQuotes);
  tests.add("bom", "BomFootprintHugeCountsDoNotThrow", testBomFootprintHugeCountsDoNotThrow);
  tests.add("bom", "AVeryLongValueIsNoValue", testAVeryLongValueIsNoValue);
  tests.add("bom", "DecimalCommaValues", testDecimalCommaValues);
  tests.add("bom", "BomFootprintLibraryPrefix", testBomFootprintLibraryPrefix);
  tests.add("bom", "ARowWithATestPointKeepsItsResistor", testARowWithATestPointKeepsItsResistor);
}
