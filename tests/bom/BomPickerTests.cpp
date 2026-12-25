// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Choosing a part to buy for a parts list line.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/BomFixtures.h"
#include "support/TestRegistry.h"

#include "core/bom/BomVendorMatch.h"
#include "core/inventory/Inventory.h"
#include "core/inventory/VendorProvider.h"
#include "core/text/AsciiFold.h"
#include "core/vendor/VendorOffer.h"
#include "core/vendor/VendorPurchase.h"
#include "platform/digikey/DigiKeyApiPrivate.h"
#include "platform/tme/TmeApi.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// A searched product for the BOM matcher tests: one cut-tape offer at `unitPrice` EUR.
VendorCandidate syntheticCandidate(const string& mpn, const string& maker, vector<Parameter> parameters,
                                   uint64_t stock, double unitPrice) {
  VendorCandidate candidate;
  candidate.manufacturer = maker;
  candidate.manufacturerPartNumber = mpn;
  candidate.status = "Active";
  candidate.parameters = move(parameters);
  candidate.stock = stock;
  VendorOffer offer;
  offer.provider = kVendorProviderDigiKey;
  offer.sku = mpn + "-CT-ND";
  offer.currency = "EUR";
  offer.packaging = "Cut Tape (CT)";
  offer.stock = stock;
  offer.breaks = {{1, static_cast<int64_t>(unitPrice * 1000000 + 0.5)}};
  candidate.offers.push_back(offer);
  return candidate;
}

void testBomPartSpecReading() {
  auto spec = bomPartSpec(syntheticBomLine("10K", "R_0603_1608Metric"));
  assert(spec.kind == BomPartKind::Resistor);
  assert(spec.chipCode == "0603");
  assert(spec.value);
  assert(fabs(*spec.value - 10000) < 1e-9);
  assert(spec.partNumbers.empty());
  // RKM notation: R280 is 0.28 ohm, unlike 280R.
  spec = bomPartSpec(syntheticBomLine("R280", "R_0603_1608Metric"));
  assert(spec.kind == BomPartKind::Resistor);
  assert(fabs(*spec.value - 0.28) < 1e-12);
  spec = bomPartSpec(syntheticBomLine("100nF/50V X7R", "C_0603_1608Metric"));
  assert(spec.kind == BomPartKind::Capacitor);
  assert(fabs(*spec.value - 1e-7) < 1e-15);
  assert(spec.voltage == 50.0);
  assert(spec.dielectric == "X7R");
  spec = bomPartSpec(syntheticBomLine("100uF", "CP_Radial_D5.0mm_P2.50mm"));
  assert(spec.kind == BomPartKind::Electrolytic);
  assert(spec.diameterMm == 5.0);
  assert(fabs(*spec.value - 1e-4) < 1e-12);
  spec = bomPartSpec(syntheticBomLine("32.768KHz", "Crystal_AT310_D3.0mm_L10.0mm_Horizontal"));
  assert(spec.kind == BomPartKind::Crystal);
  assert(spec.diameterMm == 3.0);
  assert(fabs(*spec.value - 32768) < 1e-6);
  spec = bomPartSpec(syntheticBomLine("8MHz", "Crystal_SMD_3225-4Pin_3.2x2.5mm"));
  assert(spec.kind == BomPartKind::Crystal);
  assert(spec.crystalCode == "3225");
  assert(spec.crystalSize == "3.20mm x 2.50mm");
  spec = bomPartSpec(syntheticBomLine("0.5A", "Fuse_1206_3216Metric"));
  assert(spec.kind == BomPartKind::Fuse);
  assert(spec.value == 0.5);
  assert(spec.chipCode == "1206");
  spec = bomPartSpec(syntheticBomLine("LED", "LED_0603_1608Metric_Pad1.05x0.95mm_HandSolder"));
  assert(spec.kind == BomPartKind::Led);
  assert(spec.colour.empty());
  assert(spec.partNumbers.empty());
  assert(bomPartSpec(syntheticBomLine("LED Red", "LED_0603_1608Metric")).colour == "red");
  // Part numbers hide in footprints; package and IPC names are not part numbers.
  spec = bomPartSpec(syntheticBomLine("RGBW_Strip", "JST_PH_B3B-PH-K_1x03_P2.00mm_Vertical"));
  assert(spec.kind == BomPartKind::PartNumber);
  assert(spec.partNumbers == vector<string>{"B3B-PH-K"});
  spec = bomPartSpec(syntheticBomLine("GP1A57HRJ00F", "XDCR_GP1A57HRJ00F"));
  assert(spec.partNumbers == vector<string>{"GP1A57HRJ00F"});
  spec = bomPartSpec(syntheticBomLine("DRV8461SPWP", "SOP65P640X120-29N"));
  assert(spec.partNumbers == vector<string>{"DRV8461SPWP"});
  assert(spec.icFamily == "TSSOP");
  assert(spec.icPins == 28);
  spec = bomPartSpec(syntheticBomLine("BQ32000", "SOIC-8_3.9x4.9mm_P1.27mm"));
  assert(spec.partNumbers == vector<string>{"BQ32000"});
  assert(spec.icFamily == "SOIC");
  assert(spec.icPins == 8);
  spec = bomPartSpec(syntheticBomLine("USB_B_Micro", "USB_Micro-B_Molex-105017-0001"));
  assert(spec.partNumbers == vector<string>{"105017-0001"});
  spec = bomPartSpec(syntheticBomLine("RST", "SW_Push_SPST_NO_Alps_SKRK"));
  assert(spec.kind == BomPartKind::PartNumber);
  assert(spec.seriesCode == "SKRK");
  assert(spec.partNumbers.empty());
  spec = bomPartSpec(syntheticBomLine("4.7uH", "CDMC6D28NP-4R7MC"));
  assert(spec.kind == BomPartKind::PartNumber);
  assert(spec.partNumbers == vector<string>{"CDMC6D28NP-4R7MC"});
  assert(bomPartSpec(syntheticBomLine("MPB", "SW_PUSH_6mm_H5mm")).kind == BomPartKind::Generic);
  spec = bomPartSpec(syntheticBomLine("Conn_01x04", "PinHeader_1x04_P2.54mm_Vertical"));
  assert(spec.kind == BomPartKind::Generic);
  assert(spec.positions == 4);
  assert(spec.pitchMm == 2.54);
  // An MPN column wins over everything else.
  auto easyEda = syntheticBomLine("100nF", "C_0402_1005Metric");
  easyEda.manufacturerPartNumber = "CL05B104KO5NNNC";
  spec = bomPartSpec(easyEda);
  assert(spec.kind == BomPartKind::PartNumber);
  assert(spec.partNumbers.front() == "CL05B104KO5NNNC");
}

void testVendorQuantity() {
  assert(parseVendorQuantity("10 kOhms", "Ohm") == 10000.0);
  assert(fabs(*parseVendorQuantity("280 mOhms", "Ohm") - 0.28) < 1e-12);
  assert(parseVendorQuantity("0 Ohms", "Ohm") == 0.0);
  assert(parseVendorQuantity("1 MOhms", "Ohm") == 1e6);
  assert(fabs(*parseVendorQuantity("100 \xC2\xB5" "F", "F") - 1e-4) < 1e-15);
  assert(fabs(*parseVendorQuantity("10000 pF", "F") - 1e-8) < 1e-18);
  assert(fabs(*parseVendorQuantity("32.768 kHz", "Hz") - 32768) < 1e-9);
  assert(parseVendorQuantity("500 mA", "A") == 0.5);
  assert(parseVendorQuantity("16V", "V") == 16.0);
  assert(!parseVendorQuantity("-", "V").has_value());
  assert(!parseVendorQuantity("10 kOhms", "F").has_value());
}

// Every one of these texts goes through std::regex, which crashes on a very long one.
void testVeryLongTextsMatchNothing() {
  const string filler(1000000, '1');
  const auto spec = bomPartSpec(syntheticBomLine("10k " + filler, "R_0603_1608Metric_" + filler));
  assert(spec.chipCode.empty());
  assert(!spec.value.has_value());
  assert(spec.partNumbers.empty());

  const auto candidate = [](const string& package, const string& tolerance) {
    return syntheticCandidate("PART-1", "Synthetic", {{"Resistance", "10 kOhms"}, {"Package / Case", package},
                                                      {"Tolerance", tolerance}}, 5000, 0.01);
  };
  const auto chip = syntheticBomLine("PART-1", "SOIC-8_3.9x4.9mm");
  assert(!bomPickerFits(chip, candidate("14-SOIC", "")));
  assert(bomPickerFits(chip, candidate("14-SOIC" + filler, "")));  // nothing to judge it by
  const auto ranking = rankBomPickerCandidates(syntheticBomLine("10K", "R_0603_1608Metric"), 10,
                                               {candidate("0603 (1608 Metric)", "1%" + filler), candidate("0603 (1608 Metric)", "5%")});
  assert(ranking.entries.size() == 2);
  assert(vendorParameter(ranking.entries.front().candidate, "Tolerance") == "5%");
}

void testBomPickerFitsByValue() {
  const auto resistor = [](const string& mpn, const string& value, const string& package, double price,
                           const string& tolerance = "\xC2\xB1" "1%") {
    return syntheticCandidate(mpn, "Synthetic", {{"Resistance", value}, {"Package / Case", package}, {"Tolerance", tolerance}},
                              5000, price);
  };
  // A vendor's fuzzy search answers 19.1K with 619k and 6.19k; only the parameters decide.
  const auto line = syntheticBomLine("19.1k", "R_0603_1608Metric");
  assert(bomPickerFits(line, resistor("R-19K1", "19.1 kOhms", "0603 (1608 Metric)", 0.09)));
  assert(!bomPickerFits(line, resistor("R-619K", "619 kOhms", "0603 (1608 Metric)", 0.01)));
  assert(!bomPickerFits(line, resistor("R-6K19", "6.19 kOhms", "0603 (1608 Metric)", 0.01)));
  // KiCad 0603 is imperial: DigiKey's "0201 (0603 Metric)" is another part.
  assert(!bomPickerFits(line, resistor("R-19K1-0201", "19.1 kOhms", "0201 (0603 Metric)", 0.01)));

  // 1% beats 5% when both are in stock; then the cheaper order.
  const auto ranking = rankBomPickerCandidates(syntheticBomLine("10K", "R_0603_1608Metric"), 10,
                                               {resistor("R-10K-5", "10 kOhms", "0603 (1608 Metric)", 0.01, "\xC2\xB1" "5%"),
                                                resistor("R-10K-1B", "10 kOhms", "0603 (1608 Metric)", 0.05),
                                                resistor("R-10K-1A", "10 kOhms", "0603 (1608 Metric)", 0.02)});
  assert(ranking.entries.size() == 3);
  assert(ranking.entries[0].candidate.manufacturerPartNumber == "R-10K-1A");
  assert(ranking.entries[1].candidate.manufacturerPartNumber == "R-10K-1B");

  // A radial can: the SMD body never fits, and one rated below 16 V comes after one that is not.
  const auto can = [](const string& mpn, const string& package, const string& voltage, double price) {
    return syntheticCandidate(mpn, "Synthetic", {{"Capacitance", "100 \xC2\xB5" "F"}, {"Package / Case", package},
                                                 {"Size / Dimension", "0.197\" Dia (5.00mm)"}, {"Voltage - Rated", voltage}},
                              900, price);
  };
  const auto cans = rankBomPickerCandidates(syntheticBomLine("100uF", "CP_Radial_D5.0mm_P2.50mm"), 2,
                                            {can("CAN-SMD", "Radial, Can - SMD", "25 V", 0.01),
                                             can("CAN-6V3", "Radial, Can", "6.3 V", 0.05),
                                             can("CAN-25V", "Radial, Can", "25 V", 0.20)});
  assert(cans.entries.size() == 3);
  assert(cans.entries[0].candidate.manufacturerPartNumber == "CAN-25V");
  assert(cans.entries[1].candidate.manufacturerPartNumber == "CAN-6V3");
  assert(cans.entries[1].fits);
  assert(!cans.entries[2].fits);
}

void testBomPickerFitsByPartNumber() {
  const auto part = [](const string& mpn, const string& maker, const string& package, uint64_t stock, double price) {
    return syntheticCandidate(mpn, maker, {{"Package / Case", package}}, stock, price);
  };
  // The ordering suffix is accepted.
  assert(bomPickerFits(syntheticBomLine("AP63203WU", "TSOT-23-6"),
                       part("AP63203WU-7", "Diodes", "SOT-23-6 Thin, TSOT-23-6", 3000, 0.78)));
  // Microchip's tape code inside the number still reads as the same part.
  assert(bomPickerFits(syntheticBomLine("MCP1700-3302E", "SOT-23"),
                       part("MCP1700T-3302E/TT", "Microchip", "TO-236-3, SC-59, SOT-23-3", 3000, 0.30)));
  // Five pins do not fit the three pads, although the names start the same.
  assert(!bomPickerFits(syntheticBomLine("MCP1700-3302E", "SOT-23"),
                        part("MCP1700T-3302E/OT", "Microchip", "SOT-23-5, SOT-23", 3000, 0.30)));
  // The right number in another package does not fit the board.
  assert(!bomPickerFits(syntheticBomLine("TPS26601PWP", "HTSSOP-16-1EP_4.4x5mm_P0.65mm"),
                        part("TPS26601RHFT", "TI", "24-VFQFN Exposed Pad", 2000, 3.00)));
  assert(!bomPickerFits(syntheticBomLine("AP63203WU", "TSOT-23-6"), part("LM1117", "TI", "TSOT-23-6", 10, 0.50)));

  // The picker lists fitting parts first.
  const vector<VendorCandidate> products = {
              part("74HC595PW", "Nexperia", "16-TSSOP (0.173\", 4.40mm Width)", 9000, 0.10),
              part("74HC595D", "Nexperia", "16-SOIC (0.154\", 3.90mm Width)", 9000, 0.25)};
  const auto picker = rankBomPickerCandidates(syntheticBomLine("74HC595", "SOIC-16_3.9x9.9mm_P1.27mm"), 1, products);
  assert(picker.entries.size() == 2);
  assert(picker.entries[0].fits);
  assert(picker.entries[0].candidate.manufacturerPartNumber == "74HC595D");
  assert(!picker.entries[1].fits);
  assert(bomPickerQuery(syntheticBomLine("Conn_01x04", "PinHeader_1x04_P2.54mm_Vertical")) == "CONN HEADER VERT 4POS 2.54MM");
  assert(bomPickerQuery(syntheticBomLine("LED", "LED_0603_1608Metric")) == "LED 0603");
}

void testBomPickerTypedWords() {
  const auto cap = syntheticBomLine("330nF", "C_0603_1608Metric");
  // The value is found among the typed words; the other words are not part of it.
  const auto typed = bomPickerTypedValue(cap, "0,33 uF 0603 (1608 Metric)");
  assert(typed.has_value());
  assert(fabs(*typed - 0.33e-6) < 1e-15);
  assert(bomPickerReading(cap, "0,33 uF 0603 (1608 Metric)") == "330nF");
  assert(!bomPickerTypedValue(cap, "0603 (1608 Metric)").has_value());
  // A non-breaking space looks like a space on screen and separates the words the same way.
  assert(bomPickerReading(cap, "0,33\xC2\xA0"
                               "uF 0603") == "330nF");

  // The typed words narrow each query where they are not already there, so the typed metric size joins the
  // second query. The plain value query keeps its place as the fallback.
  const auto plain = bomPickerQueries(cap, "0,33 uF 0603 (1608 Metric)");
  assert(plain == vector<string>({"0.33 \xC2\xB5"
                                  "F 0603 (1608 Metric)",
                                  "CAP CER 0.33UF 0603 (1608 Metric)",
                                  "CAP CER 0.33UF 0603"}));

  // Words the user adds narrow every query. The plain value queries still follow as the fallback.
  const auto narrow = bomPickerQueries(cap, "0,33uF X7R 16V");
  assert(narrow.size() == 4);
  assert(narrow[0] == "0.33 \xC2\xB5"
                      "F 0603 (1608 Metric) X7R 16V");
  assert(narrow[2] == plain[0]);
  assert(narrow[3] == "CAP CER 0.33UF 0603");
}

void testBomPickerCommaDecimalLocale() {
  // The app sets the user's locale, which may write 0,33 with a comma. Search text must still carry a dot.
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
    skipOrFailMissingLocale("testBomPickerCommaDecimalLocale");
    cout << "No comma-decimal locale installed; skipping locale regression test\n";
    return;
  }

  const auto cap = syntheticBomLine("330nF", "C_0603_1608Metric");
  assert(bomPickerReading(cap, "0,33 uF 0603 (1608 Metric)") == "330nF");
  assert(bomPickerQueries(cap, "0,33 uF 0603 (1608 Metric)").front() == "0.33 \xC2\xB5"
                                                                     "F 0603 (1608 Metric)");
  const auto crystal = syntheticBomLine("8MHz", "Crystal_SMD_3225-4Pin_3.2x2.5mm");
  assert(bomPartSpec(crystal).crystalSize == "3.20mm x 2.50mm");
  setlocale(LC_ALL, previous.c_str());
}

void testVendorTextAscii() {
  // Letters with marks keep their base letter, as the picker reads them.
  assert(foldToAscii("W\xC3\xBCrth Elektronik") == "Wurth Elektronik");
  assert(foldToAscii("\xC5\x81\xC3\xB3" "d\xC5\xBA") == "Lodz");                   // Łódź
  assert(foldToAscii("Stra\xC3\x9F"
                     "e") == "Strasse");                                         // Straße
  assert(foldToAscii("\xC3\x85ngstr\xC3\xB6m") == "Angstrom");                  // Ångström
  assert(foldToAscii("\xC4\x8C" "esk\xC3\xA1") == "Ceska");                        // Česká
  assert(foldToAscii("\xC5\x9E" "al\xC4\xB1") == "Sali");                          // Şalı
  assert(foldToAscii("Caf\xC3\xA9") == "Cafe");                                 // Café
  // Units and symbols keep their ASCII reading; no other character is guessed.
  assert(foldToAscii("100 \xC2\xB5"
                     "F") == "100 uF");
  assert(foldToAscii("\xC2\xB1" "1%") == "+/-1%");
  assert(foldToAscii("\xCE\xA9 \xE2\x84\xA6") == "Ohm Ohm");
  assert(foldToAscii("\xE4\xB8\xAD") == "?");                                   // a CJK character
  assert(foldToAscii("\xC3") == "?");                                           // truncated UTF-8
}

void testBomPickerSearchWords() {
  // Resistor notation reads as written: R280 is 0.28 ohm, 280R is 280 ohm and 4k7 is 4.7 kohm.
  const auto line = syntheticBomLine("280R", "R_0603_1608Metric");
  const auto typed = bomPickerTypedValue(line, "R280");
  assert(typed.has_value());
  assert(fabs(*typed - 0.28) < 1e-9);
  assert(bomPickerTypedValue(line, "280R").has_value());
  assert(fabs(*bomPickerTypedValue(line, "280R") - 280) < 1e-9);
  assert(!bomPickerTypedValue(line, "pin header").has_value());
  assert(bomPickerReading(line, "R280") == "0.28 ohm");
  assert(bomPickerReading(line, "4k7") == "4.7 kohm");
  assert(bomPickerReading(line, "").empty());
  assert(bomPickerReading(line, "pin header").empty());

  // A typed value is searched in the vendor's wording, as an automatic match searches it. With nothing
  // typed a value line has both of its searches; other words are searched as they are.
  assert(bomPickerQueries(line, "R280") == vector<string>({"R280 0603", "RES 0.28 OHM 0603"}));
  assert(bomPickerQueries(line, "") == vector<string>({"280R 0603", "RES 280 OHM 0603"}));
  assert(bomPickerQueries(line, "CONN HEADER") == vector<string>({"CONN HEADER"}));
  assert(bomPickerQueries(syntheticBomLine("Conn_01x04", "PinHeader_1x04_P2.54mm_Vertical"), "pin header 2x5") ==
         vector<string>({"pin header 2x5"}));

  // The picker lists only what can be bought now, fitting parts first. A part out of stock is left out and
  // counted, even when it fits (a 400 euro batch that is unavailable is not a choice).
  const auto listed = [](const char* mpn, const char* resistance, uint64_t stock, double price) {
    return syntheticCandidate(mpn, "Vendor", {{"Resistance", resistance}, {"Package / Case", "0603 (1608 Metric)"}}, stock, price);
  };
  const vector<VendorCandidate> products = {
      listed("UNAVAILABLE-280", "280 Ohms", 0, 400.0),
      listed("NOT-IN-STOCK-10K", "10 kOhms", 0, 0.50),
      listed("IN-STOCK-1K", "1 kOhms", 2000, 0.10),
      listed("IN-STOCK-280", "280 Ohms", 5000, 0.05),
  };
  assert(bomPickerFits(line, products[0]));
  assert(bomPickerFits(line, products[3]));
  assert(!bomPickerFits(line, products[2]));
  // The 1k part is of another value, so beside a 280 ohm part that fits it is left out and counted.
  const auto ranking = rankBomPickerCandidates(line, 1, products);
  assert(ranking.entries.size() == 1);
  assert(ranking.leftOut == 2);
  assert(ranking.otherValue == 1);
  assert(ranking.entries[0].candidate.manufacturerPartNumber == "IN-STOCK-280");
  assert(ranking.entries[0].fits);
  assert(bomPickerSummary("DigiKey", 1, 2, 1) ==
         "DigiKey has 1 part in stock at a normal price. 2 left out: out of stock or not at a normal price. "
         "1 part of another value left out.");
  // With nothing that fits, the other value stays, under the "might not match" heading: the search may have asked for it.
  const auto onlyOther = rankBomPickerCandidates(line, 1, {products[2]});
  assert(onlyOther.entries.size() == 1);
  assert(!onlyOther.entries[0].fits);
  assert(onlyOther.otherValue == 0);
}

void testOrderableOffer() {
  // A 12000-piece reel at 0.215 euro, for two capacitors, is 2580 euro: refused even with the stock for it.
  VendorOffer reel;
  reel.currency = "EUR";
  reel.breaks = {{12000, 215000}};
  reel.minimumOrder = 12000;
  reel.stock = 50000;
  assert(!orderableOffer(reel, 2).has_value());
  // A pack of 100 at 0.01 euro is one euro for two parts: fine, and the order is the pack.
  VendorOffer pack;
  pack.currency = "EUR";
  pack.breaks = {{1, 10000}};
  pack.minimumOrder = 100;
  pack.stock = 5000;
  const auto packOrder = orderableOffer(pack, 2);
  assert(packOrder.has_value());
  assert(packOrder->orderQuantity == 100);
  // One part costing 25 euro is fine when one is needed: the line asks for a single expensive part.
  VendorOffer chip;
  chip.currency = "EUR";
  chip.breaks = {{1, 25000000}};
  chip.stock = 3;
  assert(orderableOffer(chip, 1).has_value());
  // Out of stock, stock short of the order, unknown stock and not sold are all refused.
  VendorOffer none = chip;
  none.stock = 0;
  assert(!orderableOffer(none, 1).has_value());
  VendorOffer short_ = pack;
  short_.stock = 50;
  assert(!orderableOffer(short_, 2).has_value());
  VendorOffer unknown = chip;
  unknown.stock.reset();
  assert(!orderableOffer(unknown, 1).has_value());
  VendorOffer closed = chip;
  closed.orderable = false;
  assert(!orderableOffer(closed, 1).has_value());
  // An obsolete part is still sold while stock lasts: only the stock and price rules apply to it.
  VendorOffer obsolete = chip;
  obsolete.lifecycle = "Obsolete";
  assert(offerIsObsolete(obsolete));
  assert(orderableOffer(obsolete, 1).has_value());
  obsolete.stock = 0;
  assert(!orderableOffer(obsolete, 1).has_value());
  VendorOffer upper = chip;
  upper.lifecycle = "OBSOLETE";
  assert(offerIsObsolete(upper));
  assert(!offerIsObsolete(chip));
  VendorOffer notNew = chip;
  notNew.lifecycle = "Not For New Designs";
  assert(!offerIsObsolete(notNew));
  assert(orderableOffer(notNew, 1).has_value());
}

// The part a DigiKey search reported as not at a normal price: obsolete at DigiKey, with its cut tape in stock at
// 0.83 euro for one piece. The reel is 461 euro for one piece, so the cut tape is the order that is listed.
void testBomPickerObsoleteInStock() {
  const auto line = syntheticBomLine("4.7uH", "L_1210");
  VendorCandidate part;
  part.manufacturer = "Sumida America Components Inc.";
  part.manufacturerPartNumber = "CDMC6D28NP-4R7MC";
  part.status = "Obsolete";
  part.stock = 29860;
  VendorOffer cut;
  cut.provider = kVendorProviderDigiKey;
  cut.sku = "308-1571-1-ND";
  cut.currency = "EUR";
  cut.packaging = "Cut Tape (CT)";
  cut.lifecycle = "Obsolete";
  cut.stock = 29860;
  cut.breaks = {{1, 830000}, {10, 682000}};
  VendorOffer reel = cut;
  reel.sku = "308-1571-2-ND";
  reel.packaging = "Tape & Reel (TR)";
  reel.stock = 29000;
  reel.minimumOrder = 1000;
  reel.multiple = 1000;
  reel.breaks = {{1000, 461560}};
  part.offers = {reel, cut};
  const auto ranking = rankBomPickerCandidates(line, 1, {part});
  assert(ranking.entries.size() == 1);
  assert(ranking.leftOut == 0);
  assert(ranking.entries[0].candidate.manufacturerPartNumber == "CDMC6D28NP-4R7MC");
  // It stays listed and orderable, marked End of life: the picker never recommends it as Best.
  assert(candidateEndOfLife(part));
  assert(vendorCandidateCost(part, 1).has_value());
  auto active = part;
  active.status = "Active";
  assert(!candidateEndOfLife(active));
  // Without the cut tape, the reel alone is out of proportion for one piece: the part is left out.
  part.offers = {reel};
  const auto reelOnly = rankBomPickerCandidates(line, 1, {part});
  assert(reelOnly.entries.empty());
  assert(reelOnly.leftOut == 1);
}

void testBomPickerSummaryWords() {
  assert(bomPickerSummary("TME", 0, 0) == "TME has nothing for these words. Press / to change them.");
  assert(bomPickerSummary("TME", 0, 4) ==
         "TME found 4 parts, but none is in stock at a normal price. Press / to try other words.");
  assert(bomPickerSummary("TME", 1, 0) == "TME has 1 part in stock at a normal price.");
  assert(bomPickerSummary("DigiKey", 6, 4) ==
         "DigiKey has 6 parts in stock at a normal price. 4 left out: out of stock or not at a normal price.");
  assert(bomPickerSearchable(kVendorProviderDigiKey));
  assert(bomPickerSearchable(kVendorProviderTme));
  assert(bomPickerSearchable(kVendorProviderMouser));
  assert(!bomPickerSearchable("farnell"));
}

void testTmeCandidateNotSold() {
  // TME lists a product it cannot sell, with no offer until the stock and price lookup is read.
  TmeProductDetails product;
  product.vendorMetadata.manufacturerPartNumber = "B41858G8107M000";
  product.manufacturerName = "EPCOS";
  product.orderable = false;
  assert(tmeCandidate(product).discontinued);
  assert(tmeCandidate(product).offers.empty());
  product.orderable = true;
  assert(!vendorCandidateCost(tmeCandidate(product), 1).has_value());
  VendorOffer offer;
  offer.provider = kVendorProviderTme;
  offer.currency = "EUR";
  offer.breaks = {{1, 100000}};
  offer.stock = 10;
  product.offer = offer;
  const auto candidate = tmeCandidate(product);
  assert(candidate.manufacturerPartNumber == "B41858G8107M000");
  assert(!candidate.discontinued);
  assert(vendorCandidateCost(candidate, 1).has_value());
  assert(!vendorCandidateCost(candidate, 11).has_value());
}

// "100uF 16V" on the board: a 10 V part of the right size and value still does not fit.
void testACapacitorForALowerVoltageDoesNotFit() {
  const auto rated = [](const string& voltage) {
    return syntheticCandidate("CAP", "Synthetic", {{"Capacitance", "10 \xC2\xB5" "F"}, {"Package / Case", "0805 (2012 Metric)"},
                                                   {"Voltage - Rated", voltage}}, 900, 0.10);
  };
  const auto line = syntheticBomLine("10uF 16V", "C_0805_2012Metric");
  assert(bomPickerFits(line, rated("16 V")));
  assert(bomPickerFits(line, rated("25 V")));
  assert(!bomPickerFits(line, rated("10 V")));
  assert(!bomPickerFits(line, rated("")));  // The store does not say, so nobody knows.
}

}  // namespace

void inventatory_test::registerBomPickerTests(TestList& tests) {
  tests.add("bom", "BomPartSpecReading", testBomPartSpecReading);
  tests.add("bom", "VendorQuantity", testVendorQuantity);
  tests.add("bom", "VeryLongTextsMatchNothing", testVeryLongTextsMatchNothing);
  tests.add("bom", "BomPickerFitsByValue", testBomPickerFitsByValue);
  tests.add("bom", "BomPickerFitsByPartNumber", testBomPickerFitsByPartNumber);
  tests.add("bom", "BomPickerSearchWords", testBomPickerSearchWords);
  tests.add("bom", "BomPickerTypedWords", testBomPickerTypedWords);
  tests.add("bom", "BomPickerCommaDecimalLocale", testBomPickerCommaDecimalLocale);
  tests.add("bom", "VendorTextAscii", testVendorTextAscii);
  tests.add("bom", "OrderableOffer", testOrderableOffer);
  tests.add("bom", "BomPickerObsoleteInStock", testBomPickerObsoleteInStock);
  tests.add("bom", "BomPickerSummaryWords", testBomPickerSummaryWords);
  tests.add("bom", "TmeCandidateNotSold", testTmeCandidateNotSold);
  tests.add("bom", "ACapacitorForALowerVoltageDoesNotFit", testACapacitorForALowerVoltageDoesNotFit);
}
