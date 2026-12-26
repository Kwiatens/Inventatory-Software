// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// DigiKey answers and order files.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include "app/common/AppActionSupport.h"
#include "core/bom/BomMatch.h"
#include "core/inventory/Inventory.h"
#include "core/vendor/VendorOffer.h"
#include "core/vendor/VendorPurchase.h"
#include "import/csv/CsvFormat.h"
#include "import/csv/CsvReader.h"
#include "import/digikey/DigiKeyCsvImport.h"
#include "import/kicad/KicadBom.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/digikey/DigiKeyApiPrivate.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// Shaped like a live v4 product details answer from the DE site in EUR: one offer per packaging.
// Product numbers are synthetic.
void testDigiKeyOfferParsing() {
  using namespace digikey_detail;
  const auto document = [](const string& locale, const string& extra) {
    return locale +
           R"j("Product":{"Description":{"ProductDescription":"CAP CER 0.1UF 16V X7R 0402"},)j"
           R"j("Manufacturer":{"Id":1,"Name":"Synthetic Parts Co"},"ManufacturerProductNumber":"SYN-CAP-0100",)j"
           R"j("ProductUrl":"https://www.digikey.de/en/products/detail/synthetic/SYN-CAP-0100/1",)j"
           R"j("ProductStatus":{"Id":0,"Status":"Active"},"Discontinued":false,"EndOfLife":false,"ProductVariations":[)j"
           R"j({"DigiKeyProductNumber":"SYN-0100-2-ND","PackageType":{"Id":1,"Name":"Tape & Reel (TR)"},)j"
           R"j("StandardPricing":[{"BreakQuantity":10000,"UnitPrice":0.0046,"TotalPrice":46.0}],)j"
           R"j("MarketPlace":false,"QuantityAvailableforPackageType":0,"MinimumOrderQuantity":10000,"StandardPackage":10000,"DigiReelFee":0.0},)j"
           R"j({"DigiKeyProductNumber":"SYN-0100-1-ND","PackageType":{"Id":2,"Name":"Cut Tape (CT)"},)j"
           R"j("StandardPricing":[{"BreakQuantity":10,"UnitPrice":0.022},{"BreakQuantity":1,"UnitPrice":0.09}],)j"
           R"j("MarketPlace":false,"QuantityAvailableforPackageType":1200,"MinimumOrderQuantity":1,"StandardPackage":1,"DigiReelFee":0.0},)j"
           R"j({"DigiKeyProductNumber":"SYN-0100-6-ND","PackageType":{"Id":243,"Name":"Digi-Reel®"},)j"
           R"j("StandardPricing":[{"BreakQuantity":1,"UnitPrice":0.09}],)j"
           R"j("MarketPlace":false,"QuantityAvailableforPackageType":1200,"MinimumOrderQuantity":1,"StandardPackage":1,"DigiReelFee":5.5},)j"
           R"j({"DigiKeyProductNumber":"SYN-0100-MKT","PackageType":{"Name":"Bulk"},)j"
           R"j("StandardPricing":[{"BreakQuantity":1,"UnitPrice":0.05}],"MarketPlace":true},)j"
           R"j({"DigiKeyProductNumber":"SYN-0100-BAD","PackageType":{"Name":"Bulk"},)j"
           R"j("StandardPricing":[{"BreakQuantity":1,"UnitPrice":"call"}],"MarketPlace":false})j" +
           extra + "]}}";
  };
  string error;
  auto root = parseJson(document(R"j({"SearchLocaleUsed":{"Site":"DE","Language":"en","Currency":"EUR"},)j", ""), &error);
  assert(root.has_value());
  const auto details = parseProductDetails("SYN-0100-1-ND", *root);
  // Marketplace and unreadable variations are left out.
  assert(details.offers.size() == 3);
  const auto& reel = details.offers[0];
  assert(reel.provider == "digikey");
  assert(reel.sku == "SYN-0100-2-ND");
  assert(reel.currency == "EUR");
  assert(reel.packaging == "Tape & Reel (TR)");
  assert(reel.minimumOrder == 10000);
  assert(reel.multiple == 10000);
  assert(reel.stock == 0ULL);
  assert(reel.breaks.size() == 1);
  assert(reel.breaks[0].unitMicros == 4600);
  assert(!reel.reelingFeeMicros.has_value());
  const auto& cut = details.offers[1];
  assert(cut.sku == "SYN-0100-1-ND");
  assert(cut.multiple == 1);
  assert(cut.stock == 1200ULL);
  assert(cut.breaks.size() == 2);
  assert(cut.breaks[0].quantity == 1);
  assert(cut.breaks[0].unitMicros == 90000);
  assert(cut.manufacturer == "Synthetic Parts Co");
  assert(cut.manufacturerPartNumber == "SYN-CAP-0100");
  assert(cut.productUrl == details.productUrl);
  assert(cut.lifecycle == "Active");
  assert(cut.orderable);
  const auto& digiReel = details.offers[2];
  assert(digiReel.reelingFeeMicros == 5500000);
  assert(offerCost(digiReel, 90).totalMicros == 90 * 90000 + 5500000);

  // Without the locale DigiKey used, the currency is unknown: no offers.
  root = parseJson(document("{", ""), &error);
  assert(root.has_value());
  assert(parseProductDetails("SYN-0100-1-ND", *root).offers.empty());

  // The currency is the one DigiKey used, not the one asked for: the US site answers in USD.
  root = parseJson(document(R"j({"SearchLocaleUsed":{"Site":"US","Language":"en","Currency":"USD"},)j", ""), &error);
  assert(root.has_value());
  assert(parseProductDetails("SYN-0100-1-ND", *root).offers.front().currency == "USD");

  // An obsolete part still in stock is sold: its cut tape stays orderable, marked obsolete. Only a discontinued
  // part is refused, whatever its end-of-life flag says.
  const auto obsoleteText = [](const string& status, const string& discontinued) {
    return string(R"j({"SearchLocaleUsed":{"Currency":"EUR"},"Product":{"ManufacturerProductNumber":"SYN-OBS-0001",)j"
                  R"j("ProductStatus":{"Id":0,"Status":")j") + status + R"j("},"Discontinued":)j" + discontinued +
           R"j(,"EndOfLife":true,"ProductVariations":[{"DigiKeyProductNumber":"SYN-OBS-1-ND",)j"
           R"j("PackageType":{"Id":2,"Name":"Cut Tape (CT)"},"StandardPricing":[{"BreakQuantity":1,"UnitPrice":0.83}],)j"
           R"j("MarketPlace":false,"QuantityAvailableforPackageType":29860,"MinimumOrderQuantity":1,"StandardPackage":1}]}})j";
  };
  root = parseJson(obsoleteText("Obsolete", "false"), &error);
  assert(root.has_value());
  const auto obsolete = parseProductDetails("SYN-OBS-1-ND", *root);
  assert(obsolete.offers.size() == 1);
  assert(obsolete.offers[0].orderable);
  assert(obsolete.offers[0].lifecycle == "Obsolete");
  assert(orderableOffer(obsolete.offers[0], 1).has_value());
  root = parseJson(obsoleteText("Discontinued at Digi-Key", "false"), &error);
  assert(root.has_value());
  assert(!parseProductDetails("SYN-OBS-1-ND", *root).offers.front().orderable);
  root = parseJson(obsoleteText("Obsolete", "true"), &error);
  assert(root.has_value());
  assert(!parseProductDetails("SYN-OBS-1-ND", *root).offers.front().orderable);
}

// An oversized string must not fail the whole DigiKey document. It is validated but never stored,
// so readers see it as absent.
void testDigiKeyOversizedJsonStrings() {
  using namespace digikey_detail;
  const string oversized(5000, 'm');

  {
    // An unused marketing string does not stop the normal fields from being read.
    string error;
    const string payload = R"({"ManufacturerProductNumber":"ABC-100","Marketing":")" + oversized +
                           R"(","Description":{"ProductDescription":"Resistor 10k"},"Count":3})";
    assert(validateDigiKeyJsonPayload(payload, &error));
    assert(error.empty());
    const auto root = parseJson(payload, &error);
    assert(root.has_value());
    assert(readStringPath(*root, {"ManufacturerProductNumber"}).value_or("") == "ABC-100");
    assert(readStringPath(*root, {"Description", "ProductDescription"}).value_or("") == "Resistor 10k");
    assert(readPath(*root, {"Count"}).value_or("") == "3");
    assert(!readStringPath(*root, {"Marketing"}).has_value());
    assert(!readPath(*root, {"Marketing"}).has_value());
  }

  {
    // An oversized description reads as no value, never as a cut-off prefix.
    string error;
    const auto root = parseJson(R"({"Product":{"Description":{"ProductDescription":")" + oversized + R"("}}})", &error);
    assert(root.has_value());
    assert(!readPath(*root, {"Product", "Description", "ProductDescription"}).has_value());
    assert(!readStringPath(*root, {"Product", "Description", "ProductDescription"}).has_value());
    const auto* product = findMember(*root, "Product");
    assert(product != nullptr);
    assert(!readFirstMember(*product, {"ProductDescription"}).has_value());
    const auto details = parseProductDetails("ABC-100-ND", *root);
    assert(details.productDescription.empty());
  }

  {
    // Oversized entries inside an array are absent values; their neighbours are unaffected.
    string error;
    const auto root = parseJson(R"({"items":[")" + oversized + R"(","kept"]})", &error);
    assert(root.has_value());
    const auto* items = findMember(*root, "items");
    assert(items != nullptr);
    const auto* array = asArray(*items);
    assert(array != nullptr);
    assert(array->size() == 2);
    assert(valueText((*array)[0]).empty());
    assert(valueText((*array)[1]) == "kept");
  }

  {
    // Escapes inside an oversized string are still decoded and validated; valid ones pass.
    string error;
    assert(validateDigiKeyJsonPayload(R"({"d":")" + oversized + R"(\né😀"})", &error));
    assert(error.empty());

    // Malformed content inside an oversized string is refused exactly as it is in a short one.
    const vector<string> malformed = {
        R"({"d":")" + oversized + R"(\q"})",       // invalid escape
        R"({"d":")" + oversized + R"(\u12g4"})",   // bad hex digit
        R"({"d":")" + oversized + R"(\uD800"})",   // lone high surrogate
        R"({"d":")" + oversized + R"(\uDC00"})",   // lone low surrogate
        R"({"d":")" + oversized + R"(\u0000"})",   // NUL escape
        R"({"d":")" + oversized + "\x01" + R"("})",  // raw control character
        R"({"d":")" + oversized,                   // unterminated
    };
    for (const auto& payload : malformed) {
      error.clear();
      assert(!validateDigiKeyJsonPayload(payload, &error));
      assert(!error.empty());
    }
  }

  {
    // Duplicate keys are still refused when the earlier value is oversized.
    string error;
    assert(!validateDigiKeyJsonPayload(R"({"a":")" + oversized + R"(","a":"x"})", &error));
    assert(error.find("duplicate") != string::npos);

    // Numbers keep their own limit, and an oversized string next to them does not change it.
    error.clear();
    assert(!validateDigiKeyJsonPayload("{\"number\":" + string(4097, '1') + ",\"text\":\"" + oversized + "\"}", &error));
    assert(error.find("number") != string::npos);
  }

  {
    // Object keys keep the field limit: only values are allowed to exceed it.
    string error;
    assert(!validateDigiKeyJsonPayload("{\"" + oversized + "\":1}", &error));
    assert(error.find("4 KiB field limit") != string::npos);
  }

  {
    // Many oversized values fit the payload limit, which still applies to the whole body.
    string error;
    string many = "[";
    for (int index = 0; index < 200; ++index) {
      if (index > 0) many += ",";
      many += "\"" + oversized + "\"";
    }
    many += "]";
    assert(validateDigiKeyJsonPayload(many, &error));
    assert(error.empty());

    string tooLarge = "{\"d\":\"";
    tooLarge.append(4U * 1024U * 1024U, 'q');
    tooLarge += "\"}";
    assert(!validateDigiKeyJsonPayload(tooLarge, &error));
    assert(error.find("4 MiB") != string::npos);
  }
}

// Parsing must skip odd display-only values, find the real package among look-alikes, and size
// the token lifetime from the server's answer.
void testDigiKeyParsingRobustness() {
  using namespace digikey_detail;
  const auto parse = [](const string& json) {
    string error;
    const auto root = parseJson(json, &error);
    assert(root.has_value());
    return *root;
  };

  {
    // "Package" (the packaging) comes before "Package / Case" in the parameter list.
    const auto product = parse(R"json({"Product":{"Description":{"ProductDescription":"CAP CER 100NF 50V X7R 0603"},
      "Parameters":[
        {"ParameterText":"Package","ValueText":"Tape & Reel (TR)"},
        {"ParameterText":"Package / Case","ValueText":"0603 (1608 Metric)"},
        {"ParameterText":"Capacitance","ValueText":"0.1 uF"}]}})json");
    const auto details = parseProductDetails("311-1000-ND", product);
    assert(details.packageName == "0603 (1608 Metric)");

    // A label that normalises to nothing must not match every needle.
    const auto dashed = parse(R"json({"Product":{"Parameters":[
        {"ParameterText":"-","ValueText":"misleading"},
        {"ParameterText":"Supplier Device Package","ValueText":"SOT-23-3"}]}})json");
    const auto package = readParameterValue(*findMember(dashed, "Product"), {"Package / Case", "Supplier Device Package"});
    assert(package.has_value());
    assert(*package == "SOT-23-3");

    // An exact label beats a loose one that appears first.
    const auto ordering = parse(R"json({"Product":{"Parameters":[
        {"ParameterText":"Package / Case Notes","ValueText":"loose"},
        {"ParameterText":"Package / Case","ValueText":"exact"}]}})json");
    const auto exact = readParameterValue(*findMember(ordering, "Product"), {"Package / Case"});
    assert(exact.has_value());
    assert(*exact == "exact");

    // The predicate skips a rejected value and keeps looking.
    const auto skipped = readParameterValue(
        *findMember(product, "Product"), {"Package"}, [](const string& value) { return value.find("Reel") == string::npos; });
    assert(skipped.has_value());
    assert(*skipped == "0603 (1608 Metric)");
  }

  {
    DigiKeyProductDetails details;
    details.productDescription = "CAP CER 100NF";
    details.quantityAvailable = "1,200";
    details.manufacturerLeadWeeks = "12 Weeks";
    details.unitPrice = "0.0123";
    assert(clearInvalidOptionalFields(details));
    assert(details.quantityAvailable.empty());
    assert(details.manufacturerLeadWeeks.empty());
    assert(details.unitPrice == "0.0123");
    assert(details.productDescription == "CAP CER 100NF");
    details.quantityAvailable = "5000";
    details.manufacturerLeadWeeks = "8";
    assert(!clearInvalidOptionalFields(details));
    assert(details.quantityAvailable == "5000");
    assert(details.manufacturerLeadWeeks == "8");
    details.unitPrice = "1e999999";
    assert(clearInvalidOptionalFields(details));
    assert(details.unitPrice.empty());
  }

  {
    // expires_in minus a margin, bounded, with a default when it is missing or unusable.
    assert(tokenLifetimeSeconds("599") == 539);
    assert(tokenLifetimeSeconds("3600") == 3540);
    assert(tokenLifetimeSeconds("86400") == 3600);
    assert(tokenLifetimeSeconds("90") == 30);
    assert(tokenLifetimeSeconds("10") == 30);
    assert(tokenLifetimeSeconds("0") == 30);
    for (const char* unusable : {"", "abc", "-5", "1.5", "99999999999999999999", "86401"}) {
      assert(tokenLifetimeSeconds(unusable) == 540);
    }
  }
}

void testPackageGHardening() {
  {
    DigiKeyConfig baseline;
    baseline.clientId = "client-id";
    baseline.clientSecret = "client-secret";
    baseline.accountId = "account-id";
    baseline.site = "US";
    baseline.language = "en";
    baseline.currency = "USD";
    assert(baseline.valid());

    const vector<string DigiKeyConfig::*> headerFields = {
        &DigiKeyConfig::clientId, &DigiKeyConfig::accountId, &DigiKeyConfig::site,
        &DigiKeyConfig::language, &DigiKeyConfig::currency,
    };
    const vector<string> invalidValues = {"value\r\nnext", string("value") + '\t' + "next",
                                          string("value") + '\x01' + "next", string("value") + '\x7f' + "next"};
    for (const auto field : headerFields) {
      for (const auto& value : invalidValues) {
        auto invalid = baseline;
        invalid.*field = value;
        assert(!invalid.valid());
      }
    }
    auto oversized = baseline;
    oversized.clientId.assign(4097, 'x');
    assert(!oversized.valid());
    oversized = baseline;
    oversized.clientSecret.assign(4097, 'x');
    assert(!oversized.valid());
  }

  {
    string error;
    assert(validateDigiKeyJsonPayload(R"({"ok":true,"value":-0.25e+2,"text":"\\u20ac"})", &error));
    assert(error.empty());

    const vector<string> malformed = {
        R"({"bad":"\q"})",
        R"({"bad":"\u12g4"})",
        R"({"bad":"\uD800"})",
        R"({"bad":"\uDC00"})",
        R"({"a":1,"a":2})",
        R"({"number":01})",
        R"({"number":1.})",
        R"({"number":1e})",
        R"({"number":-})",
    };
    for (const auto& payload : malformed) {
      error.clear();
      assert(!validateDigiKeyJsonPayload(payload, &error));
      assert(!error.empty());
    }

    // A NUL escape is refused; other escaped control characters are not kept as such.
    error.clear();
    assert(!digikey_detail::parseJson(R"({"d":"a\u0000b"})", &error).has_value());
    assert(error.find("NUL") != string::npos);
    {
      string controlError;
      const auto controls = digikey_detail::parseJson(R"({"d":"a\u001bb\n\u009bc\t"})", &controlError);
      assert(controls.has_value());
      assert(digikey_detail::readStringPath(*controls, {"d"}).value_or("") == "a b  c");
    }

    string deeplyNested = "0";
    for (size_t index = 0; index < 66; ++index) deeplyNested = "{\"nested\":" + deeplyNested + "}";
    assert(!validateDigiKeyJsonPayload(deeplyNested, &error));
    assert(error.find("nesting") != string::npos);

    const string oversizedNumber = "{\"number\":" + string(4097, '1') + "}";
    assert(!validateDigiKeyJsonPayload(oversizedNumber, &error));
    assert(error.find("number") != string::npos);

    const string oversizedPayload(4U * 1024U * 1024U + 1U, ' ');
    assert(!validateDigiKeyJsonPayload(oversizedPayload, &error));
    assert(error.find("4 MiB") != string::npos);
  }

  {
    // The keyword fallback only accepts the part that was asked for, never a merely similar one.
    string parseError;
    const auto root = digikey_detail::parseJson(
        R"({"ExactMatches":[],"Products":[{"ManufacturerProductNumber":"ABC-100",)"
        R"("Description":{"ProductDescription":"Resistor nd 10k"},)"
        R"("ProductVariations":[{"DigiKeyProductNumber":"ABC-100-ND"},{"DigiKeyProductNumber":"ABC-100-1-ND"}]}]})",
        &parseError);
    assert(root.has_value());
    const auto byVariation = digikey_detail::resolveSearchResult(*root, "abc-100-1-nd");
    assert(byVariation.has_value());
    assert(byVariation->productNumber == "ABC-100-1-ND");
    const auto byMpn = digikey_detail::resolveSearchResult(*root, "ABC100");
    assert(byMpn.has_value());
    assert(byMpn->productNumber == "ABC-100-ND");
    assert(!digikey_detail::resolveSearchResult(*root, "XYZ-999-ND").has_value());
    assert(!digikey_detail::resolveSearchResult(*root, "nd").has_value());
    assert(!digikey_detail::resolveSearchResult(*root, "resistor").has_value());
  }

#ifdef _WIN32
  {
    string error;
    const string oversizedField = "\"" + string(1024U * 1024U + 1U, 'x') + "\"\n";
    assert(parseCsv(oversizedField, ',', error).empty());
    assert(error.find("1 MiB") != string::npos);

    string oversizedRow = "field";
    for (size_t index = 0; index < 512; ++index) oversizedRow += ",x";
    oversizedRow.push_back('\n');
    assert(parseCsv(oversizedRow, ',', error).empty());
    assert(error.find("too many fields") != string::npos);

    string oversizedRows = "field\n";
    oversizedRows.reserve(210000);
    for (size_t index = 0; index < 100000; ++index) oversizedRows += "x\n";
    assert(parseCsv(oversizedRows, ',', error).empty());
    assert(error.find("too many rows") != string::npos);

    const string oversizedText(25U * 1024U * 1024U + 1U, 'x');
    assert(parseCsv(oversizedText, ',', error).empty());
    assert(error.find("25 MiB") != string::npos);

    const string duplicateQuantityCsv =
        "Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity\n"
        "123-ABC-ND,ABC-123,Acme,Overflow receipt,2147483647\n"
        "123-ABC-ND,ABC-123,Acme,Overflow receipt,1\n";
    const auto duplicateQuantity = parseDigiKeyCsvText(duplicateQuantityCsv, {});
    assert(duplicateQuantity.ok);
    assert(duplicateQuantity.candidates.size() == 1);
    assert(duplicateQuantity.candidates.front().item.quantity == numeric_limits<int>::max());
    assert(duplicateQuantity.candidates.front().warnings.size() == 1);

    const auto oversizedDigiKey = parseDigiKeyCsvText(oversizedText, {});
    assert(!oversizedDigiKey.ok);
    assert(oversizedDigiKey.error.find("25 MiB") != string::npos);

    const auto oversizedCsvPath = testTempRoot() / "inventatory-package-g-oversized.csv";
    error_code fileError;
    filesystem::remove(oversizedCsvPath, fileError);
    {
      ofstream output(oversizedCsvPath, ios::binary | ios::trunc);
      output << 'x';
    }
    filesystem::resize_file(oversizedCsvPath, 25U * 1024U * 1024U + 1U, fileError);
    assert(!fileError);
    string fileText;
    string fileMessage;
    assert(!readCsvFile(oversizedCsvPath, fileText, fileMessage));
    assert(fileText.empty());
    assert(fileMessage == "CSV import exceeds the 25 MiB safety limit");
    assert(!readCsvFile(testTempRoot() / "no-such-file.csv", fileText, fileMessage));
    assert(fileMessage == "Unable to open no-such-file.csv");
    filesystem::remove(oversizedCsvPath, fileError);
    assert(!fileError);
  }

  {
    const string tooManyDesignators = [&] {
      string value = "Designator,Designation\n\"";
      for (size_t index = 0; index < 10001; ++index) {
        if (index != 0) value.push_back(',');
        value += "R" + to_string(index + 1);
      }
      value += "\",10k\n";
      return value;
    }();
    const auto designatorResult = parseKicadBomText(tooManyDesignators, "bounded");
    assert(!designatorResult.ok);
    assert(any_of(designatorResult.warnings.begin(), designatorResult.warnings.end(),
                  [](const string& warning) { return warning.find("too many designators") != string::npos; }));

    const auto oversizedQuantity = parseKicadBomText(
        "Designator,Designation,Quantity\nR1,10k,2147483648\n", "overflow");
    assert(!oversizedQuantity.ok);
    assert(!oversizedQuantity.warnings.empty());

    const string oversizedText(25U * 1024U * 1024U + 1U, 'x');
    const auto oversizedTextResult = parseKicadBomText(oversizedText, "oversized");
    assert(!oversizedTextResult.ok);
    assert(oversizedTextResult.error.find("25 MiB") != string::npos);
    const auto oversizedNumber = packageFromFootprint("JST_PH_999999999999999999999x999999999999999999999");
    assert(oversizedNumber == "JST PH");
    assert(packageFromFootprint("JST_PH_B8B-PH-K_1x08_P2.00mm") == "JST PH 8");

    InventoryItem resistor;
    resistor.id = "bom-overflow-resistor";
    resistor.partName = "10k resistor 0603";
    resistor.category = "Resistors";
    resistor.quantity = numeric_limits<int>::max();
    resistor.parameters = {{"Resistance", "10k"}, {"Package", "0603"}};
    const vector<InventoryItem> items = {resistor};
    BomLine line;
    line.designators = {"R1"};
    line.footprint = "R_0603_1608Metric";
    line.designation = "10k";
    line.quantityPerBoard = numeric_limits<int>::max();
    KicadBomFile bom;
    bom.ok = true;
    bom.lines = {line, line};
    const auto analysis = analyzeBom(bom, items, 2, {});
    assert(analysis.matches.size() == 2);
    assert(analysis.matches[0].needed == numeric_limits<int>::max());
    assert(analysis.matches[1].needed == numeric_limits<int>::max());
    assert(analysis.totalPieces == numeric_limits<int>::max());
  }

  {
    assert(rackNumberFromCode("R") == 0);
    assert(rackNumberFromCode("X12") == 0);
    assert(rackNumberFromCode("R12x") == 0);
    assert(rackNumberFromCode("R2147483648") == 0);
    assert(rackNumberFromCode("R2147483647") == numeric_limits<int>::max());
    assert(rackNumberFromCode("r0012") == 12);

    InventoryStore normalized;
    InventatoryRack rack;
    rack.id = "rack-dimension-normalization";
    rack.code = "R9";
    rack.componentType = "Resistors";
    rack.rows = numeric_limits<int>::max();
    rack.columns = numeric_limits<int>::max();
    normalized.racks().push_back(rack);

    InventoryItem occupied;
    occupied.id = "normalized-occupied";
    occupied.rackId = rack.id;
    occupied.rackSlot = " a1 ";
    normalized.items().push_back(occupied);
    InventoryItem invalidSlot = occupied;
    invalidSlot.id = "normalized-invalid";
    invalidSlot.rackSlot = "F1";
    normalized.items().push_back(invalidSlot);
    InventoryItem invalidColumn = occupied;
    invalidColumn.id = "normalized-invalid-column";
    invalidColumn.rackSlot = "A6";
    normalized.items().push_back(invalidColumn);
    assert(rackOccupiedSlotCount(normalized, normalized.racks().front()) == 1);
    assert(itemAtRackSlot(normalized, rack.id, " A1 ") == &normalized.items().front());

    InventoryItem automatic;
    automatic.id = "normalized-automatic";
    automatic.partName = "10k resistor";
    automatic.category = "Resistors";
    automatic.parameters = {{"Package", "0603"}};
    automatic.rackId = rack.id;
    automatic.rackSlot = " b2 ";
    normalized.items().push_back(automatic);
    assert(reconcileRackAssignment(normalized, normalized.items().back()));
    assert(normalized.items().back().rackSlot == "B2");

    string error;
    assert(moveItemToRackSlot(normalized, normalized.items().back(), normalized.racks().front(), "c3", error));
    assert(normalized.items().back().rackSlot == "C3");
    assert(!moveItemToRackSlot(normalized, normalized.items().back(), normalized.racks().front(), "f1", error));
    assert(!moveItemToRackSlot(normalized, normalized.items().back(), normalized.racks().front(), "A6", error));

    InventoryStore noWrap;
    InventatoryRack maxRack;
    maxRack.id = "rack-max-code";
    maxRack.code = "R2147483647";
    maxRack.componentType = "Resistors";
    maxRack.rows = 0;
    maxRack.columns = 0;
    noWrap.racks().push_back(maxRack);
    InventoryItem pending;
    pending.id = "rack-no-wrap";
    pending.partName = "10k resistor";
    pending.category = "Resistors";
    pending.parameters = {{"Package", "0603"}};
    noWrap.items().push_back(pending);
    assert(!reconcileRackAssignment(noWrap, noWrap.items().back()));
    assert(noWrap.racks().size() == 1);
    assert(noWrap.items().back().rackAssignment == RackAssignmentMode::Automatic);
    assert(noWrap.items().back().rackId.empty());
  }

  {
    const auto path = testTempRoot() / "inventatory-package-g-quick-labels.conf";
    error_code cleanupError;
    filesystem::remove(path, cleanupError);
    assert(!saveQuickLabels(path, {"label"}, 0));
    assert(saveQuickLabels(path, {"label"}, numeric_limits<uint32_t>::max()));
    vector<string> loaded;
    uint32_t revision = 0;
    assert(loadQuickLabels(path, loaded, revision));
    assert(loaded == vector<string>({"label"}));
    assert(revision == numeric_limits<uint32_t>::max());

    const auto writeMalformed = [&](const string& contents) {
      ofstream output(path, ios::binary | ios::trunc);
      output << contents;
      output.close();
      loaded = {"preserved"};
      revision = 7;
      assert(!loadQuickLabels(path, loaded, revision));
      assert(loaded == vector<string>({"preserved"}));
      assert(revision == 7);
    };
    writeMalformed("quick_label_revision=0\n");
    writeMalformed("quick_label_revision=4294967296\n");
    writeMalformed("quick_label_revision=1 trailing-token\n");
    writeMalformed("quick_label_revision=1\nquick_label_revision=2\n");
    writeMalformed("quick_label_revision=1\nunknown=ignored\n");
    writeMalformed("quick_label_revision=1\nmalformed record\n");
    writeMalformed("quick_label_revision=1\nquick_label=\"unterminated\n");
    filesystem::remove(path, cleanupError);
  }
#endif
}

void testDigiKeyCsvConflictLookup() {
  const string csv =
      "Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity\n"
      "111-AAA-ND,ABC-111,Acme,Part one,5\n"
      "222-BBB-ND,ABC-222,Acme,Part two,5\n"
      "333-CCC-ND,ABC-333,Acme,Part three,5\n";
  InventoryItem first;
  first.id = "first";
  first.digikeyPartNumber = "  111-aaa-nd ";
  InventoryItem duplicate;
  duplicate.id = "duplicate";
  duplicate.digikeyPartNumber = "111-AAA-ND";
  InventoryItem bySku;
  bySku.id = "by-sku";
  bySku.sku = " abc-222";
  InventoryItem blank;
  blank.id = "blank";

  const auto result = parseDigiKeyCsvText(csv, {blank, first, duplicate, bySku});
  assert(result.ok);
  assert(result.candidates.size() == 3);
  // The first matching item in inventory order wins, ignoring case and surrounding spaces.
  assert(result.candidates[0].hasConflict);
  assert(result.candidates[0].existingItemId == "first");
  assert(result.candidates[0].matchedField == "DigiKey part");
  assert(result.candidates[1].hasConflict);
  assert(result.candidates[1].existingItemId == "by-sku");
  assert(result.candidates[1].matchedField == "Manufacturer part");
  // An item with empty codes never conflicts.
  assert(!result.candidates[2].hasConflict);
}

void testDigiKeyMetadataMergeKeepsKnownFields() {
  InventoryItem item;
  item.vendorMetadata.provider = "digikey";
  item.vendorMetadata.providerProductNumber = "P1-ND";
  item.vendorMetadata.categoryPath = {"Passive", "Resistors"};
  item.vendorMetadata.title = "Old title";
  item.vendorMetadata.parameters = {{"Tolerance", "1%"}};

  DigiKeyProductDetails sparse;
  sparse.vendorMetadata.provider = "digikey";
  sparse.vendorMetadata.providerProductNumber = "P1-ND";
  sparse.vendorMetadata.categoryPath = {"Passive", "Resistors"};
  sparse.vendorMetadata.title = "Old title";
  sparse.vendorMetadata.parameters = {{"Tolerance", "1%"}};
  // Nothing differs, so nothing counts as changed.
  assert(!app_actions::mergeDigiKeyMetadata(item, sparse));

  // A later response that omits fields must not blank the stored ones.
  DigiKeyProductDetails omitting;
  omitting.vendorMetadata.title = "New title";
  assert(app_actions::mergeDigiKeyMetadata(item, omitting));
  assert(item.vendorMetadata.title == "New title");
  assert(item.vendorMetadata.providerProductNumber == "P1-ND");
  assert(item.vendorMetadata.categoryPath.size() == 2);
  assert(item.vendorMetadata.parameters.size() == 1);
}

void testDigiKeyMergeKeepsAnotherProviderIdentity() {
  // An item bound to another provider keeps its identity; a DigiKey response must not replace it.
  InventoryItem item;
  item.vendorMetadata.provider = "tme";
  item.vendorMetadata.providerProductNumber = "TME-SYMBOL-1";
  item.vendorMetadata.manufacturerPartNumber = "MPN-1";
  item.vendorMetadata.title = "TME title";
  item.vendorMetadata.categoryPath = {"Connectors"};

  DigiKeyProductDetails details;
  details.vendorMetadata.provider = "digikey";
  details.vendorMetadata.providerProductNumber = "P1-ND";
  details.vendorMetadata.manufacturerPartNumber = "MPN-2";
  details.vendorMetadata.title = "DigiKey title";
  details.vendorMetadata.categoryPath = {"Passive", "Resistors"};
  details.vendorMetadata.parameters = {{"Tolerance", "1%"}};
  // The DigiKey record is kept beside the TME identity, which is not changed.
  assert(app_actions::mergeDigiKeyMetadata(item, details));
  assert(item.vendorMetadata.provider == "tme");
  assert(item.vendorMetadata.providerProductNumber == "TME-SYMBOL-1");
  assert(item.vendorMetadata.manufacturerPartNumber == "MPN-1");
  assert(item.vendorMetadata.title == "TME title");
  assert(item.vendorMetadata.categoryPath.size() == 1);
  assert(item.vendorMetadata.parameters.empty());
  assert(item.vendorSources.size() == 1);
  assert(item.vendorSources.front().provider == "digikey");
  assert(item.vendorSources.front().providerProductNumber == "P1-ND");
  assert(item.vendorSources.front().title == "DigiKey title");
  assert(item.vendorSources.front().categoryPath.size() == 2);
  // The same response again changes nothing.
  assert(!app_actions::mergeDigiKeyMetadata(item, details));
  assert(item.vendorSources.size() == 1);

  // A provider comparison ignores case and surrounding spaces.
  InventoryItem spelledDifferently;
  spelledDifferently.vendorMetadata.provider = " DigiKey ";
  spelledDifferently.vendorMetadata.providerProductNumber = "P1-ND";
  DigiKeyProductDetails sameProvider;
  sameProvider.vendorMetadata.provider = "digikey";
  sameProvider.vendorMetadata.title = "DigiKey title";
  assert(app_actions::mergeDigiKeyMetadata(spelledDifferently, sameProvider));
  assert(spelledDifferently.vendorMetadata.title == "DigiKey title");

  // An unbound item takes the DigiKey identity.
  InventoryItem unbound;
  assert(app_actions::mergeDigiKeyMetadata(unbound, details));
  assert(unbound.vendorMetadata.provider == "digikey");
  assert(unbound.vendorMetadata.providerProductNumber == "P1-ND");
  assert(unbound.vendorMetadata.manufacturerPartNumber == "MPN-2");
  assert(unbound.vendorMetadata.parameters.size() == 1);
}

void testDigiKeyCsvPolishHeaders() {
  const string csv =
      "Indeks,Nr kat. DigiKey,Manufacturer Part Number,Producent,Opis,Numer referencyjny klienta,IloĹ›Ä‡,"
      "Niezrealizowana pozycja zamĂłwienia,Cena jednostkowa,WartoĹ›Ä‡\n"
      "1,308-1571-1-ND,CDMC6D28NP-4R7MC,Sumida America Components Inc.,FIXED IND 4.7UH 3.7A 46.4 MOHM,,10,0,"
      "\"2,62800 zĹ‚\",\"26,28 zĹ‚\"\n";

  const auto result = parseDigiKeyCsvText(csv, {});
  assert(result.ok);
  assert(result.candidates.size() == 1);
  const auto& candidate = result.candidates.front();
  assert(candidate.item.digikeyPartNumber == "308-1571-1-ND");
  assert(candidate.item.sku == "CDMC6D28NP-4R7MC");
  assert(candidate.item.manufacturer == "Sumida America Components Inc.");
  assert(candidate.item.quantity == 10);
  assert(candidate.item.category == "Inductors");
  assert(candidate.item.reorderThreshold == 0);
  assert(candidate.item.parameters.size() == 4);
}

// The order counts the pieces on backorder too, and they are not in the bag.
void testBackorderedPiecesAreNotInTheBag() {
  const auto order = [](const string& resistors, const string& knobs) {
    return parseDigiKeyCsvText("Indeks,Nr kat. DigiKey,Nr producenta,Opis,Ilość,Niezrealizowana pozycja zamówienia\n"
                               "1,311-10.0KHRCT-ND,RC0603FR-0710KL,RES 10K,100," + resistors + "\n"
                               "2,1528-1001-ND,KNOB-RED,KNOB RED PLASTIC,2," + knobs + "\n", {});
  };
  const auto part = order("40", "2");
  assert(part.ok);
  assert(part.candidates.size() == 1);
  assert(part.candidates.front().item.quantity == 60);
  assert(part.candidates.front().backordered == 40);
  assert(part.onBackorder == vector<string>{"KNOB RED PLASTIC"});
  assert(part.warnings.empty());

  const auto all = order("0", "");
  assert(all.candidates.size() == 2);
  assert(all.candidates.front().item.quantity == 100);
  assert(all.onBackorder.empty());
  assert(all.fingerprint.size() == 16);
  assert(all.fingerprint == part.fingerprint);  // the same order, downloaded again later

  // A number that cannot be read is no reason to take all 100. The row is reported, the other one is fine.
  const auto unreadable = order("\"1,000\"", "0");
  assert(unreadable.candidates.size() == 1);
  assert(unreadable.candidates.front().item.partName == "KNOB RED PLASTIC");
  assert(unreadable.warnings.size() == 1);
  assert(unreadable.fingerprint == order("0", "0").fingerprint);  // a better download later is still the same order
  assert(order("-", "").candidates.size() == 2);

  const auto nothing = order("100", "5");  // more than ordered makes no sense, but never a negative count
  assert(!nothing.ok);
  assert(nothing.error.find("backorder") != string::npos);
}

void testAnotherOrderHasAnotherFingerprint() {
  const auto fingerprint = [](const string& lines) {
    return parseDigiKeyCsvText("DigiKey Part #,Manufacturer Part Number,Manufacturer,Description,Quantity,Unit Price\n" + lines, {}).fingerprint;
  };
  const string resistor = "311-10.0KHRCT-ND,RC0603FR-0710KL,YAGEO,RES 10K,100,0.01\n";
  const string knob = "1528-1001-ND,KNOB-RED,Adafruit,KNOB RED PLASTIC,2,1.00\n";
  assert(fingerprint(resistor + knob) == fingerprint(knob + resistor));
  assert(fingerprint(resistor) != fingerprint(resistor + knob));
  assert(fingerprint(resistor) != fingerprint("311-10.0KHRCT-ND,RC0603FR-0710KL,YAGEO,RES 10K,200,0.01\n"));
}

// The file DigiKey gives for an order: "DigiKey Part #", no Manufacturer column, prices with a sign and a total row.
void testDigiKeyCsvOrderDownload() {
  const string csv =
      "\xEF\xBB\xBFIndex,DigiKey Part #,Manufacturer Part Number,Description,Customer Reference,Quantity,Backorder,"
      "Unit Price,Extended Price\n"
      "1,A129830CT-ND,CRGCQ1206F47K,RES 47K OHM 1% 1/4W 1206,,500,0,$0.01636,$8.18\n"
      "2,13-YC158TJR-0710KLCT-ND,YC158TJR-0710KL,RES ARRAY 8 RES 10K OHM 1206,BENCH,250,0,$0.02500,$6.25\n"
      "3,1528-1001-ND,KNOB-RED,KNOB RED PLASTIC,,2,0,$1.00000,$2.00\n"
      ",,,,,,,Subtotal,$16.43\n";
  assert(detectCsvFormat(csv) == CsvFormat::DigiKeyOrder);
  const auto result = parseDigiKeyCsvText(csv, {});
  assert(result.ok);
  assert(result.warnings.empty());
  assert(result.candidates.size() == 3);
  const auto& first = result.candidates.front().item;
  assert(first.digikeyPartNumber == "A129830CT-ND");
  assert(first.sku == "CRGCQ1206F47K");
  assert(first.quantity == 500);
  assert(first.manufacturer.empty());
  assert(first.category == "Resistors");
  assert(first.syncStatus == "needs_metadata");
  // A line with a DigiKey number counts even when the maker's number has no digit in it.
  assert(result.candidates.back().item.sku == "KNOB-RED");

  // A parts list with DigiKey numbers is not an order: its parts must never be added to stock.
  const string row = "\nR1,2,311-10.0KHRCT-ND,RC0603FR-0710KL,RES 10K\n";
  const string bom = "Reference,Quantity,DigiKey Part Number,Manufacturer Part Number,Description" + row;
  assert(detectCsvFormat(bom) != CsvFormat::DigiKeyOrder);
  assert(!parseDigiKeyCsvText(bom, {}).ok);
  const string makerBom = "Reference,Quantity,DigiKey Part Number,Manufacturer Part Number,Description,Manufacturer"
                          "\nR1,2,311-10.0KHRCT-ND,RC0603FR-0710KL,RES 10K,YAGEO\n";
  assert(detectCsvFormat(makerBom) != CsvFormat::DigiKeyOrder);
  assert(!parseDigiKeyCsvText(makerBom, {}).ok);
  // The same list as OrCAD, Eagle and Polish tools name the column.
  for (const char* column : {"Part Reference", "Parts", "Oznaczenie", "Reference(s)", "Ref Designator", "Ref Des"}) {
    const auto other = column + makerBom.substr(makerBom.find(','));
    assert(detectCsvFormat(other) != CsvFormat::DigiKeyOrder);
    assert(!parseDigiKeyCsvText(other, {}).ok);
  }
  // A Polish order without the maker's column is still an order, by its backorder column.
  const string polish = "Indeks,Nr kat. DigiKey,Nr producenta,Opis,Ilość,Niezrealizowana pozycja zamówienia"
                        "\n1,311-10.0KHRCT-ND,RC0603FR-0710KL,RES 10K,10,0\n";
  assert(detectCsvFormat(polish) == CsvFormat::DigiKeyOrder);
  assert(parseDigiKeyCsvText(polish, {}).ok);
  const string list = "Line,Quantity,DigiKey Part Number,Manufacturer Part Number,Description" + row;
  assert(detectCsvFormat(list) != CsvFormat::DigiKeyOrder);
  assert(!parseDigiKeyCsvText(list, {}).ok);

  // A row that cannot be read is still counted, and a file that has the column still needs it filled in.
  assert(parseDigiKeyCsvText(csv + "4,,,LOOSE PART,,1,0,,\n", {}).warnings.size() == 1);
  const auto unnamed = parseDigiKeyCsvText("Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity\n"
                                           "1-ND,A1,Acme,RES,1\n2-ND,A2,,RES,1\n", {});
  assert(unnamed.candidates.size() == 1);
  assert(unnamed.warnings.size() == 1);
}

void testDigiKeyCsvCategoriesFromWholeWords() {
  // Categories come from whole words, so "uf", "nf", "led" and "ic" inside other words are ignored.
  const struct {
    const char* description;
    const char* category;
  } cases[] = {
      {"IC BUF NON-INVERT 5.5V SC70-5", "Integrated Circuits"},
      {"IC FLASH 64MBIT SPI 133MHZ 24UFBGA", "Integrated Circuits"},
      {"SENSOR INFRARED 940NM SMD", "Unsorted"},
      {"CABLE SHIELDED 4 CONDUCTOR", "Unsorted"},
      {"OSC TEMPERATURE CONTROLLED 10MHZ", "Unsorted"},
      {"FERRITE BEAD 600 OHM @ 100MHZ 0603", "Inductors"},
      {"RES SMD 10K OHM 1% 1/10W 0603", "Resistors"},
      {"RES 4.7 OHM 5% 1/4W", "Resistors"},
      {"CAP CER 100NF 50V X7R 0603", "Capacitors"},
      {"1UF 16V X7R 0603", "Capacitors"},
      {"LED GREEN CLEAR 0603 SMD", "Indicators"},
      {"CONN HEADER VERT 10POS 2.54MM", "Connectors"},
      {"CONN IC DIP SOCKET 8POS", "Connectors"},
      {"FIXED IND 4.7UH 3.7A", "Inductors"},
      {"FUSE BOARD MOUNT 1A 32VDC", "Fuses"},
      {"DIODE SCHOTTKY 40V 1A SOD123", "Diodes"},
      {"SWITCH TACTILE SPST-NO 0.05A", "Switches"},
  };
  string csv = "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity\n";
  int rowNumber = 0;
  for (const auto& entry : cases) {
    ++rowNumber;
    csv += to_string(rowNumber) + ",100-" + to_string(rowNumber) + "-ND,MPN-" + to_string(rowNumber) + ",Acme,\"" +
           entry.description + "\",1\n";
  }
  const auto categorized = parseDigiKeyCsvText(csv, {});
  assert(categorized.ok);
  assert(categorized.candidates.size() == sizeof(cases) / sizeof(cases[0]));
  for (size_t index = 0; index < categorized.candidates.size(); ++index) {
    assert(categorized.candidates[index].item.category == cases[index].category);
  }
}

void testDigiKeyCsvCommaDecimalPrices() {
  const string csv =
      "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity,Unit Price,Extended Price\n"
      "1,399-C0603C105K4RACTUCT-ND,C0603C105K4RACTU,KEMET,CAP CER 1UF 16V X7R 0603,50,\"0,13420 zĹ‚\",\"6,71 zĹ‚\"\n";

  auto existing = makeSampleInventory();
  InventoryItem duplicate;
  duplicate.id = "existing-cap";
  duplicate.partName = "Existing Cap";
  duplicate.manufacturer = "KEMET";
  duplicate.category = "Capacitors";
  duplicate.quantity = 7;
  duplicate.digikeyPartNumber = "399-C0603C105K4RACTUCT-ND";
  duplicate.sku = "C0603C105K4RACTU";
  existing.push_back(duplicate);

  const auto result = parseDigiKeyCsvText(csv, existing);
  assert(result.ok);
  assert(result.candidates.size() == 1);
  assert(result.candidates.front().hasConflict);
  assert(result.candidates.front().existingItemId == "existing-cap");
  assert(result.candidates.front().matchedField == "DigiKey part");

  mergeImportedMetadata(duplicate, result.candidates.front().item);
  duplicate.quantity += result.candidates.front().item.quantity;
  assert(duplicate.quantity == 57);
}

void testDigiKeyCsvMergesDuplicateRows() {
  const string csv =
      "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity\n"
      "1,123-ABC-ND,ABC-123,Acme,Test resistor,3\n"
      "2,123-ABC-ND,ABC-123,Acme,Test resistor,5\n";
  const auto result = parseDigiKeyCsvText(csv, {});
  assert(result.ok);
  assert(result.candidates.size() == 1);
  assert(result.candidates.front().item.quantity == 8);
  assert(result.candidates.front().warnings.size() == 1);
}

void testDigiKeyCsvMergesRowsWithoutDigiKeyNumber() {
  const string csv =
      "Manufacturer Part Number,Manufacturer,Description,Quantity\n"
      "ABC-456,Acme,Fallback part,2\n"
      "ABC-456,Acme,Fallback part,4\n";
  const auto result = parseDigiKeyCsvText(csv, {});
  assert(result.ok);
  assert(result.candidates.size() == 1);
  assert(result.candidates.front().item.quantity == 6);
}

void testDigiKeyPackageSearchIsBounded() {
  using digikey_detail::extractComponentPackageFromText;
  assert(extractComponentPackageFromText("IC REG LDO 3.3V SOT-23-5").value_or("") == "SOT-23-5");
  assert(extractComponentPackageFromText("Microchip QFN-32 package").value_or("") == "QFN-32");
  assert(extractComponentPackageFromText("10uF 16V 1206 X5R").value_or("") == "1206");
  assert(!extractComponentPackageFromText("no package named here").has_value());

  // Only the first 4096 bytes are searched, so a long digit run cannot exhaust the matcher stack.
  const auto longRun = extractComponentPackageFromText("SOIC-" + string(1000000, '7'));
  assert(longRun.has_value());
  assert(longRun->size() <= 4096);
  assert(longRun->rfind("SOIC-", 0) == 0);
  assert(!extractComponentPackageFromText(string(4096, ' ') + "SOIC-16").has_value());
}

void testDigiKeyCsvMissingManufacturerPartNumber() {
  const string csv = "Digi-Key Part Number,Manufacturer,Description,Quantity\n"
                     "123-ND,Acme,Missing manufacturer part,3\n";
  const auto result = parseDigiKeyCsvText(csv, {});
  assert(!result.ok);
}

void testDigiKeyCsvOverflowingQuantity() {
  const string csv = "Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity\n"
                     "123-ND,ABC-123,Acme,Overflow quantity,2147483648\n";
  const auto result = parseDigiKeyCsvText(csv, {});
  assert(!result.ok);
}

// The user moved the part to a drawer and named its maker their own way. An order of the same part does
// not put it back into the import inbox.
void testAnOrderOfAKnownPartOnlyFillsItsEmptyFields() {
  InventoryItem known;
  known.manufacturer = "Kemet (old stock)";
  known.location = "Drawer 4";
  known.sku = "C0603C105K4RACTU";
  InventoryItem ordered;
  ordered.manufacturer = "KEMET";
  ordered.location = "Import Inbox";
  ordered.sku = "OTHER";
  ordered.category = "Capacitors";
  ordered.digikeyPartNumber = "399-1-ND";
  mergeImportedMetadata(known, ordered);
  assert(known.manufacturer == "Kemet (old stock)");
  assert(known.location == "Drawer 4");
  assert(known.sku == "C0603C105K4RACTU");
  assert(known.category == "Capacitors");
  assert(known.digikeyPartNumber == "399-1-ND");
}

// "1,000" read as 1 would be a wrong count that nobody notices. The row is left out, and the user is told.
void testAQuantityThatIsNotAPlainNumberIsNotGuessed() {
  for (const string quantity : {"1,000", "1.000", "12 pcs", "5.5", "-3", "1e3"}) {
    setTestNote(quantity);
    const auto result = parseDigiKeyCsvText(
        "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity\n"
        "1,GOOD-ND,GOOD-1,Acme,Good part,3\n"
        "2,ODD-ND,ODD-1,Acme,Odd part,\"" + quantity + "\"\n", {});
    assert(result.ok);
    assert(result.candidates.size() == 1);
    assert(result.candidates.front().item.quantity == 3);
    assert(result.warnings.size() == 1);
    assert(result.warnings.front().find("row 3") != string::npos);
  }
}

}  // namespace

void inventatory_test::registerDigiKeyImportTests(TestList& tests) {
  tests.add("import", "DigiKeyPackageSearchIsBounded", testDigiKeyPackageSearchIsBounded);
  tests.add("import", "DigiKeyOversizedJsonStrings", testDigiKeyOversizedJsonStrings);
  tests.add("import", "DigiKeyOfferParsing", testDigiKeyOfferParsing);
  tests.add("import", "DigiKeyParsingRobustness", testDigiKeyParsingRobustness);
  tests.add("import", "PackageGHardening", testPackageGHardening);
  tests.add("import", "DigiKeyCsvPolishHeaders", testDigiKeyCsvPolishHeaders);
  tests.add("import", "DigiKeyCsvOrderDownload", testDigiKeyCsvOrderDownload);
  tests.add("import", "DigiKeyCsvCategoriesFromWholeWords", testDigiKeyCsvCategoriesFromWholeWords);
  tests.add("import", "DigiKeyCsvCommaDecimalPrices", testDigiKeyCsvCommaDecimalPrices);
  tests.add("import", "DigiKeyCsvMergesDuplicateRows", testDigiKeyCsvMergesDuplicateRows);
  tests.add("import", "DigiKeyCsvMergesRowsWithoutDigiKeyNumber", testDigiKeyCsvMergesRowsWithoutDigiKeyNumber);
  tests.add("import", "DigiKeyCsvMissingManufacturerPartNumber", testDigiKeyCsvMissingManufacturerPartNumber);
  tests.add("import", "DigiKeyCsvOverflowingQuantity", testDigiKeyCsvOverflowingQuantity);
  tests.add("import", "DigiKeyCsvConflictLookup", testDigiKeyCsvConflictLookup);
  tests.add("import", "DigiKeyMetadataMergeKeepsKnownFields", testDigiKeyMetadataMergeKeepsKnownFields);
  tests.add("import", "BackorderedPiecesAreNotInTheBag", testBackorderedPiecesAreNotInTheBag);
  tests.add("import", "AnotherOrderHasAnotherFingerprint", testAnotherOrderHasAnotherFingerprint);
  tests.add("import", "DigiKeyMergeKeepsAnotherProviderIdentity", testDigiKeyMergeKeepsAnotherProviderIdentity);
  tests.add("import", "AnOrderOfAKnownPartOnlyFillsItsEmptyFields", testAnOrderOfAKnownPartOnlyFillsItsEmptyFields);
  tests.add("import", "AQuantityThatIsNotAPlainNumberIsNotGuessed", testAQuantityThatIsNotAPlainNumberIsNotGuessed);
}
