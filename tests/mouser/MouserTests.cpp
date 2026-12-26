// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Mouser answers, parts and keys.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/BomFixtures.h"
#include "support/LabelFixtures.h"
#include "support/TestRegistry.h"

#include "app/common/AppActionSupport.h"
#include "core/bom/BomVendorMatch.h"
#include "core/inventory/Inventory.h"
#include "core/inventory/VendorBagCode.h"
#include "core/inventory/VendorProvider.h"
#include "core/text/AsciiText.h"
#include "label_printer/core/LabelPrinter.h"
#include "platform/mouser/MouserApi.h"
#include "platform/mouser/MouserDescription.h"
#include "ui/pages/history/HistoryPagePrivate.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// Mouser fixtures: all data is synthetic. The field names follow Mouser's v1 search response;
// a live response confirms them.
constexpr const char* kSyntheticMouserKey = "synthetic0000mouser0000value";

// Parses a response with one synthetic part; the fields are comma-prefixed JSON.
MouserProductDetails parseSyntheticMouserPart(const string& fields) {
  vector<MouserProductDetails> products;
  string error;
  const string body =
      R"({"Errors":[],"SearchResults":{"NumberOfResult":1,"Parts":[{"MouserPartNumber":"999-SYN-0001")" + fields +
      "}]}}";
  assert(parseMouserSearchResponse(body, products, &error));
  assert(products.size() == 1);
  return products.front();
}

void testMouserResponseParsing() {
  const string body =
      R"({"Errors":[],"SearchResults":{"NumberOfResult":2,"Parts":[)"
      R"({"MouserPartNumber":"999-SYN-RES-0001","ManufacturerPartNumber":"SYN-RES-0001",)"
      R"("Manufacturer":"Synthetic Parts Co","Description":"Synthetic thick film resistor",)"
      R"("Category":"Synthetic Resistors","DataSheetUrl":"https://example.invalid/syn-res-0001.pdf",)"
      R"("ProductDetailUrl":"https://example.invalid/999-SYN-RES-0001",)"
      R"("AvailabilityInStock":"12,345","Availability":"12,345 In Stock",)"
      R"("PriceBreaks":[{"Quantity":10,"Price":"$0.05","Currency":"USD"},)"
      R"({"Quantity":1,"Price":"$0.10","Currency":"USD"}],)"
      R"("ProductAttributes":[{"AttributeName":"Resistance","AttributeValue":"10 kOhms"},)"
      R"({"AttributeName":"package / case","AttributeValue":" 0603 (1608 metric) "},)"
      R"({"AttributeName":"","AttributeValue":"no name"}],"LifecycleStatus":null,"IsDiscontinued":"false"},)"
      R"({"MouserPartNumber":"999-SYN-CAP-0002","ManufacturerPartNumber":"SYN-CAP-0002",)"
      R"("Manufacturer":"Example Components",)"
      R"("PriceBreaks":[{"Quantity":"100","Price":"0.02 EUR","Currency":"EUR"},{"Quantity":0,"Price":"0.01"},)"
      R"({"Quantity":5,"Price":""}]}]}})";
  vector<MouserProductDetails> products;
  string error;
  assert(parseMouserSearchResponse(body, products, &error));
  assert(products.size() == 2);

  const auto& resistor = products[0];
  assert(resistor.vendorMetadata.provider == kVendorProviderMouser);
  assert(resistor.vendorMetadata.providerProductNumber == "999-SYN-RES-0001");
  assert(resistor.vendorMetadata.manufacturerPartNumber == "SYN-RES-0001");
  assert(resistor.manufacturerName == "Synthetic Parts Co");
  assert(resistor.productDescription == "Synthetic thick film resistor");
  assert(resistor.vendorMetadata.title == "Synthetic thick film resistor");
  assert(resistor.categoryName == "Synthetic Resistors");
  assert(resistor.vendorMetadata.categoryPath == vector<string>{"Synthetic Resistors"});
  assert(resistor.datasheetUrl == "https://example.invalid/syn-res-0001.pdf");
  assert(resistor.productUrl == "https://example.invalid/999-SYN-RES-0001");
  assert(resistor.vendorMetadata.productUrl == resistor.productUrl);
  assert(resistor.vendorMetadata.locale.empty());
  // The stock is digits only; the price is the smallest quantity break, as Mouser sent it.
  assert(resistor.quantityAvailable == "12345");
  assert(resistor.unitPrice == "$0.10 USD");
  // Attributes pass through trimmed; an unnamed one is dropped, and the package is read by name.
  assert(resistor.packageName == "0603 (1608 metric)");
  assert(resistor.parameters.size() == 2);
  assert(resistor.parameters[0].name == "Resistance");
  assert(resistor.parameters[0].value == "10 kOhms");
  assert(resistor.parameters[1].name == "package / case");
  assert(resistor.parameters[1].value == "0603 (1608 metric)");
  assert(resistor.vendorMetadata.parameters.size() == 2);
  assert(resistor.orderable);
  assert(resistor.productStatus.empty());

  // Breaks with no quantity or price are skipped. A currency in the price is not repeated,
  // and a first break above one piece says where it starts.
  const auto& capacitor = products[1];
  assert(capacitor.vendorMetadata.providerProductNumber == "999-SYN-CAP-0002");
  assert(capacitor.manufacturerName == "Example Components");
  assert(capacitor.unitPrice == "0.02 EUR from 100 pcs");
  assert(capacitor.quantityAvailable.empty());
  assert(capacitor.packageName.empty());
  assert(capacitor.parameters.empty());
  assert(capacitor.vendorMetadata.categoryPath.empty());
}

// One part of a live v1 keyword search (2026-10-23, mouser.pl account), trimmed of image and compliance blocks. It
// keeps the shapes the synthetic fixtures above only assume: a null LifecycleStatus, repeated Packaging attributes,
// a localized price text with its own currency sign, and an object-valued weight.
void testMouserLiveResponseShape() {
  const string body = R"MOUSER({"Errors":[],"SearchResults":{"NumberOfResult":1,"Parts":[{"Availability":"3100087 In Stock","DataSheetUrl":"https://www.mouser.com/catalog/specsheets/YAGEO_PYu_RC_Group_51_RoHS_L_12.pdf","Description":"Thick Film Resistors - SMD General Purpose Chip Resistor 0603, 10kOhms, 1%, 1/10W","FactoryStock":"0","Category":"Thick Film Resistors - SMD","LeadTime":"98 Days","LifecycleStatus":null,"Manufacturer":"YAGEO","ManufacturerPartNumber":"RC0603FR-0710KL","Min":"1","Mult":"1","MouserPartNumber":"603-RC0603FR-0710KL","ProductAttributes":[{"AttributeName":"Packaging","AttributeValue":"Reel"},{"AttributeName":"Packaging","AttributeValue":"Cut Tape"},{"AttributeName":"Packaging","AttributeValue":"MouseReel","AttributeCost":"A MouseReel fee will be added and calculated in your basket."},{"AttributeName":"Standard Pack Qty","AttributeValue":"5000"}],"PriceBreaks":[{"Quantity":1,"Price":"0,378 zł","Currency":"PLN"},{"Quantity":10,"Price":"0,053 zł","Currency":"PLN"},{"Quantity":5000,"Price":"0,013 zł","Currency":"PLN"}],"ProductDetailUrl":"https://www.mouser.pl/en/ProductDetail/YAGEO/RC0603FR-0710KL?qs=grNVn54RoB%252B3GtjbJj3wJQ%3D%3D","Reeling":true,"UnitWeightKg":{"UnitWeight":2e-06},"AvailabilityInStock":"3100087","AvailabilityOnOrder":[{"Quantity":5699106,"Date":"2026-11-25T00:00:00"}],"SurchargeMessages":null}]}})MOUSER";
  vector<MouserProductDetails> products;
  string error;
  assert(parseMouserSearchResponse(body, products, &error));
  assert(products.size() == 1);

  const auto& part = products.front();
  assert(part.vendorMetadata.provider == kVendorProviderMouser);
  assert(part.vendorMetadata.providerProductNumber == "603-RC0603FR-0710KL");
  assert(part.vendorMetadata.manufacturerPartNumber == "RC0603FR-0710KL");
  assert(part.manufacturerName == "YAGEO");
  assert(part.categoryName == "Thick Film Resistors - SMD");
  assert(part.quantityAvailable == "3100087");
  assert(part.unitPrice.rfind("0,378 zł", 0) == 0);
  assert(part.datasheetUrl == "https://www.mouser.com/catalog/specsheets/YAGEO_PYu_RC_Group_51_RoHS_L_12.pdf");
  assert(part.productUrl.rfind("https://www.mouser.pl/en/ProductDetail/YAGEO/RC0603FR-0710KL?qs=", 0) == 0);
  assert(part.orderable && part.productStatus.empty());
  assert(part.parameters.size() == 4);
}

// Mouser gives this Würth bead packaging attributes only; the impedance and frequency come from the description.
void testMouserFerriteParametersFromDescription() {
  const string body = R"MOUSER({"Errors":[],"SearchResults":{"Parts":[{"Description":"Ferrite Beads WE-MPSB Ferrite 100MHz 100Ohm AECQ2","Category":"Ferrite Beads","Manufacturer":"Wurth Elektronik","ManufacturerPartNumber":"74279226101","MouserPartNumber":"710-74279226101","ProductAttributes":[{"AttributeName":"Packaging","AttributeValue":"Reel"},{"AttributeName":"Standard Pack Qty","AttributeValue":"2500"}]},{"Description":"Ferrite Beads 600 Ohms @ 100 MHz 0603","Category":"Ferrite Beads","ManufacturerPartNumber":"BLM18AG601SN1D","MouserPartNumber":"81-BLM18AG601SN1D"},{"Description":"Fixed Inductors 100MHz 100Ohm","Category":"Fixed Inductors","ManufacturerPartNumber":"X1","MouserPartNumber":"1-X1"}]}})MOUSER";
  vector<MouserProductDetails> products;
  string error;
  assert(parseMouserSearchResponse(body, products, &error));
  assert(products.size() == 3);
  const auto value = [](const MouserProductDetails& part, const string& name) {
    for (const auto& parameter : part.parameters) {
      if (parameter.name == name) return parameter.value;
    }
    return string();
  };
  assert(value(products[0], "Impedance") == "100 Ohm");
  assert(value(products[0], "Frequency") == "100 MHz");
  assert(products[0].vendorMetadata.parameters.size() == products[0].parameters.size());
  assert(value(products[1], "Impedance") == "600 Ohms");
  assert(value(products[1], "Frequency") == "100 MHz");
  // Only ferrite beads are read this way.
  assert(products[2].parameters.empty());

  // The scanned placeholder merges the record, and the label then carries both values.
  InventoryItem scanned;
  scanned.id = "scanned-mouser-bead";
  scanned.partName = "Scanned Mouser Item";
  scanned.manufacturer = "Wurth";
  scanned.category = "Unsorted";
  scanned.quantity = 3;
  scanned.sku = "74279226101";
  assert(app_actions::mergeMouserMetadata(scanned, products[0]));
  LabelPrinterService service(make_unique<MockPrinterBackend>());
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  const auto plan = service.buildLabelPlan(scanned);
  assert(plan.categoryHeader == "Ferrite Bead");
  assert(plan.mainValue == "74279226101");
  assert(plan.parameters.size() == 2);
  assert(plan.parameters[0].caption == "IMPEDANCE");
  assert(plan.parameters[0].value == "100Ω");
  assert(plan.parameters[1].caption == "FREQUENCY");
  assert(plan.parameters[1].value == "100MHz");
}

// The parameters Mouser's description gives, by label.
string mouserDescribed(const string& category, const string& description, const string& label) {
  for (const auto& parameter : mouserDescriptionParameters(category, description)) {
    if (parameter.name == label) return parameter.value;
  }
  return {};
}

// Mouser sends packaging as its only attribute, so the matcher's values come from the description. These are
// descriptions as Mouser printed them in live answers (2026-10-27), and the shapes around them.
void testMouserDescriptionParameters() {
  const string resistors = "Thick Film Resistors - SMD";
  assert(mouserDescribed(resistors, "Thick Film Resistors - SMD 10K   OHM   1%", "Resistance") == "10 kOhms");
  assert(mouserDescribed(resistors, "Thick Film Resistors - SMD 10K   OHM   1%", "Tolerance") == "\xC2\xB1" "1%");
  assert(mouserDescribed(resistors, "Thick Film Resistors - SMD 10K   OHM   1%", "Package / Case").empty());
  assert(mouserDescribed(resistors, "General Purpose Chip Resistor 0603, 10kOhms, 1%, 1/10W", "Package / Case") == "0603");
  assert(mouserDescribed(resistors, "General Purpose Chip Resistor 0603, 10kOhms, 1%, 1/10W", "Resistance") == "10 kOhms");
  assert(mouserDescribed(resistors, "Thin Film Resistors - SMD MCT 0603-25 0.1% PW 10K", "Resistance") == "10 kOhms");
  assert(mouserDescribed(resistors, "Thin Film Resistors - SMD MCT 0603-25 0.1% PW 10K", "Package / Case") == "0603");
  assert(mouserDescribed(resistors, "Resistor 4R7 5% 0805", "Resistance") == "4.7 Ohms");
  assert(mouserDescribed(resistors, "Resistor 4K7 5% 0805", "Resistance") == "4.7 kOhms");
  assert(mouserDescribed("Current Sense Resistors - SMD", "Current Sense Resistors 5 mOhm 1% 2512", "Resistance") == "5 mOhms");
  assert(mouserDescribed(resistors, "Resistor 1M OHM 1% 0402", "Resistance") == "1 MOhms");
  // Two different values: the text is about something else too, so nothing is read.
  assert(mouserDescribed(resistors, "Resistor 10K OHM 1% 22K", "Resistance").empty());
  // A pack of two sizes names no size.
  assert(mouserDescribed(resistors, "Resistor 10K OHM 0603 0805", "Package / Case").empty());
  // Networks, thermistors and other categories are not read as chip resistors.
  assert(mouserDescriptionParameters("Resistor Networks & Arrays", "Resistor Networks 10K OHM 0603").empty());
  assert(mouserDescriptionParameters("NTC (Negative Temperature Coefficient) Thermistors", "NTC 10K OHM 0603").empty());
  assert(mouserDescriptionParameters("Headers & Wire Housings", "Headers 2X5 POS HDR 10K").empty());
  assert(mouserDescriptionParameters(resistors, "").empty());
  // std::regex crashes on a very long text, so none of it is read.
  assert(mouserDescriptionParameters(resistors, "10K OHM 0603" + string(2000, ' ')).empty());

  const string ceramics = "Multilayer Ceramic Capacitors MLCC - SMD/SMT";
  // 100KPF is 100 000 pF, which is 100 nF.
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 100KPF 50V 10%", "Capacitance") == "100 nF");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 100KPF 50V 10%", "Voltage - Rated") == "50V");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 100KPF 50V 10%", "Package / Case").empty());
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 50V 0.1uF X7R 0603 10%", "Capacitance") == "100 nF");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 50V 0.1uF X7R 0603 10%", "Temperature Coefficient") == "X7R");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 50V 0.1uF X7R 0603 10%", "Package / Case") == "0603");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT .1UF 50V 5% 0603", "Capacitance") == "100 nF");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 10uF 6.3V X5R 0805", "Capacitance") == "10 \xC2\xB5" "F");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 10uF 6.3V X5R 0805", "Voltage - Rated") == "6.3V");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 22pF 50V C0G 0402", "Capacitance") == "22 pF");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 22pF 50V NP0 0402", "Temperature Coefficient") == "NP0");
  assert(mouserDescribed(ceramics, "MLCC - SMD/SMT 22pF 50V 100V 0402", "Voltage - Rated").empty());
  // Electrolytics are not read: their descriptions do not name the can.
  assert(mouserDescriptionParameters("Aluminum Electrolytic Capacitors - Radial Leaded", "Aluminum Electrolytic 100uF 25V").empty());

  assert(mouserDescribed("Power Inductors - SMD", "Power Inductors - SMD 10uH 20% SMD 1210 AEC-Q200", "Inductance") == "10 \xC2\xB5" "H");
  assert(mouserDescribed("Power Inductors - SMD", "Power Inductors - SMD 10uH 20% SMD 1210 AEC-Q200", "Package / Case") == "1210");
  assert(mouserDescribed("RF Inductors - SMD", "RF Inductors - SMD 100nH 5%", "Inductance") == "100 nH");
  // A bead is read by its own rule, not as an inductor.
  assert(mouserDescriptionParameters("Ferrite Beads", "Ferrite Beads 10uH").empty());

  assert(mouserDescribed("Single Colour LEDs", "Single Colour LEDs RED 630nm LED 0603 Surface Mount", "Color") == "Red");
  assert(mouserDescribed("Single Colour LEDs", "Single Colour LEDs RED 630nm LED 0603 Surface Mount", "Package / Case") == "0603");
  assert(mouserDescribed("Single Colour LEDs", "LEDs RED/GREEN 0603", "Color").empty());
  assert(mouserDescriptionParameters("LED Drivers", "LED Drivers RED 0603").empty());

  assert(mouserDescribed("Crystals", "Crystals Xtal 3215 2-SMD 0.032768MHz Tol  20ppm", "Frequency") == "32.768 kHz");
  assert(mouserDescribed("Crystals", "Crystals Xtal 3215 2-SMD 0.032768MHz Tol  20ppm", "Size / Dimension") == "3.20mm x 1.50mm");
  assert(mouserDescribed("Crystals", "Crystals 8 MHz 18pF HC-49", "Frequency") == "8 MHz");
  assert(mouserDescribed("Crystals", "Crystals 8 MHz 18pF HC-49", "Package / Case") == "HC-49");
  assert(mouserDescriptionParameters("Crystal Oscillators", "Oscillators 8 MHz").empty());

  assert(mouserDescribed("Surface Mount Fuses", "Fuse 500mA 63V 0603", "Current Rating (Amps)") == "500 mA");
  assert(mouserDescribed("Surface Mount Fuses", "Fuse 1.5A 32V 1206", "Current Rating (Amps)") == "1.5 A");
  assert(mouserDescriptionParameters("Fuse Holders", "Fuse Holders 5A").empty());
}

vector<MouserProductDetails> readMouserFixture(const string& name) {
  const auto path = filesystem::path(Inventatory_TEST_SOURCE_DIR) / "tests" / "fixtures" / ("mouser-live-" + name + ".json");
  ifstream input(path, ios::binary);
  assert(input.good());
  const string body((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
  vector<MouserProductDetails> products;
  string error;
  assert(parseMouserSearchResponse(body, products, &error));
  assert(!products.empty());
  return products;
}

vector<VendorCandidate> mouserCandidates(const string& name) {
  vector<VendorCandidate> candidates;
  for (const auto& product : readMouserFixture(name)) candidates.push_back(mouserCandidate(product));
  return candidates;
}

// The picker on real Mouser answers. A part that "fits" must say so in its own description: the value and the
// chip size the line asks for. A part whose text leaves one out is listed, but under the "might not match" heading.
void testMouserPickerOnLiveAnswers() {
  const auto resistors = mouserCandidates("resistor-10k-0603");
  const auto resistorLine = syntheticBomLine("10K", "R_0603_1608Metric");
  const auto ranked = rankBomPickerCandidates(resistorLine, 10, resistors);
  assert(!ranked.entries.empty());
  size_t fitting = 0;
  for (const auto& entry : ranked.entries) {
    if (!entry.fits) continue;
    ++fitting;
    // "10K OHM", "10 kOhms" and "10 kOhm" all name the value; the size is written out in every one.
    string text = toUpper(entry.candidate.description);
    text.erase(remove(text.begin(), text.end(), ' '), text.end());
    assert(text.find("10K") != string::npos);
    assert(text.find("0603") != string::npos);
    assert(containsInsensitive(entry.candidate.category, "resistors"));
  }
  assert(fitting > 0);
  // Fitting parts come before the others, so Best is a fitting part.
  assert(ranked.entries.front().fits);
  for (const auto& candidate : resistors) {
    if (candidate.category.find("Thermistor") != string::npos) assert(!bomPickerFits(resistorLine, candidate));
  }

  const auto capacitors = mouserCandidates("capacitor-100nf-0603");
  const auto capacitorLine = syntheticBomLine("100nF", "C_0603_1608Metric");
  size_t capacitorsFitting = 0;
  for (const auto& candidate : capacitors) {
    if (!bomPickerFits(capacitorLine, candidate)) continue;
    ++capacitorsFitting;
    const auto text = toUpper(candidate.description);
    assert(text.find("0603") != string::npos);
    assert(text.find("100KPF") != string::npos || text.find("0.1UF") != string::npos || text.find(".1UF") != string::npos ||
           text.find("100NF") != string::npos || text.find("0.10UF") != string::npos);
  }
  assert(capacitorsFitting > 0);

  // Headers carry no description-readable value: nothing is verified, so no part is called Best.
  const auto headers = mouserCandidates("header-2x5");
  for (const auto& candidate : headers) assert(!bomPickerFits(syntheticBomLine("Conn_02x05", "PinHeader_2x05_P2.54mm_Vertical"), candidate));

  // A part number the line names fits by its number, whatever the text says.
  const auto inductors = mouserCandidates("inductor-10uh");
  size_t inductorsFitting = 0;
  for (const auto& candidate : inductors) {
    if (bomPickerFits(syntheticBomLine("10uH", "L_1210_3225Metric"), candidate)) {
      ++inductorsFitting;
      assert(containsInsensitive(candidate.description, "1210"));
      assert(containsInsensitive(candidate.description, "10uH"));
    }
  }
  assert(inductorsFitting > 0);

  // An LED line fits by its chip size, as at DigiKey: the description must name the size.
  const auto leds = mouserCandidates("led-red-0603");
  size_t ledsFitting = 0;
  for (const auto& candidate : leds) {
    if (!bomPickerFits(syntheticBomLine("LED", "LED_0603_1608Metric"), candidate)) continue;
    ++ledsFitting;
    assert(containsInsensitive(candidate.description, "0603"));
  }
  assert(ledsFitting > 0);
  // A colour the line names is a parameter of the part, read from the description.
  for (const auto& candidate : leds) {
    if (vendorParameter(candidate, "Color") == "Red") assert(containsInsensitive(candidate.description, "RED"));
  }

  // A crystal fits by its frequency and its size code.
  const auto crystals = mouserCandidates("crystal-32khz-3215");
  size_t crystalsFitting = 0;
  for (const auto& candidate : crystals) {
    if (!bomPickerFits(syntheticBomLine("32.768kHz", "Crystal_SMD_3215-2Pin_3.2x1.5mm"), candidate)) continue;
    ++crystalsFitting;
    assert(containsInsensitive(candidate.description, "3215"));
  }
  assert(crystalsFitting > 0);
}

// Mouser answers "InvalidCharacters" (HTTP 400) to a search with µ in it, and DigiKey's wording of a value has one.
void testMouserSearchWords() {
  assert(mouserSearchWords("10 \xC2\xB5" "F 0805 (2012 Metric)") == "10 uF 0805 (2012 Metric)");
  assert(mouserSearchWords("4.7 \xCE\xBC" "H 1210") == "4.7 uH 1210");
  assert(mouserSearchWords("100 \xCE\xA9 0603") == "100 ohm 0603");
  assert(mouserSearchWords("  plain 0603  ") == "plain 0603");
  // A character with no ASCII form is dropped, and the gap it leaves is closed.
  assert(mouserSearchWords("a \xE2\x82\xAC b") == "a b");
  assert(mouserSearchWords("\xE2\x82\xAC").empty());
  // A cut-off sequence is dropped, never read past the end.
  assert(mouserSearchWords("abc\xE2\x82") == "abc");
  // The wording the picker sends for a 10 uF capacitor reads the same after the change.
  const auto queries = bomPickerQueries(syntheticBomLine("10uF", "C_0805_2012Metric"), "");
  assert(!queries.empty());
  for (const auto& query : queries) {
    for (const unsigned char character : mouserSearchWords(query)) assert(character < 0x80);
  }
}

void testMouserCandidateMapping() {
  MouserProductDetails product;
  product.vendorMetadata.provider = kVendorProviderMouser;
  product.vendorMetadata.providerProductNumber = "603-RC0603FR-0710KL";
  product.vendorMetadata.manufacturerPartNumber = "RC0603FR-0710KL";
  product.manufacturerName = "YAGEO";
  product.categoryName = "Thick Film Resistors - SMD";
  product.productDescription = "Thick Film Resistors - SMD 10kOhms 1% 0603";
  product.quantityAvailable = "5000";
  product.productStatus = "New at Mouser";
  product.productUrl = "https://www.mouser.com/ProductDetail/YAGEO/RC0603FR-0710KL";
  auto candidate = mouserCandidate(product);
  assert(candidate.manufacturerPartNumber == "RC0603FR-0710KL");
  assert(candidate.manufacturer == "YAGEO");
  // A new part is in full production; it is not ranked below an active one.
  assert(candidate.status == "Active");
  assert(!candidate.discontinued);
  assert(!candidateEndOfLife(candidate));
  assert(candidate.stock.value_or(0) == 5000);
  assert(vendorParameter(candidate, "Resistance") == "10 kOhms");
  assert(vendorParameter(candidate, "Package / Case") == "0603");
  assert(candidate.productUrl == product.productUrl);

  // An attribute Mouser sent wins over the description.
  product.parameters = {{"Package / Case", "0805"}};
  candidate = mouserCandidate(product);
  assert(vendorParameter(candidate, "Package / Case") == "0805");

  product.productStatus = "Obsolete";
  assert(candidateEndOfLife(mouserCandidate(product)));
  product.orderable = false;
  assert(mouserCandidate(product).discontinued);
  product.productUrl = "https://example.org/phish";
  assert(mouserCandidate(product).productUrl.empty());

  assert(bomPickerSearchable(kVendorProviderMouser));
  assert(bomPickerSearchable(kVendorProviderDigiKey));
  assert(bomPickerSearchable(kVendorProviderTme));
  assert(!bomPickerSearchable("farnell"));
  assert(!bomPickerStoreNote(kVendorProviderMouser).empty());
  assert(bomPickerStoreNote(kVendorProviderDigiKey).empty());
  assert(bomPickerStoreNote(kVendorProviderTme).empty());
}

// Shaped like a live part-number answer for a Polish account: localized price text in PLN,
// counts as strings. Part numbers and amounts are synthetic.
void testMouserOfferParsing() {
  const string body =
      R"({"Errors":[],"SearchResults":{"NumberOfResult":5,"Parts":[)"
      R"({"MouserPartNumber":"999-SYN-CAP-0100","ManufacturerPartNumber":"SYN-CAP-0100","Manufacturer":"Synthetic Parts Co",)"
      R"("ProductDetailUrl":"https://www.mouser.pl/en/ProductDetail/Synthetic/SYN-CAP-0100?qs=synthetic",)"
      R"("Min":"1","Mult":"1","Reeling":true,"AvailabilityInStock":"7812462","Availability":"7812462 In Stock",)"
      R"("LifecycleStatus":null,"PriceBreaks":[{"Quantity":10,"Price":"0,114 zł","Currency":"PLN"},)"
      R"({"Quantity":1,"Price":"0,453 zł","Currency":"PLN"},{"Quantity":10000,"Price":"0,026 zł","Currency":"PLN"}]},)"
      R"({"MouserPartNumber":"999-SYN-OPA-0200","ManufacturerPartNumber":"SYN-OPA-0200","Manufacturer":"Other Maker",)"
      R"("Min":"2,500","Mult":"2,500","AvailabilityInStock":null,"LifecycleStatus":"Not Recommended for New Designs",)"
      R"("PriceBreaks":[]},)"
      R"({"MouserPartNumber":"999-SYN-OPA-0300","Min":"2,500","Mult":"2,500",)"
      R"("PriceBreaks":[{"Quantity":2500,"Price":"1.234,50 zł","Currency":"PLN"}]},)"
      R"({"MouserPartNumber":"999-SYN-MIX-0400","PriceBreaks":[{"Quantity":1,"Price":"0,50 zł","Currency":"PLN"},)"
      R"({"Quantity":10,"Price":"€0.10","Currency":"EUR"}]},)"
      R"({"MouserPartNumber":"999-SYN-BAD-0500","PriceBreaks":[{"Quantity":1,"Price":"0,50 zł","Currency":"PLN"},)"
      R"({"Quantity":10,"Price":"Call","Currency":"PLN"}]},)"
      R"({"MouserPartNumber":"999-SYN-UNC-0600","PriceBreaks":[{"Quantity":1,"Price":"$1,234","Currency":"USD"}]},)"
      R"({"MouserPartNumber":"999-SYN-HNT-0700","PriceBreaks":[{"Quantity":1,"Price":"1,234 z\u0142","Currency":"PLN"},)"
      R"({"Quantity":10,"Price":"0,986 z\u0142","Currency":"PLN"}]}]}})";
  vector<MouserProductDetails> products;
  string error;
  assert(parseMouserSearchResponse(body, products, &error));
  assert(products.size() == 7);

  // Every break is kept, sorted, in the currency Mouser named.
  const auto& capacitor = products[0];
  assert(capacitor.offer.has_value());
  const auto& offer = *capacitor.offer;
  assert(offer.provider == kVendorProviderMouser);
  assert(offer.sku == "999-SYN-CAP-0100");
  assert(offer.manufacturer == "Synthetic Parts Co");
  assert(offer.manufacturerPartNumber == "SYN-CAP-0100");
  assert(offer.productUrl == capacitor.productUrl);
  assert(offer.currency == "PLN");
  assert(offer.breaks.size() == 3);
  assert(offer.breaks[0].quantity == 1);
  assert(offer.breaks[0].unitMicros == 453000);
  assert(offer.breaks[1].quantity == 10);
  assert(offer.breaks[1].unitMicros == 114000);
  assert(offer.breaks[2].quantity == 10000);
  assert(offer.breaks[2].unitMicros == 26000);
  assert(offer.stock == 7812462ULL);
  assert(offer.minimumOrder == 1);
  assert(offer.multiple == 1);
  assert(offer.orderable);
  assert(offer.fetchedAt == 0);

  // No price breaks: no offer, though the record is still listed.
  assert(!products[1].offer.has_value());
  // Grouped counts are read; unknown stock stays unknown.
  const auto& reel = products[2].offer;
  assert(reel.has_value());
  assert(reel->minimumOrder == 2500);
  assert(reel->multiple == 2500);
  assert(reel->breaks.front().unitMicros == 1234500000);
  assert(!reel->stock.has_value());
  // Two currencies, or one unreadable price, drop the whole offer.
  assert(!products[3].offer.has_value());
  assert(!products[4].offer.has_value());
  // A list whose only price could be 1,234 or 1.234 is dropped, never guessed.
  assert(!products[5].offer.has_value());
  // A clear price in the same list settles it: "0,986" makes the comma the decimal point.
  const auto& hinted = products[6].offer;
  assert(hinted.has_value());
  assert(hinted->breaks[0].unitMicros == 1234000);
  assert(hinted->breaks[1].unitMicros == 986000);
}

void testMouserEmptyPartsIsSuccess() {
  vector<MouserProductDetails> products(1);
  string error = "unchanged";
  assert(parseMouserSearchResponse(R"({"Errors":[],"SearchResults":{"NumberOfResult":0,"Parts":[]}})", products,
                                   &error));
  assert(products.empty());
  assert(error == "unchanged");
  // Absent lists are absent data, not an error.
  assert(parseMouserSearchResponse(R"({"Errors":null,"SearchResults":null})", products, &error));
  assert(products.empty());
  assert(parseMouserSearchResponse("{}", products, &error));
  assert(products.empty());
  // A record without either part number cannot be matched and is left out.
  assert(parseMouserSearchResponse(R"({"SearchResults":{"Parts":[{"Description":"Synthetic part"},"text"]}})", products,
                                   &error));
  assert(products.empty());
  assert(error == "unchanged");
}

void testMouserErrorsListFails() {
  vector<MouserProductDetails> products;
  string error;
  // The client redacts the key from the message; this test does the same.
  const string key = kSyntheticMouserKey;
  const string echoed = R"({"Errors":[{"Id":0,"Code":"Invalid","Message":"Request refused for )" + key +
                        R"(","PropertyName":""}],"SearchResults":null})";
  assert(!parseMouserSearchResponse(echoed, products, &error));
  assert(error.rfind("Mouser: Request refused for", 0) == 0);
  const auto shown = redactMouserKey(error, key);
  assert(shown.find(key) == string::npos);
  assert(shown == "Mouser: Request refused for [key]");
  assert(shown.find("DigiKey") == string::npos);

  // A key error reads as a rejected key, a limit error as the limit; neither echoes the key.
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Code":"Invalid","Message":"The API key )" + key +
                                        R"( is not valid."}]})",
                                    products, &error));
  assert(error == "Mouser rejected the API key");
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Message":"Maximum calls per minute exceeded"}]})", products,
                                    &error));
  assert(error == "Mouser request limit reached; try again later");
  // The request's keyword field is not the key.
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Message":"Keyword is required"}]})", products, &error));
  assert(error == "Mouser: Keyword is required");

  // Errors fail the response even when it also lists parts.
  assert(!parseMouserSearchResponse(
      R"({"Errors":[{"Message":"Synthetic failure"}],"SearchResults":{"Parts":[{"MouserPartNumber":"999-SYN-0001"}]}})",
      products, &error));
  assert(products.empty());
  assert(error == "Mouser: Synthetic failure");
  // An entry without a message still fails.
  assert(!parseMouserSearchResponse(R"({"Errors":[{}]})", products, &error));
  assert(error == "Mouser returned an error");
}

void testMouserNonObjectBodyFails() {
  vector<MouserProductDetails> products(1);
  string error;
  for (const char* body : {"<html>Service unavailable</html>", "[1,2]", R"([{"MouserPartNumber":"999-SYN-0001"}])",
                           R"("text")", "", "{\"Errors\":"}) {
    error.clear();
    assert(!parseMouserSearchResponse(body, products, &error));
    assert(products.empty());
    assert(error == "Unable to parse the Mouser response");
  }
}

void testMouserStockForms() {
  // AvailabilityInStock may be a JSON number or a string, with or without thousands separators.
  assert(parseSyntheticMouserPart(R"(,"AvailabilityInStock":1234)").quantityAvailable == "1234");
  assert(parseSyntheticMouserPart(R"(,"AvailabilityInStock":"1234")").quantityAvailable == "1234");
  assert(parseSyntheticMouserPart(R"(,"AvailabilityInStock":"1,234")").quantityAvailable == "1234");
  // Without it, the count is the leading number of Availability.
  assert(parseSyntheticMouserPart(R"(,"Availability":"1,234 In Stock")").quantityAvailable == "1234");
  assert(parseSyntheticMouserPart(R"(,"AvailabilityInStock":null,"Availability":"7 In Stock")").quantityAvailable ==
         "7");
  // Text that holds no count leaves the stock unknown.
  assert(parseSyntheticMouserPart(R"(,"Availability":"On Order")").quantityAvailable.empty());
  assert(parseSyntheticMouserPart(R"(,"Availability":"12.5k Available")").quantityAvailable.empty());
  assert(parseSyntheticMouserPart("").quantityAvailable.empty());
}

void testMouserOrderableStatus() {
  const auto discontinued = parseSyntheticMouserPart(R"(,"IsDiscontinued":"true")");
  assert(!discontinued.orderable);
  assert(discontinued.productStatus == "Discontinued");
  assert(!parseSyntheticMouserPart(R"(,"IsDiscontinued":"TRUE")").orderable);
  assert(!parseSyntheticMouserPart(R"(,"IsDiscontinued":true)").orderable);

  // The maker stopped making it, but Mouser still sells the stock: orderable, with the status kept.
  const auto obsolete = parseSyntheticMouserPart(R"(,"LifecycleStatus":"Obsolete")");
  assert(obsolete.orderable);
  assert(obsolete.productStatus == "Obsolete");

  const auto active = parseSyntheticMouserPart(R"(,"LifecycleStatus":"New Product","IsDiscontinued":"false")");
  assert(active.orderable);
  assert(active.productStatus == "New Product");
  const auto plain = parseSyntheticMouserPart(R"(,"ManufacturerPartNumber":"SYN-0001")");
  assert(plain.orderable);
  assert(plain.productStatus.empty());
}

void testMouserPartNumberMatching() {
  MouserProductDetails product;
  product.vendorMetadata.manufacturerPartNumber = "SYN-MCU-0103C8";
  product.vendorMetadata.providerProductNumber = "999-SYN-MCU-0103C8";
  // Letter case and punctuation are ignored.
  assert(mouserPartNumberMatches("syn-mcu-0103c8", product));
  assert(mouserPartNumberMatches("SYNMCU0103C8", product));
  assert(mouserPartNumberMatches(" syn mcu/0103c8 ", product));
  // The Mouser part number matches as well.
  assert(mouserPartNumberMatches("999-SYN-MCU-0103C8", product));
  assert(mouserPartNumberMatches("999synmcu0103c8", product));
  // Containment is not a match.
  assert(!mouserPartNumberMatches("SYN-MCU-0103", product));
  assert(!mouserPartNumberMatches("SYN-MCU-0103C8X", product));
  assert(!mouserPartNumberMatches("", product));
  assert(!mouserPartNumberMatches("--", product));
  MouserProductDetails empty;
  assert(!mouserPartNumberMatches("SYN-MCU-0103C8", empty));
}

void testMouserCandidateChoice() {
  MouserProductDetails first;
  first.vendorMetadata.manufacturerPartNumber = "SYN-0001";
  first.vendorMetadata.providerProductNumber = "999-SYN-0001";
  first.manufacturerName = "Synthetic Parts Co";
  MouserProductDetails second = first;
  second.vendorMetadata.providerProductNumber = "998-SYN-0001";
  second.manufacturerName = "Example Components";

  // One candidate is the answer.
  assert(chooseMouserCandidate({first}, "SYN-0001", "") == 0);
  assert(chooseMouserCandidate({first}, "SYN-0001", "synthetic parts co") == 0);
  // Two are told apart by the manufacturer, in any letter case.
  const vector<MouserProductDetails> both = {first, second};
  assert(chooseMouserCandidate(both, "SYN-0001", "EXAMPLE COMPONENTS") == 1);
  assert(chooseMouserCandidate(both, "SYN-0001", " Synthetic Parts Co ") == 0);
  // Without a manufacturer, or with one that keeps none or both, no product is chosen.
  assert(chooseMouserCandidate(both, "SYN-0001", "") == both.size());
  assert(chooseMouserCandidate(both, "SYN-0001", "Another Maker") == both.size());
  const vector<MouserProductDetails> sameMaker = {first, first};
  assert(chooseMouserCandidate(sameMaker, "SYN-0001", "Synthetic Parts Co") == sameMaker.size());
  assert(chooseMouserCandidate({}, "SYN-0001", "") == 0);
}

void testMouserKeyRedaction() {
  const string key = kSyntheticMouserKey;
  assert(redactMouserKey("start " + key + " middle " + key + key + " end", key) ==
         "start [key] middle [key][key] end");
  assert(redactMouserKey("no secret here", key) == "no secret here");
  assert(redactMouserKey("Mouser request failed (HTTP 500)", key) == "Mouser request failed (HTTP 500)");
  // An empty key redacts nothing, and a key that reads like the marker still ends.
  assert(redactMouserKey("text", "") == "text");
  assert(redactMouserKey("a [key] b", "[key]") == "a [key] b");
}

void testMouserConfigValidity() {
  assert(!MouserConfig{}.valid());
  assert(!MouserConfig{"synthetic key"}.valid());
  assert(!MouserConfig{"synthetic\tkey"}.valid());
  assert(!MouserConfig{" synthetic"}.valid());
  assert(!MouserConfig{string("synthetic\x01key")}.valid());
  assert(!MouserConfig{string("synthetic\x7fkey")}.valid());
  assert(MouserConfig{kSyntheticMouserKey}.valid());
  assert(MouserConfig{string(256, 'a')}.valid());
  assert(!MouserConfig{string(257, 'a')}.valid());
}

// The guards that answer before any request: these calls make no network traffic.
void testMouserLookupGuardsMakeNoRequest() {
  MouserApiClient client(MouserConfig{kSyntheticMouserKey});
  MouserLookupOutcome outcome = MouserLookupOutcome::Found;
  string error;
  // A part number shorter than 2 bytes or longer than 100 cannot be asked for.
  for (const string& partNumber : {string("A"), string("  B  "), string(), string(101, 'A')}) {
    outcome = MouserLookupOutcome::Found;
    assert(!client.lookupByPartNumber(partNumber, outcome, &error).has_value());
    assert(outcome == MouserLookupOutcome::NoMatch);
  }
  // Without a valid key nothing is sent, and the message names Mouser only.
  MouserApiClient unconfigured(MouserConfig{});
  assert(!unconfigured.lookupByPartNumber("SYN-0001", outcome, &error).has_value());
  assert(outcome == MouserLookupOutcome::Failed);
  assert(error.find("Mouser") != string::npos);
  assert(error.find("DigiKey") == string::npos);
  error.clear();
  assert(!unconfigured.testConnection(&error));
  assert(error.find("Mouser") != string::npos);
  assert(error.find("DigiKey") == string::npos);
}

void testMouserPartNames() {
  const auto name = [](const string& category, const string& description) {
    return mouserPartName(category, "NUMBER-1", mouserDescriptionParameters(category, description));
  };
  assert(name("Thick Film Resistors - SMD", "Thick Film Resistors - SMD 10K   OHM   1% 0603") == "Resistor 10 kOhms 1% 0603");
  const auto capacitor = name("Multilayer Ceramic Capacitors MLCC - SMD/SMT",
                              "Multilayer Ceramic Capacitors MLCC - SMD/SMT 50V 0.1uF X7R 0603 10%");
  assert(capacitor.rfind("Capacitor ", 0) == 0);
  for (const char* part : {"50", "X7R", "10%", "0603"}) assert(capacitor.find(part) != string::npos);
  assert(capacitor.find("MLCC") == string::npos);
  // Nothing to build a name from.
  assert(name("MOSFETs", "MOSFETs N-Ch 30V 5.7A") == "NUMBER-1");
  assert(mouserPartName("", "", {}).empty());
}

// One synthetic Mouser product, as a lookup returns it. Every value is made up.
MouserProductDetails syntheticMouserProduct() {
  MouserProductDetails details;
  details.vendorMetadata.provider = kVendorProviderMouser;
  details.vendorMetadata.providerProductNumber = "999-SYN-OPA-0001";
  details.vendorMetadata.manufacturerPartNumber = "SYN-OPA-0001";
  details.vendorMetadata.title = "Synthetic dual amplifier";
  details.vendorMetadata.categoryPath = {"Synthetic Amplifiers"};
  details.vendorMetadata.productUrl = "https://example.invalid/mouser/999-SYN-OPA-0001";
  details.manufacturerName = "Synthetic Parts Co";
  details.productDescription = "Synthetic dual amplifier";
  details.categoryName = "Synthetic Amplifiers";
  details.parameters = {{"Package / Case", "SOIC-8"}, {"Number of Channels", "2 Channel"}};
  details.packageName = "SOIC-8";
  details.datasheetUrl = "https://example.invalid/mouser/syn-opa-0001.pdf";
  details.productUrl = details.vendorMetadata.productUrl;
  details.quantityAvailable = "1234";
  details.unitPrice = "$0.42";
  return details;
}

void testMouserMergeKeepsSelectedIdentity() {
  const auto mouser = syntheticMouserProduct();

  // An empty item takes Mouser as its selected source and is filled from the record.
  InventoryItem item;
  assert(app_actions::mergeMouserMetadata(item, mouser));
  assert(item.vendorMetadata.provider == "mouser");
  assert(item.vendorMetadata.providerProductNumber == "999-SYN-OPA-0001");
  assert(item.vendorMetadata.manufacturerPartNumber == "SYN-OPA-0001");
  assert(item.vendorMetadata.productUrl == "https://example.invalid/mouser/999-SYN-OPA-0001");
  // Mouser's text and prices are not stored, so the part is called by its number.
  assert(item.partName == "SYN-OPA-0001");
  assert(item.vendorMetadata.title.empty());
  assert(item.manufacturer == "Synthetic Parts Co");
  assert(item.category == "Synthetic Amplifiers");
  assert(item.sku == "SYN-OPA-0001");
  assert(item.datasheetUrl == "https://example.invalid/mouser/syn-opa-0001.pdf");
  assert(item.productUrl == "https://example.invalid/mouser/999-SYN-OPA-0001");
  assert(item.syncStatus == "synced");
  assert(item.vendorSources.empty());
  const auto parameterValue = [&](const string& name) {
    for (const auto& parameter : item.parameters) {
      if (parameter.name == name) return parameter.value;
    }
    return string();
  };
  assert(parameterValue("Number of Channels") == "2 Channel");
  assert(parameterValue("Quantity Available").empty());
  assert(parameterValue("Unit Price").empty());
  assert(originProvider(item) == "mouser");
  // The same product again changes nothing.
  assert(!app_actions::mergeMouserMetadata(item, mouser));

  // An item bound to DigiKey keeps DigiKey as its selected source and keeps Mouser beside it.
  InventoryItem digiKeyItem;
  digiKeyItem.vendorMetadata.provider = "digikey";
  digiKeyItem.vendorMetadata.providerProductNumber = "SYN-0001-ND";
  assert(app_actions::mergeMouserMetadata(digiKeyItem, mouser));
  assert(digiKeyItem.vendorMetadata.provider == "digikey");
  assert(digiKeyItem.vendorMetadata.providerProductNumber == "SYN-0001-ND");
  assert(digiKeyItem.vendorSources.size() == 1);
  assert(digiKeyItem.vendorSources.front().provider == "mouser");
  assert(digiKeyItem.vendorSources.front().providerProductNumber == "999-SYN-OPA-0001");
  assert(!app_actions::mergeMouserMetadata(digiKeyItem, mouser));
  assert(digiKeyItem.vendorSources.front().title.empty());

  // What an older version has saved is not thrown away by a refresh.
  item.partName = item.vendorMetadata.title = digiKeyItem.vendorSources.front().title = "Synthetic dual amplifier";
  item.parameters.push_back({"Unit Price", "$0.40"});
  app_actions::mergeMouserMetadata(item, mouser);
  app_actions::mergeMouserMetadata(digiKeyItem, mouser);
  assert(item.partName == "Synthetic dual amplifier");
  assert(item.vendorMetadata.title == "Synthetic dual amplifier");
  assert(parameterValue("Unit Price") == "$0.40");
  assert(digiKeyItem.vendorSources.front().title == "Synthetic dual amplifier");

  // A record without a Mouser part number is neither applied nor stored.
  MouserProductDetails unnamed;
  unnamed.vendorMetadata.provider = kVendorProviderMouser;
  unnamed.vendorMetadata.manufacturerPartNumber = "SYN-OPA-0001";
  InventoryItem empty;
  assert(!app_actions::mergeMouserMetadata(empty, unnamed));
  assert(empty.vendorMetadata.provider.empty());
  assert(!app_actions::mergeMouserMetadata(digiKeyItem, unnamed));
  assert(digiKeyItem.vendorSources.size() == 1);
}

void testMouserRecordConflictGuard() {
  const auto mouser = syntheticMouserProduct();
  InventoryItem stored;
  stored.vendorMetadata.provider = "mouser";
  stored.vendorMetadata.manufacturerPartNumber = "syn opa/0001";
  // The same number, written with another letter case and punctuation, agrees.
  assert(app_actions::mouserRecordConflict(stored, mouser).empty());
  // Another number is a different part.
  stored.vendorMetadata.manufacturerPartNumber = "SYN-OPA-0002";
  assert(app_actions::mouserRecordConflict(stored, mouser) == "manufacturer part number");
  // Nothing to compare on either side is no conflict.
  InventoryItem blank;
  assert(app_actions::mouserRecordConflict(blank, mouser).empty());
  MouserProductDetails withoutNumber = mouser;
  withoutNumber.vendorMetadata.manufacturerPartNumber.clear();
  assert(app_actions::mouserRecordConflict(stored, withoutNumber).empty());
}

void testMouserPartNumberOf() {
  // From a part that came from Mouser.
  InventoryItem mouserItem;
  mouserItem.vendorMetadata.provider = "Mouser";
  mouserItem.vendorMetadata.providerProductNumber = " 999-SYN-0001 ";
  mouserItem.vendorMetadata.productUrl = "https://example.invalid/mouser/999-SYN-0001";
  assert(mouserPartNumberOf(mouserItem) == "999-SYN-0001");
  assert(mouserProductUrlOf(mouserItem) == "https://example.invalid/mouser/999-SYN-0001");

  // From a Mouser record kept beside a DigiKey part.
  InventoryItem digiKeyItem;
  digiKeyItem.digikeyPartNumber = "SYN-0001-ND";
  digiKeyItem.vendorMetadata.provider = "digikey";
  digiKeyItem.vendorMetadata.providerProductNumber = "SYN-0001-ND";
  digiKeyItem.vendorMetadata.productUrl = "https://example.invalid/digikey/SYN-0001-ND";
  assert(mouserPartNumberOf(digiKeyItem).empty());
  assert(mouserProductUrlOf(digiKeyItem).empty());
  VendorProductMetadata mouserRecord;
  mouserRecord.provider = "mouser";
  mouserRecord.providerProductNumber = "999-SYN-0002";
  mouserRecord.productUrl = "https://example.invalid/mouser/999-SYN-0002";
  digiKeyItem.vendorSources.push_back(mouserRecord);
  assert(mouserPartNumberOf(digiKeyItem) == "999-SYN-0002");
  assert(mouserProductUrlOf(digiKeyItem) == "https://example.invalid/mouser/999-SYN-0002");

  // Empty for a part with no Mouser record.
  InventoryItem tmeItem;
  tmeItem.vendorMetadata.provider = "tme";
  tmeItem.vendorMetadata.providerProductNumber = "SYN-TME-0001";
  assert(mouserPartNumberOf(tmeItem).empty());
  InventoryItem unbound;
  unbound.sku = "SYN-0001";
  assert(mouserPartNumberOf(unbound).empty());
  InventoryItem noNumber;
  noNumber.vendorMetadata.provider = "mouser";
  assert(mouserPartNumberOf(noNumber).empty());

  // Completeness counts a Mouser part number the same way as a DigiKey number or a TME symbol.
  InventoryItem bare;
  bare.partName = "Part";
  bare.manufacturer = "Maker";
  bare.category = "Category";
  bare.datasheetUrl = "https://example.invalid/sheet.pdf";
  bare.productUrl = "https://example.invalid/part";
  bare.vendorMetadata.provider = "mouser";
  assert(bare.hasMissingMetadata());
  bare.vendorMetadata.providerProductNumber = "999-SYN-0001";
  assert(!bare.hasMissingMetadata());

  // mouser: finds a part by Mouser part number, as source or as a record beside another.
  mouserItem.id = "mouser-bound";
  mouserItem.partName = "Amplifier";
  mouserItem.quantity = 1;
  digiKeyItem.id = "digikey-bound";
  digiKeyItem.partName = "Capacitor";
  digiKeyItem.quantity = 1;
  tmeItem.id = "tme-bound";
  tmeItem.partName = "Fuse";
  tmeItem.quantity = 1;
  const vector<InventoryItem> items = {mouserItem, digiKeyItem, tmeItem};
  const vector<InventatoryRack> racks;
  const auto idsFor = [&](const char* query) {
    vector<string> ids;
    for (size_t index : filterItems(items, query, racks, 5)) ids.push_back(items[index].id);
    return ids;
  };
  assert(idsFor("mouser:999-SYN-0001") == vector<string>{"mouser-bound"});
  assert(idsFor("mouser:999-SYN-0002") == vector<string>{"digikey-bound"});
  assert(idsFor("mouser:SYN-TME-0001") == vector<string>{});
}

// A part is refreshed only from its own vendor: a Mouser part never from DigiKey or TME.
void testMouserRefreshUsesOriginOnly() {
  InventoryItem mouserItem;
  mouserItem.sku = "SYN-OPA-0001";
  mouserItem.vendorMetadata.provider = "mouser";
  mouserItem.vendorMetadata.providerProductNumber = "999-SYN-OPA-0001";
  mouserItem.vendorMetadata.manufacturerPartNumber = "SYN-OPA-0001";
  assert(app_actions::mouserRefreshLookup(mouserItem) == "999-SYN-OPA-0001");
  assert(app_actions::digiKeyRefreshLookup(mouserItem).empty());
  assert(app_actions::tmeRefreshIdentifier(mouserItem).value.empty());

  // A Mouser part without its number is searched by manufacturer part number, then by SKU.
  InventoryItem byPartNumber;
  byPartNumber.vendorMetadata.provider = "mouser";
  byPartNumber.vendorMetadata.manufacturerPartNumber = " SYN-OPA-0001 ";
  assert(app_actions::mouserRefreshLookup(byPartNumber) == "SYN-OPA-0001");
  InventoryItem bySku;
  bySku.sku = " SYN-OPA-0001 ";
  bySku.vendorMetadata.provider = "mouser";
  assert(app_actions::mouserRefreshLookup(bySku) == "SYN-OPA-0001");

  // A DigiKey part with a Mouser record beside it is refreshed from DigiKey only.
  InventoryItem digiKeyItem;
  digiKeyItem.digikeyPartNumber = "SYN-0001-ND";
  digiKeyItem.vendorMetadata.provider = "digikey";
  digiKeyItem.vendorMetadata.providerProductNumber = "SYN-0001-ND";
  VendorProductMetadata mouserRecord;
  mouserRecord.provider = "mouser";
  mouserRecord.providerProductNumber = "999-SYN-0001";
  digiKeyItem.vendorSources.push_back(mouserRecord);
  assert(app_actions::mouserRefreshLookup(digiKeyItem).empty());
  assert(app_actions::digiKeyRefreshLookup(digiKeyItem) == "SYN-0001-ND");

  // A TME part, and a part with no recorded origin, are not looked up at Mouser.
  InventoryItem tmeItem;
  tmeItem.vendorMetadata.provider = "tme";
  tmeItem.vendorMetadata.providerProductNumber = "SYN-TME-0001";
  tmeItem.vendorSources.push_back(mouserRecord);
  assert(app_actions::mouserRefreshLookup(tmeItem).empty());
  InventoryItem unbound;
  unbound.sku = "SYN-OPA-0001";
  assert(app_actions::mouserRefreshLookup(unbound).empty());
}

// History names Mouser commits and filters them apart from the other vendors.
void testMouserHistoryFilter() {
  using history_page_detail::HistorySourceFilter;
  InventoryCommit tme;
  tme.id = "tme-id";
  tme.source = "tme";
  tme.message = "TME refresh batch";
  InventoryCommit mouser;
  mouser.id = "mouser-id";
  mouser.source = "mouser";
  mouser.message = "Mouser refresh batch";
  const vector<InventoryCommit> commits = {tme, mouser};
  assert(history_page_detail::historyCommitType(mouser) == "MOUSER");
  assert(history_page_detail::filteredHistoryIndices(commits, {}, HistorySourceFilter::Mouser) ==
          vector<size_t>{1});
  assert(history_page_detail::filteredHistoryIndices(commits, {}, HistorySourceFilter::Tme) == vector<size_t>{0});
}

// A Mouser commit without a message gets the Mouser wording, and the record survives a reload.
void testMouserCommitIsRecorded() {
  const auto path = testTempRoot() / "inventatory-mouser-commit-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  InventoryStore store;
  InventoryItem item;
  item.id = "mouser-commit-item";
  item.partName = "Synthetic part";
  item.quantity = 2;
  item.lastUpdated = 1710000000;
  item.createdAt = 1710000000;
  store.items().push_back(item);
  assert(ensureInventoryCommitHistory(path, store));
  assert(store.save(path));

  InventoryStore refreshed = store;
  assert(app_actions::mergeMouserMetadata(refreshed.items().front(), syntheticMouserProduct()));
  InventoryCommitDraft draft;
  draft.source = "mouser";
  InventoryCommit committed;
  assert(refreshed.saveWithCommit(path, store, draft, {}, nullptr, &committed));
  assert(committed.message.rfind("Applied Mouser enrichment", 0) == 0);
  assert(committed.changedItemCount == 1);

  InventoryStore reloaded;
  assert(reloaded.load(path));
  assert(reloaded.items().size() == 1);
  assert(reloaded.items().front().vendorMetadata.provider == "mouser");
  assert(mouserPartNumberOf(reloaded.items().front()) == "999-SYN-OPA-0001");
  filesystem::remove(path, cleanupError);
}

// A reached request limit is distinct from other Mouser failures; a BOM run stops only then.
void testMouserLimitReachedWording() {
  vector<MouserProductDetails> products;
  string error;
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Message":"Maximum calls per minute exceeded"}]})", products,
                                    &error));
  assert(mouserLimitReached(error));
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Code":"TooManyRequests","Message":"Daily quota used"}]})",
                                    products, &error));
  assert(mouserLimitReached(error));

  assert(!parseMouserSearchResponse(R"({"Errors":[{"Message":"The API key is not valid."}]})", products, &error));
  assert(!mouserLimitReached(error));
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Message":"Synthetic failure"}]})", products, &error));
  assert(!mouserLimitReached(error));
  assert(!parseMouserSearchResponse("<html>Service unavailable</html>", products, &error));
  assert(!mouserLimitReached(error));
  assert(!mouserLimitReached("Unable to reach Mouser"));
  assert(!mouserLimitReached("Mouser has no product with part number 999-SYN-OPA-0001"));
  assert(!mouserLimitReached(""));
}

// A record without a Mouser part number never matches: nothing can be merged or ordered from it.
void testMouserKeepMatchesNeedMouserNumber() {
  const auto orderable = syntheticMouserProduct();
  auto noMouserNumber = orderable;
  noMouserNumber.vendorMetadata.providerProductNumber.clear();
  auto other = orderable;
  other.vendorMetadata.providerProductNumber = "999-SYN-OPA-0002";
  other.vendorMetadata.manufacturerPartNumber = "SYN-OPA-0002";

  // Matches the manufacturer part number in any case; a record without a Mouser number is dropped.
  auto kept = keepMouserMatches({orderable, noMouserNumber, other}, "syn-opa-0001");
  assert(kept.size() == 1);
  assert(kept.front().vendorMetadata.providerProductNumber == "999-SYN-OPA-0001");
  // The part number may also be the Mouser part number.
  kept = keepMouserMatches({noMouserNumber, orderable, other}, "999-SYN-OPA-0002");
  assert(kept.size() == 1);
  assert(kept.front().vendorMetadata.manufacturerPartNumber == "SYN-OPA-0002");
  // Two records that match and have a Mouser number are both kept, in their order.
  auto twin = orderable;
  twin.vendorMetadata.providerProductNumber = "998-SYN-OPA-0001";
  kept = keepMouserMatches({orderable, noMouserNumber, twin}, "SYN-OPA-0001");
  assert(kept.size() == 2);
  assert(kept.front().vendorMetadata.providerProductNumber == "999-SYN-OPA-0001");
  assert(kept.back().vendorMetadata.providerProductNumber == "998-SYN-OPA-0001");
  // Nothing is kept if the only match has no Mouser number, or the list or part number is empty.
  assert(keepMouserMatches({noMouserNumber, other}, "SYN-OPA-0001").empty());
  assert(keepMouserMatches({}, "SYN-OPA-0001").empty());
  assert(keepMouserMatches({orderable}, "").empty());
  assert(keepMouserMatches({orderable}, "SYN-OPA-000").empty());

  // Parsed records: an absent or placeholder Mouser number leaves the record out.
  vector<MouserProductDetails> parsed;
  string error;
  assert(parseMouserSearchResponse(
      R"({"Errors":[],"SearchResults":{"Parts":[{"MouserPartNumber":"N/A","ManufacturerPartNumber":"SYN-OPA-0003"},)"
      R"({"ManufacturerPartNumber":"SYN-OPA-0003","Manufacturer":"Synthetic Parts Co"}]}})",
      parsed, &error));
  assert(parsed.size() == 2);
  assert(keepMouserMatches(parsed, "SYN-OPA-0003").empty());
}

// A rejected key is distinct from other Mouser failures; a refresh stops asking only then.
void testMouserKeyRejectedWording() {
  vector<MouserProductDetails> products;
  string error;
  // An Errors entry about the key reads as a rejected key, and not as the limit.
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Message":"The API key is not valid."}]})", products, &error));
  assert(mouserKeyRejected(error));
  assert(!mouserLimitReached(error));
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Code":"Invalid","Message":"Invalid unique identifier."}]})",
                                    products, &error));
  assert(mouserKeyRejected(error));
  // HTTP 401 and 403 read as a rejected key, with their status.
  for (const uint32_t status : {401U, 403U}) {
    error.clear();
    assert(!mouserKeyAccepted(status, "", &error));
    assert(mouserKeyRejected(error));
    assert(error == "Mouser rejected the API key (HTTP " + to_string(status) + ")");
  }
  assert(mouserKeyRejected("Mouser rejected the API key"));
  assert(mouserKeyRejected("Mouser rejected the API key (HTTP 403)"));

  // The limit, other Errors entries, an unreadable body and failed requests are not a rejected key.
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Message":"Maximum calls per minute exceeded"}]})", products,
                                    &error));
  assert(!mouserKeyRejected(error));
  assert(!parseMouserSearchResponse(R"({"Errors":[{"Message":"Synthetic failure"}]})", products, &error));
  assert(!mouserKeyRejected(error));
  assert(!parseMouserSearchResponse("<html>Service unavailable</html>", products, &error));
  assert(!mouserKeyRejected(error));
  assert(!mouserKeyRejected("Mouser request failed (HTTP 500)"));
  assert(!mouserKeyRejected("Mouser request limit reached; try again later"));
  assert(!mouserKeyRejected("Unable to reach Mouser"));
  assert(!mouserKeyRejected("Mouser has no product with part number 999-SYN-OPA-0001"));
  assert(!mouserKeyRejected(""));
  // The wording must open the text: a message that only mentions it is not a rejected key.
  assert(!mouserKeyRejected("Request failed after Mouser rejected the API key"));
  assert(!mouserKeyRejected("mouser rejected the api key"));
}

// The key test passes only on a checked answer: a 2xx JSON object without Errors, or HTTP 429.
void testMouserKeyAcceptedChecksTheAnswer() {
  string error;
  // A search answer without Errors passes, with results, without results or as a bare object.
  assert(mouserKeyAccepted(200, R"({"Errors":[],"SearchResults":{"NumberOfResult":0,"Parts":[]}})", &error));
  assert(mouserKeyAccepted(200, R"({"Errors":[],"SearchResults":{"Parts":[{"MouserPartNumber":"999-SYN-0001"}]}})",
                           &error));
  assert(mouserKeyAccepted(200, "{}", &error));
  assert(mouserKeyAccepted(200, R"({"Errors":null,"SearchResults":null})", &error));
  assert(error.empty());
  // A reached limit shows the key was accepted, whatever the body holds.
  assert(mouserKeyAccepted(429, "", &error));
  assert(mouserKeyAccepted(429, "<html>Too many requests</html>", &error));
  assert(mouserKeyAccepted(429, R"({"Errors":[{"Message":"Maximum calls per minute exceeded"}]})", &error));
  assert(error.empty());

  // A server error is not a pass, with or without a JSON body, and its message is the status.
  for (const uint32_t status : {500U, 502U, 503U}) {
    for (const char* body : {"", "<html>Service unavailable</html>", R"({"Errors":[],"SearchResults":{"Parts":[]}})"}) {
      error.clear();
      assert(!mouserKeyAccepted(status, body, &error));
      assert(error == "Mouser request failed (HTTP " + to_string(status) + ")");
    }
  }
  // A client error other than 401, 403 and 429 is not a pass either.
  for (const uint32_t status : {400U, 404U, 408U}) {
    error.clear();
    assert(!mouserKeyAccepted(status, "{}", &error));
    assert(error == "Mouser request failed (HTTP " + to_string(status) + ")");
  }
  // A redirect or informational status is no answer, even with a clean JSON body.
  for (const uint32_t status : {100U, 301U, 302U, 307U}) {
    error.clear();
    assert(!mouserKeyAccepted(status, "{}", &error));
    assert(error == "Mouser request failed (HTTP " + to_string(status) + ")");
  }

  // A 2xx answer that is not a JSON object is not a pass.
  for (const char* body : {"<html>Service unavailable</html>", "[1,2]", R"("text")", "", "{\"Errors\":"}) {
    error.clear();
    assert(!mouserKeyAccepted(200, body, &error));
    assert(error == "Unable to parse the Mouser response");
  }
  assert(!mouserKeyAccepted(204, "", &error));
  // A 2xx answer with an Errors entry is not a pass; a key entry reads as a rejected key.
  assert(!mouserKeyAccepted(200, R"({"Errors":[{"Message":"Synthetic failure"}],"SearchResults":{"Parts":[]}})",
                            &error));
  assert(error == "Mouser: Synthetic failure");
  assert(!mouserKeyAccepted(200, R"({"Errors":[{"Message":"The API key is not valid."}]})", &error));
  assert(mouserKeyRejected(error));
  assert(!mouserKeyAccepted(200, R"({"Errors":[{}]})", &error));
  assert(error == "Mouser returned an error");

  // A rejected key fails with the rejected-key wording, with or without a body.
  assert(!mouserKeyAccepted(401, "", &error));
  assert(error == "Mouser rejected the API key (HTTP 401)");
  assert(!mouserKeyAccepted(403, R"({"Errors":[{"Message":"The API key is not valid."}]})", &error));
  assert(error == "Mouser rejected the API key (HTTP 403)");
  // A limit can come with a failing status; its Errors entry names the limit, not the key.
  assert(!mouserKeyAccepted(403, R"({"Errors":[{"Message":"Maximum calls per minute exceeded"}]})", &error));
  assert(mouserLimitReached(error));
  assert(!mouserKeyRejected(error));
  assert(!mouserKeyAccepted(401, R"({"Errors":[{"Message":"Maximum calls per day exceeded"}]})", &error));
  assert(mouserLimitReached(error));
  assert(!mouserKeyRejected(error));
  assert(!mouserKeyAccepted(403, R"({"Errors":[{"Message":"The API key is not valid."}]})", &error));
  assert(mouserKeyRejected(error));
  assert(!mouserLimitReached(error));
  // Errors about the key on a failing status read as a rejected key.
  assert(!mouserKeyAccepted(400, R"({"Errors":[{"Message":"The API key is not valid."}]})", &error));
  assert(mouserKeyRejected(error));

  // No message names another vendor or carries the key, once redacted as testConnection does.
  const string key = kSyntheticMouserKey;
  assert(!mouserKeyAccepted(200, R"({"Errors":[{"Message":"Request refused for )" + key + R"("}]})", &error));
  const auto shown = redactMouserKey(error, key);
  assert(shown == "Mouser: Request refused for [key]");
  assert(shown.find("DigiKey") == string::npos);
  // A caller that wants no message can pass none.
  assert(!mouserKeyAccepted(500, "", nullptr));
  assert(mouserKeyAccepted(200, "{}", nullptr));
}

}  // namespace

void inventatory_test::registerMouserTests(TestList& tests) {
  tests.add("mouser", "MouserResponseParsing", testMouserResponseParsing);
  tests.add("mouser", "MouserLiveResponseShape", testMouserLiveResponseShape);
  tests.add("mouser", "MouserDescriptionParameters", testMouserDescriptionParameters);
  tests.add("mouser", "MouserPickerOnLiveAnswers", testMouserPickerOnLiveAnswers);
  tests.add("mouser", "MouserSearchWords", testMouserSearchWords);
  tests.add("mouser", "MouserCandidateMapping", testMouserCandidateMapping);
  tests.add("mouser", "MouserFerriteParametersFromDescription", testMouserFerriteParametersFromDescription);
  tests.add("mouser", "MouserOfferParsing", testMouserOfferParsing);
  tests.add("mouser", "MouserEmptyPartsIsSuccess", testMouserEmptyPartsIsSuccess);
  tests.add("mouser", "MouserErrorsListFails", testMouserErrorsListFails);
  tests.add("mouser", "MouserNonObjectBodyFails", testMouserNonObjectBodyFails);
  tests.add("mouser", "MouserStockForms", testMouserStockForms);
  tests.add("mouser", "MouserOrderableStatus", testMouserOrderableStatus);
  tests.add("mouser", "MouserPartNumberMatching", testMouserPartNumberMatching);
  tests.add("mouser", "MouserCandidateChoice", testMouserCandidateChoice);
  tests.add("mouser", "MouserKeyRedaction", testMouserKeyRedaction);
  tests.add("mouser", "MouserConfigValidity", testMouserConfigValidity);
  tests.add("mouser", "MouserLookupGuardsMakeNoRequest", testMouserLookupGuardsMakeNoRequest);
  tests.add("mouser", "MouserMergeKeepsSelectedIdentity", testMouserMergeKeepsSelectedIdentity);
  tests.add("mouser", "MouserRecordConflictGuard", testMouserRecordConflictGuard);
  tests.add("mouser", "MouserPartNumberOf", testMouserPartNumberOf);
  tests.add("mouser", "MouserRefreshUsesOriginOnly", testMouserRefreshUsesOriginOnly);
  tests.add("mouser", "MouserHistoryFilter", testMouserHistoryFilter);
  tests.add("mouser", "MouserCommitIsRecorded", testMouserCommitIsRecorded);
  tests.add("mouser", "MouserLimitReachedWording", testMouserLimitReachedWording);
  tests.add("mouser", "MouserKeepMatchesNeedMouserNumber", testMouserKeepMatchesNeedMouserNumber);
  tests.add("mouser", "MouserKeyRejectedWording", testMouserKeyRejectedWording);
  tests.add("mouser", "MouserPartNames", testMouserPartNames);
  tests.add("mouser", "MouserKeyAcceptedChecksTheAnswer", testMouserKeyAcceptedChecksTheAnswer);
}
