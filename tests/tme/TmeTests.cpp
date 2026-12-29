// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// TME answers, parts and labels.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/LabelFixtures.h"
#include "support/TestRegistry.h"
#include "support/VendorParityFixture.h"

#include "app/common/AppActionSupport.h"
#include "core/inventory/Inventory.h"
#include "core/parts/PartDescriptor.h"
#include "core/transfer/InventoryTransfer.h"
#include "label_printer/core/LabelPrinter.h"
#include "label_printer/core/LabelPrinterPrivate.h"
#include "platform/tme/TmeApi.h"
#include "platform/tme/TmeEncoding.h"
#include "platform/tme/TmeVocabulary.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

void testTmeEncodingPrimitives() {
  // The token request sends "token:secret" as HTTP Basic credentials.
  assert(tme_encoding::base64Encode("tok:sec") == "dG9rOnNlYw==");
  assert(tme_encoding::base64Encode(string("\x00\xff", 2)) == "AP8=");
  assert(tme_encoding::base64Encode("Ma") == "TWE=");
  // Percent-encoding: spaces become %20, and the brackets of symbols[] are escaped.
  assert(tme_encoding::percentEncode("a b/c~_.-") == "a%20b%2Fc~_.-");
  assert(tme_encoding::percentEncode("symbols[]") == "symbols%5B%5D");
}

void testTmeHttpErrorIsNotAnAnswer() {
  string error;
  assert(tmeHttpResponseUsable(200, "{}", &error));
  // A server error without a TME envelope is a failure, not an empty answer.
  assert(!tmeHttpResponseUsable(503, R"({"detail":"down"})", &error));
  assert(error == "TME returned an error (HTTP 503)");
  assert(!tmeHttpResponseUsable(502, "<html>Bad gateway</html>", &error));
  // TME names some request errors in its envelope; the envelope check reports those.
  assert(tmeHttpResponseUsable(400, R"({"status":"E_INPUT_PARAMS_VALIDATION_ERROR"})", &error));
}

void testTmeResponseParsing() {
  // The v2 envelope is { status, message, error_data, data }, with products in data.elements.
  // The field names follow the v2 sample; a live response confirms them.
  vector<TmeProductDetails> products;
  string error;
  const string found = R"({"status":"OK","message":"","error_data":[],"data":{"elements":[{"symbol":"1N4148-TP",)"
                       R"("manufacturer":{"id":271,"name":"Vishay"},"manufacturer_symbols":["1N4148","1N4148-TP"],)"
                       R"("description":"Diode switching","category":{"id":42,"name":"Diodes"}}]}})";
  assert(parseTmeProductResponse(found, products, &error));
  assert(products.size() == 1);
  assert(products.front().vendorMetadata.provider == "tme");
  assert(products.front().vendorMetadata.providerProductNumber == "1N4148-TP");
  assert(products.front().vendorMetadata.manufacturerPartNumber == "1N4148");
  assert(products.front().manufacturerPartNumbers.size() == 2);
  assert(products.front().manufacturerName == "Vishay");
  assert(products.front().productDescription == "Diode switching");
  // Classified under the DigiKey family; TME's own category stays in the vendor category path.
  assert(products.front().categoryName == "Discrete Semiconductor Products");
  assert(products.front().vendorMetadata.categoryPath == vector<string>{"Discrete Semiconductor Products"});
  assert(products.front().vendorMetadata.categoryId == "42");

  // The status is optional, and a list without one is read the same way.
  assert(parseTmeProductResponse(R"({"data":{"elements":[{"symbol":"1N4148-TP"}]}})", products, &error));
  assert(products.size() == 1);
  // A successful answer with no products is not an error.
  assert(parseTmeProductResponse(R"({"status":"OK","data":{"elements":[]}})", products, &error));
  assert(products.empty());
  // A status other than OK fails with its message. Authorization statuses are recognised.
  assert(!parseTmeProductResponse(R"({"status":"E_AUTHORIZATION_FAILED","message":"Access denied.","data":[]})",
                                  products, &error));
  assert(error.find("E_AUTHORIZATION_FAILED") != string::npos);
  assert(isTmeAuthorizationStatus("E_AUTHORIZATION_FAILED"));
  assert(isTmeAuthorizationStatus("FORBIDDEN"));
  assert(!isTmeAuthorizationStatus("E_SYMBOL_NOT_FOUND"));
  // Data without a product list, and a body that is not JSON, both fail.
  assert(!parseTmeProductResponse(R"({"status":"OK","data":{}})", products, &error));
  assert(!parseTmeProductResponse(R"({"status":"OK"})", products, &error));
  assert(!parseTmeProductResponse(R"([1,2])", products, &error));
  assert(!parseTmeProductResponse("<html>403</html>", products, &error));
  // Records without a symbol fail and name their fields, so a layout change shows at once.
  assert(!parseTmeProductResponse(R"({"status":"OK","data":{"elements":[{"Producer":"X"}]}})", products, &error));
  assert(error.find("Producer") != string::npos);
  // A product search nests its records one level down, under data.products.
  assert(parseTmeProductResponse(
      R"({"status":"OK","data":{"products":{"elements":[{"symbol":"S1","manufacturer_symbols":["MPN1"]}]}}})", products,
      &error));
  assert(products.size() == 1);
  assert(products.front().vendorMetadata.providerProductNumber == "S1");
  assert(products.front().vendorMetadata.manufacturerPartNumber == "MPN1");
  // The availability flags read as words, and a part that cannot be ordered is marked so.
  assert(parseTmeProductResponse(
      R"({"status":"OK","data":{"elements":[{"symbol":"X1","product_status":["NOT_IN_OFFER","HARDLY_AVAILABLE"]}]}})",
      products, &error));
  assert(products.size() == 1);
  assert(!products.front().orderable);
  assert(products.front().productStatus == "Not in offer; Hardly available");
  assert(parseTmeProductResponse(R"({"status":"OK","data":{"elements":[{"symbol":"X2","product_status":[]}]}})",
                                 products, &error));
  assert(products.front().orderable);
  assert(products.front().productStatus.empty());
}

void testTmeLookupIdentityRules() {
  TmeProductDetails product;
  product.vendorMetadata.manufacturerPartNumber = " 1N4148 ";
  assert(tmePartNumberMatches("1n4148", product));
  assert(tmePartNumberMatches(" 1N4148", product));
  // Containment is not a match: a short part number must not select a longer product.
  assert(!tmePartNumberMatches("1N414", product));
  assert(!tmePartNumberMatches("1N4148X", product));
  assert(!tmePartNumberMatches("", product));
  // A product that lists several manufacturer part numbers matches on any of them.
  TmeProductDetails listed;
  listed.vendorMetadata.manufacturerPartNumber = "LM358N";
  listed.manufacturerPartNumbers = {"LM358N", "LM358"};
  assert(tmePartNumberMatches("lm358", listed));
  assert(!tmePartNumberMatches("LM35", listed));
}

void testTmeMergeKeepsSelectedIdentity() {
  TmeProductDetails tme;
  tme.vendorMetadata.provider = "tme";
  tme.vendorMetadata.providerProductNumber = "1N4148-TP";
  tme.vendorMetadata.manufacturerPartNumber = "1N4148";
  tme.vendorMetadata.title = "Diode switching";
  tme.vendorMetadata.categoryPath = {"Diodes"};
  tme.vendorMetadata.parameters = {{"Package", "DO-35"}};
  tme.manufacturerName = "Vishay";
  tme.productDescription = "Diode switching";

  // An unbound item takes TME as its selected source and fills the empty name and manufacturer.
  InventoryItem item;
  item.sku = "1N4148";
  assert(app_actions::mergeTmeMetadata(item, tme));
  assert(item.vendorMetadata.provider == "tme");
  assert(item.vendorMetadata.providerProductNumber == "1N4148-TP");
  assert(item.partName == "DIODE SWITCHING");
  assert(item.manufacturer == "Vishay");
  assert(item.vendorSources.empty());
  // The same product again changes nothing.
  assert(!app_actions::mergeTmeMetadata(item, tme));

  // An item bound to DigiKey keeps DigiKey as its selected source and keeps TME beside it.
  InventoryItem digiKeyItem;
  digiKeyItem.vendorMetadata.provider = "digikey";
  digiKeyItem.vendorMetadata.providerProductNumber = "1N4148-ND";
  assert(app_actions::mergeTmeMetadata(digiKeyItem, tme));
  assert(digiKeyItem.vendorMetadata.provider == "digikey");
  assert(digiKeyItem.vendorMetadata.providerProductNumber == "1N4148-ND");
  assert(digiKeyItem.vendorSources.size() == 1);
  assert(digiKeyItem.vendorSources.front().provider == "tme");
  assert(digiKeyItem.vendorSources.front().providerProductNumber == "1N4148-TP");

  // A record without a symbol is neither applied nor stored.
  TmeProductDetails unnamed;
  unnamed.vendorMetadata.provider = "tme";
  assert(!app_actions::mergeTmeMetadata(item, unnamed));
  assert(!app_actions::mergeTmeMetadata(digiKeyItem, unnamed));
  assert(digiKeyItem.vendorSources.size() == 1);

  // Only a part that came from TME is looked up at TME: by its symbol.
  assert(app_actions::tmeRefreshIdentifier(item).isSymbol);
  assert(app_actions::tmeRefreshIdentifier(item).value == "1N4148-TP");
  // A DigiKey part is never looked up at TME, even with a TME record beside it.
  assert(app_actions::tmeRefreshIdentifier(digiKeyItem).value.empty());
  InventoryItem byPartNumber;
  byPartNumber.sku = "1N4148-ND";
  byPartNumber.vendorMetadata.provider = "digikey";
  byPartNumber.vendorMetadata.providerProductNumber = "1N4148-ND";
  byPartNumber.vendorMetadata.manufacturerPartNumber = " 1N4148 ";
  assert(app_actions::tmeRefreshIdentifier(byPartNumber).value.empty());
  // A TME part without a symbol searches by its manufacturer part number, trimmed.
  InventoryItem tmeByPartNumber;
  tmeByPartNumber.vendorMetadata.provider = "tme";
  tmeByPartNumber.vendorMetadata.manufacturerPartNumber = " 1N4148 ";
  const auto searchedByPartNumber = app_actions::tmeRefreshIdentifier(tmeByPartNumber);
  assert(!searchedByPartNumber.isSymbol);
  assert(searchedByPartNumber.value == "1N4148");
  // A part with no recorded origin is not looked up at TME at all, even when it has a SKU.
  InventoryItem bySku;
  bySku.sku = " LM358 ";
  assert(app_actions::tmeRefreshIdentifier(bySku).value.empty());
  InventoryItem nothing;
  assert(app_actions::tmeRefreshIdentifier(nothing).value.empty());
}

void testTmeSourceChangeIsRecorded() {
  // A TME record beside a DigiKey part is a recorded change that validates and survives a reload.
  const auto path = testTempRoot() / "inventatory-tme-source-history-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  InventoryStore store;
  InventoryItem item;
  item.id = "tme-source-item";
  item.partName = "CAP CER 0.47UF 10V X5R 0603";
  item.manufacturer = "Walsin";
  item.category = "Capacitors";
  item.quantity = 3;
  item.sku = "1292-1646-1-ND";
  item.digikeyPartNumber = "1292-1646-1-ND";
  item.vendorMetadata.provider = "digikey";
  item.vendorMetadata.providerProductNumber = "1292-1646-1-ND";
  item.lastUpdated = 1710000000;
  item.createdAt = 1710000000;
  store.items().push_back(item);
  assert(ensureInventoryCommitHistory(path, store));
  assert(store.save(path));

  // The TME refresh of this part adds the TME record beside the DigiKey one.
  TmeProductDetails details;
  details.vendorMetadata.provider = "tme";
  details.vendorMetadata.providerProductNumber = "0603X474K100CT";
  details.vendorMetadata.manufacturerPartNumber = "0603X474K100CT";
  details.productDescription = "MLCC SMD capacitor 0.47uF";
  details.categoryName = "MLCC SMD capacitors";
  InventoryStore refreshed = store;
  assert(app_actions::mergeTmeMetadata(refreshed.items().front(), details));
  assert(refreshed.items().front().vendorSources.size() == 1);

  InventoryCommitDraft refreshDraft;
  refreshDraft.source = "tme";
  refreshDraft.message = "TME refresh batch";
  InventoryCommit refreshCommit;
  assert(refreshed.saveWithCommit(path, store, refreshDraft, {}, nullptr, &refreshCommit));
  assert(!refreshCommit.id.empty());
  assert(refreshCommit.changedItemCount == 1);

  InventoryStore reloaded;
  assert(reloaded.load(path));
  assert(reloaded.items().size() == 1);
  assert(reloaded.items().front().vendorSources.size() == 1);
  assert(reloaded.items().front().vendorSources.front().provider == "tme");
  assert(reloaded.items().front().vendorSources.front().providerProductNumber == "0603X474K100CT");
  assert(reloaded.items().front().vendorMetadata.provider == "digikey");
  filesystem::remove(path, cleanupError);
}

void testTmeLabelScan() {
  // QR text of a TME bag label, as the scanner forwards it.
  const string payload =
      "QTY:5 PN:0ZCM0010FF2G PO:00000000/1 MFR:BELFUSE MPN:0ZCM0010FF2G CoO:TW RoHS "
      "https://www.tme.eu/details/0ZCM0010FF2G";
  const auto label = parseTmeLabelPayload(payload);
  assert(label.has_value());
  assert(label->symbol == "0ZCM0010FF2G");
  assert(label->manufacturerPartNumber == "0ZCM0010FF2G");
  assert(label->manufacturer == "BELFUSE");
  assert(label->orderNumber == "00000000/1");
  assert(label->productUrl == "https://www.tme.eu/details/0ZCM0010FF2G");
  assert(label->quantity == 5);

  // DigiKey codes and other text are not TME labels.
  assert(!parseTmeLabelPayload("10-ECA-1CM101ICT-ND").has_value());
  assert(!parseTmeLabelPayload("1P100539846390003").has_value());
  assert(!parseTmeLabelPayload("PN:0ZCM0010FF2G").has_value());
  assert(!parseTmeLabelPayload("QTY:x PN:0ZCM0010FF2G MPN:0ZCM0010FF2G").has_value());
  assert(!parseTmeLabelPayload("PN:0ZCM;DROP MPN:0ZCM").has_value());

  // A manufacturer part number may carry a '*' (CONNFLY DS1023-1*40S21). A TME symbol may not.
  const auto asterisk = parseTmeLabelPayload("QTY:2 PN:ZL262-40SG MFR:CONNFLY MPN:DS1023-1*40S21 RoHS");
  assert(asterisk.has_value());
  assert(asterisk->symbol == "ZL262-40SG");
  assert(asterisk->manufacturerPartNumber == "DS1023-1*40S21");
  assert(!parseTmeLabelPayload("PN:ZL262*40SG MPN:DS1023").has_value());
  assert(!parseTmeLabelPayload("PN:ZL262-40SG MPN:DS*1023;DROP").has_value());

  // The first scan creates one placeholder that carries the TME symbol; a second scan matches it.
  InventoryStore store;
  const auto created = resolveScanCode(store, payload);
  assert(created.matched);
  assert(created.created);
  assert(store.items().size() == 1);
  auto* placeholder = store.findById(created.itemId);
  assert(placeholder != nullptr);
  assert(placeholder->vendorMetadata.provider == "tme");
  assert(placeholder->vendorMetadata.providerProductNumber == "0ZCM0010FF2G");
  assert(placeholder->partName == "Scanned TME Item");
  assert(tmeProductSymbol(*placeholder) == "0ZCM0010FF2G");
  const auto again = resolveScanCode(store, payload);
  assert(again.matched);
  assert(!again.created);
  assert(again.itemId == created.itemId);
  assert(store.items().size() == 1);

  // The TME record replaces the placeholder name, and the item stays bound to TME.
  TmeProductDetails details;
  details.vendorMetadata.provider = "tme";
  details.vendorMetadata.providerProductNumber = "0ZCM0010FF2G";
  details.vendorMetadata.manufacturerPartNumber = "0ZCM0010FF2G";
  details.productDescription = "Fuse: polymer PTC; 100mA; SMD 0603";
  details.manufacturerName = "BEL FUSE";
  assert(app_actions::mergeTmeMetadata(*placeholder, details));
  assert(placeholder->partName == "FUSE POLYMER PTC 100MA SMD 0603");
  assert(placeholder->manufacturer == "BEL FUSE");
  assert(placeholder->vendorMetadata.provider == "tme");
  assert(placeholder->syncStatus == "synced");
}

void testTmeDetailParsing() {
  // Real v2 responses for one capacitor, pinning how its records are read.
  const string parameters =
      R"JSON({"status":"OK","data":{"elements":[{"symbol":"0603X474K100CT","parameters":{"elements":[{"id":2,"name":"Manufacturer","values":[{"id":851,"value":"WALSIN"}]},{"id":115,"name":"Type of capacitor","values":[{"id":1437230,"value":"ceramic"}]},{"id":2650,"name":"Kind of capacitor","values":[{"id":1437413,"value":"MLCC"}]},{"id":118,"name":"Capacitance","values":[{"id":1437945,"value":"0.47\u00b5F"}]},{"id":120,"name":"Operating voltage","values":[{"id":1437419,"value":"10V"}]},{"id":116,"name":"Dielectric","values":[{"id":1437420,"value":"X5R"}]},{"id":39,"name":"Tolerance","values":[{"id":1819340,"value":"\u00b110%"}]},{"id":10,"name":"Mounting","values":[{"id":1436750,"value":"SMD"}]},{"id":2932,"name":"Case - inch","values":[{"id":1620227,"value":"0603"}]},{"id":2931,"name":"Case - mm","values":[{"id":1620228,"value":"1608"}]},{"id":32,"name":"Operating temperature","values":[{"id":1819360,"value":"-55...85\u00b0C"}]}]}}]}})JSON";
  const string files =
      R"JSON({"status":"OK","data":{"elements":[{"symbol":"0603X474K100CT","assets":{"primary_photo":{"prime":"\/\/ce8dc832c.cloudimg.io\/v7\/_cdn_\/AA\/F2\/B0\/00\/1\/733098_1.jpg?width=640&height=480&wat=1&wat_url=_tme-wrk_%2Ftme_new_render3d.png&wat_scale=100p&ci_sign=b581469a721118f8ca2768a949685b3548c66ba5","thumbnail":"\/\/ce8dc832c.cloudimg.io\/v7\/_cdn_\/AA\/F2\/B0\/00\/1\/733098_1.jpg?width=100&height=75&q=75&ci_sign=96eb51ef4a890459099c72c0e3754a4dadab8db2","high_resolution":"\/\/ce8dc832c.cloudimg.io\/v7\/_cdn_\/AA\/F2\/B0\/00\/1\/733098_1.jpg?width=1440&height=1080&wat=1&wat_url=_tme-wrk_%2Ftme_new_render3d.png&wat_scale=100p&ci_sign=6b8918ce4ccc9b6896f24b9aae305914453ee8eb"},"additional":{"elements":[]},"presentation":{"elements":[]}},"documents":{"elements":[{"url":"\/\/www.tme.eu\/Document\/e45476bf270793f696988c4e93ce1237\/ASC_General_Purpose.pdf","type":"DTE","size":1198234,"file_name":"ASC_General_Purpose.pdf","language":"EN"}]},"parameter_images":{"elements":[]}}]}})JSON";
  const string data =
      R"JSON({"status":"OK","data":{"elements":[{"stock_quantity":0,"symbol":"0603X474K100CT","unit":{"id":"ST","short_name":"pcs","singular_translation":"Piece","plural_translation":null},"prices":{"elements":[{"amount":4000,"price":0.00638,"special":false}],"tax":{"type":"VAT","rate":23.0},"currency":"EUR","type":"GROSS"},"deliveries":null}]}})JSON";

  TmeProductDetails product;
  product.vendorMetadata.provider = "tme";
  product.vendorMetadata.providerProductNumber = "0603X474K100CT";
  string error;
  assert(parseTmeParameterResponse(parameters, "0603X474K100CT", product, &error));
  const auto parameterValue = [&](const string& name) {
    for (const auto& parameter : product.parameters) {
      if (parameter.name == name) return parameter.value;
    }
    return string();
  };
  assert(parameterValue("Mounting Type") == "SMD");
  const auto tolerance = parameterValue("Tolerance");
  assert(tolerance.size() >= 3);
  assert(tolerance.compare(tolerance.size() - 3, 3, "10%") == 0);
  assert(parameterValue("Dielectric") == "X5R");
  assert(parameterValue("Operating Voltage") == "10V");
  assert(parameterValue("Package / Case") == "0603 (1608 Metric)");
  assert(product.packageName == "0603 (1608 Metric)");
  // The manufacturer comes from the product record; case sizes fold into the package.
  assert(parameterValue("Manufacturer").empty());
  assert(parameterValue("Case - inch").empty());
  assert(parameterValue("Case - mm").empty());
  assert(product.vendorMetadata.parameters.size() == product.parameters.size());

  // The datasheet is the DTE-type PDF, as a full URL.
  assert(parseTmeDocumentResponse(files, "0603X474K100CT", product, &error));
  assert(product.datasheetUrl ==
         "https://www.tme.eu/Document/e45476bf270793f696988c4e93ce1237/ASC_General_Purpose.pdf");

  // Stock is the quantity on hand, and the price is the lowest quantity break.
  assert(parseTmeStockAndPriceResponse(data, "0603X474K100CT", product, &error));
  assert(product.quantityAvailable == "0");
  assert(product.unitPrice == "0.00638 EUR from 4000 pcs");

  // A detail record for another symbol is never used for this product.
  TmeProductDetails other;
  assert(parseTmeParameterResponse(parameters, "NOT-THIS-ONE", other, &error));
  assert(other.parameters.empty());
  assert(parseTmeDocumentResponse(files, "NOT-THIS-ONE", other, &error));
  assert(other.datasheetUrl.empty());
  assert(parseTmeStockAndPriceResponse(data, "NOT-THIS-ONE", other, &error));
  assert(other.unitPrice.empty());

  // A rejected request is an error, and a body that is not JSON is an error.
  TmeProductDetails rejected;
  assert(!parseTmeParameterResponse(R"({"status":"E_AUTHORIZATION_FAILED","message":"Access denied.","data":[]})",
                                    "0603X474K100CT", rejected, &error));
  assert(error.find("E_AUTHORIZATION_FAILED") != string::npos);
  assert(!parseTmeDocumentResponse("<html>403</html>", "0603X474K100CT", rejected, &error));
}

// Shaped like live TME v2 answers: the minimum and multiple come with the product, gross prices
// with the VAT rate come with stock. Symbols and amounts are synthetic.
void testTmeOfferParsing() {
  const string found =
      R"({"status":"OK","data":{"elements":[{"symbol":"SYN-OPA-0200","manufacturer_symbols":["SYN-OPA-0200"],)"
      R"("manufacturer":{"id":77,"name":"SYNTHETIC PARTS"},"description":"IC: operational amplifier; SO8",)"
      R"("multiples":5,"minimal_amount":10,"packing":{"elements":[{"id":"RL1","amount":2500}]}}]}})";
  vector<TmeProductDetails> products;
  string error;
  assert(parseTmeProductResponse(found, products, &error));
  assert(products.size() == 1);
  auto product = products.front();
  assert(product.minimumOrder == 10);
  assert(product.multiple == 5);

  const auto data = [](const string& prices) {
    return R"({"status":"OK","data":{"elements":[{"stock_quantity":3783,"symbol":"SYN-OPA-0200",)"
           R"("unit":{"id":"ST","short_name":"pcs"},"prices":)" +
           prices + R"(,"deliveries":null}]}})";
  };
  // Gross prices become net with the rate TME sent: 0.2202 at 23 percent is 0.179024.
  const auto gross = data(
      R"({"elements":[{"amount":5,"price":0.1808,"special":false},)"
      R"({"amount":1,"price":0.2202,"special":false},{"amount":2500,"price":0.1058,"special":false}],)"
      R"("tax":{"type":"VAT","rate":23.0},"currency":"EUR","type":"GROSS"})");
  assert(parseTmeStockAndPriceResponse(gross, "SYN-OPA-0200", product, &error));
  assert(product.offer.has_value());
  const auto& offer = *product.offer;
  assert(offer.provider == "tme");
  assert(offer.sku == "SYN-OPA-0200");
  assert(offer.currency == "EUR");
  assert(offer.manufacturer == "SYNTHETIC PARTS");
  assert(offer.manufacturerPartNumber == "SYN-OPA-0200");
  assert(offer.breaks.size() == 3);
  assert(offer.breaks[0].quantity == 1);
  assert(offer.breaks[0].unitMicros == 179024);
  assert(offer.breaks[1].quantity == 5);
  assert(offer.breaks[1].unitMicros == 146992);
  assert(offer.breaks[2].quantity == 2500);
  assert(offer.breaks[2].unitMicros == 86016);
  assert(offer.stock == 3783ULL);
  assert(offer.minimumOrder == 10);
  assert(offer.multiple == 5);
  // The label price stays as TME printed it.
  assert(product.unitPrice == "0.2202 EUR");

  // Net prices are kept as they are.
  auto net = product;
  assert(
      parseTmeStockAndPriceResponse(data(R"({"elements":[{"amount":1,"price":0.17}],"currency":"PLN","type":"NET"})"),
                                    "SYN-OPA-0200", net, &error));
  assert(net.offer.has_value());
  assert(net.offer->currency == "PLN");
  assert(net.offer->breaks.front().unitMicros == 170000);

  // Gross without a rate, an unknown type, an unreadable price or a bad currency: no offer.
  for (const char* prices :
       {R"({"elements":[{"amount":1,"price":0.2}],"currency":"EUR","type":"GROSS"})",
        R"({"elements":[{"amount":1,"price":0.2}],"tax":{"rate":23},"currency":"EUR","type":"OTHER"})",
        R"({"elements":[{"amount":1,"price":0.2},{"amount":5,"price":"n/a"}],"currency":"EUR","type":"NET"})",
        R"({"elements":[{"amount":1,"price":0.2}],"currency":"euro","type":"NET"})"}) {
    auto rejected = product;
    assert(parseTmeStockAndPriceResponse(data(prices), "SYN-OPA-0200", rejected, &error));
    assert(!rejected.offer.has_value());
  }
}

void testTmeMergeFillsEnrichment() {
  // The record the TME product lookup assembles for a capacitor.
  TmeProductDetails details;
  details.vendorMetadata.provider = "tme";
  details.vendorMetadata.providerProductNumber = "0603X474K100CT";
  details.vendorMetadata.manufacturerPartNumber = "0603X474K100CT";
  details.vendorMetadata.categoryId = "42";
  details.vendorMetadata.categoryPath = {"MLCC SMD capacitors"};
  details.vendorMetadata.productUrl = "https://www.tme.eu/details/0603X474K100CT";
  details.productDescription = "MLCC SMD capacitor 0.47uF";
  details.manufacturerName = "WALSIN";
  details.categoryName = "MLCC SMD capacitors";
  details.parameters = {{"Mounting Type", "SMD"}, {"Capacitance", "0.47uF"}, {"Package / Case", "0603 (1608 Metric)"}};
  details.vendorMetadata.parameters = details.parameters;
  details.packageName = "0603 (1608 Metric)";
  details.productUrl = "https://www.tme.eu/details/0603X474K100CT";
  details.datasheetUrl = "https://www.tme.eu/Document/e45/ASC.pdf";
  details.quantityAvailable = "0";
  details.unitPrice = "0.00638 EUR from 4000 pcs";
  details.productStatus = "Hardly available";

  // A part scanned from a TME label starts as a placeholder that carries only its symbol.
  InventoryItem item;
  item.partName = "Scanned TME Item";
  item.manufacturer = "Unknown";
  item.category = "Unsorted";
  item.vendorMetadata.provider = "tme";
  item.vendorMetadata.providerProductNumber = "0603X474K100CT";
  assert(app_actions::mergeTmeMetadata(item, details));
  assert(item.partName == "MLCC SMD CAPACITOR 0.47UF");
  assert(item.manufacturer == "WALSIN");
  assert(item.category == "MLCC SMD capacitors");
  assert(item.sku == "0603X474K100CT");
  assert(item.productUrl == "https://www.tme.eu/details/0603X474K100CT");
  assert(item.datasheetUrl == "https://www.tme.eu/Document/e45/ASC.pdf");
  assert(item.vendorMetadata.categoryId == "42");
  assert(item.vendorMetadata.productUrl == "https://www.tme.eu/details/0603X474K100CT");
  assert(item.vendorMetadata.categoryPath == details.vendorMetadata.categoryPath);
  assert(item.vendorMetadata.parameters.size() == 3);
  const auto valueOf = [](const InventoryItem& part, const string& name) {
    for (const auto& parameter : part.parameters) {
      if (parameter.name == name) return parameter.value;
    }
    return string();
  };
  assert(valueOf(item, "Mounting Type") == "SMD");
  // "Package" updates the matching "Package / Case" entry, so the package is stored once.
  assert(valueOf(item, "Package / Case") == "0603 (1608 Metric)");
  assert(item.parameters.size() == 6);
  assert(valueOf(item, "Quantity Available") == "0");
  assert(valueOf(item, "Unit Price") == "0.00638 EUR from 4000 pcs");
  assert(valueOf(item, "Product Status") == "Hardly available");
  assert(item.syncStatus == "synced");
  // The same record again changes nothing.
  assert(!app_actions::mergeTmeMetadata(item, details));
  // The item is complete with a vendor number, a category, a datasheet and a product page.
  assert(!item.hasMissingMetadata());

  // A DigiKey-bound part keeps its data; the TME record is kept beside it.
  InventoryItem digiKeyItem;
  digiKeyItem.partName = "CAP CER 0.47UF 10V X5R 0603";
  digiKeyItem.category = "Multilayer Ceramic Capacitors (MLCC) - SMD/SMT";
  digiKeyItem.sku = "1276-1337-1-ND";
  digiKeyItem.vendorMetadata.provider = "digikey";
  digiKeyItem.vendorMetadata.providerProductNumber = "1276-1337-1-ND";
  digiKeyItem.parameters = {{"Capacitance", "0.47uF"}};
  assert(app_actions::mergeTmeMetadata(digiKeyItem, details));
  assert(digiKeyItem.category == "Multilayer Ceramic Capacitors (MLCC) - SMD/SMT");
  assert(digiKeyItem.sku == "1276-1337-1-ND");
  assert(digiKeyItem.productUrl.empty());
  assert(digiKeyItem.parameters.size() == 1);
  assert(digiKeyItem.vendorSources.size() == 1);
  assert(digiKeyItem.vendorSources.front().provider == "tme");
  assert(digiKeyItem.vendorSources.front().providerProductNumber == "0603X474K100CT");
  assert(tmeProductSymbol(digiKeyItem) == "0603X474K100CT");

  // Completeness counts a TME symbol the same way as a DigiKey number.
  InventoryItem bare;
  bare.partName = "Part";
  bare.manufacturer = "Maker";
  bare.category = "Category";
  bare.datasheetUrl = "https://example.invalid/sheet.pdf";
  bare.productUrl = "https://example.invalid/part";
  bare.vendorMetadata.provider = "tme";
  assert(bare.hasMissingMetadata());
  bare.vendorMetadata.providerProductNumber = "0603X474K100CT";
  assert(!bare.hasMissingMetadata());
}

void testTmeItemsAutoPlaceInRacks() {
  // A TME part is racked by the type its category and parameters give.
  InventoryStore store;
  InventatoryRack capacitors;
  capacitors.id = "tme-capacitors";
  capacitors.code = "R2";
  capacitors.componentType = "Capacitors";
  capacitors.rows = 5;
  capacitors.columns = 5;
  store.racks().push_back(capacitors);
  InventatoryRack fuses;
  fuses.id = "tme-fuses";
  fuses.code = "R3";
  fuses.componentType = "Fuses";
  fuses.rows = 5;
  fuses.columns = 5;
  store.racks().push_back(fuses);

  TmeProductDetails capacitor;
  capacitor.vendorMetadata.provider = "tme";
  capacitor.vendorMetadata.providerProductNumber = "0603X474K100CT";
  capacitor.vendorMetadata.manufacturerPartNumber = "0603X474K100CT";
  capacitor.productDescription = "MLCC SMD capacitor 0.47uF";
  capacitor.manufacturerName = "WALSIN";
  capacitor.categoryName = "MLCC SMD capacitors";
  capacitor.parameters = {{"Mounting Type", "SMD"}, {"Capacitance", "0.47uF"},
                          {"Tolerance", "10%"},     {"Operating Voltage", "10V"},
                          {"Dielectric", "X5R"},    {"Package / Case", "0603 (1608 Metric)"}};
  capacitor.packageName = "0603 (1608 Metric)";
  InventoryItem cap;
  cap.id = "tme-cap";
  cap.partName = "Scanned TME Item";
  cap.manufacturer = "Unknown";
  cap.category = "Unsorted";
  cap.quantity = 5;
  cap.location = "Scan Inbox";
  app_actions::mergeTmeMetadata(cap, capacitor);
  store.items().push_back(cap);
  assert(reconcileRackAssignment(store, store.items().back()));
  assert(store.items().back().rackId == capacitors.id);
  assert(!store.items().back().rackSlot.empty());

  TmeProductDetails fuse;
  fuse.vendorMetadata.provider = "tme";
  fuse.vendorMetadata.providerProductNumber = "0ZCM0010FF2G";
  fuse.vendorMetadata.manufacturerPartNumber = "0ZCM0010FF2G";
  fuse.productDescription = "Fuse: PTC polymer; SMD; 100mA; Imax: 40A; 0ZCM; 0603";
  fuse.manufacturerName = "BEL FUSE";
  fuse.categoryName = "SMD Polymer Fuses";
  fuse.parameters = {{"Mounting Type", "SMD"}, {"Current rating", "100mA"}, {"Package / Case", "0603"}};
  fuse.packageName = "0603";
  InventoryItem fusePart;
  fusePart.id = "tme-fuse";
  fusePart.partName = "Scanned TME Item";
  fusePart.manufacturer = "Unknown";
  fusePart.category = "Unsorted";
  fusePart.quantity = 5;
  fusePart.location = "Scan Inbox";
  app_actions::mergeTmeMetadata(fusePart, fuse);
  store.items().push_back(fusePart);
  assert(reconcileRackAssignment(store, store.items().back()));
  assert(store.items().back().rackId == fuses.id);
}

void testTmeScannedPartLabelPlan() {
  // The label prints after the lookup merges the fuse record and places the part.
  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");
  TmeProductDetails fuse;
  fuse.vendorMetadata.provider = "tme";
  fuse.vendorMetadata.providerProductNumber = "0ZCM0010FF2G";
  fuse.vendorMetadata.manufacturerPartNumber = "0ZCM0010FF2G";
  fuse.productDescription = "Fuse: PTC polymer; SMD; 100mA; Imax: 40A; 0ZCM; 0603";
  // The parser keeps the description as the vendor title, as for DigiKey.
  fuse.vendorMetadata.title = fuse.productDescription;
  fuse.manufacturerName = "BEL FUSE";
  fuse.categoryName = "SMD Polymer Fuses";
  fuse.parameters = {{"Type of fuse", "PTC polymer"}, {"Mounting Type", "SMD"}, {"Current rating", "0.1A"},
                     {"Maximum current", "40A"},      {"Max. voltage", "15V"},  {"Power", "0.5W"},
                     {"Package / Case", "0603"}};
  fuse.packageName = "0603";
  InventatoryRack fuses;
  fuses.id = "tme-fuses";
  fuses.code = "R3";
  fuses.componentType = "Fuses";
  fuses.rows = 5;
  fuses.columns = 5;
  InventoryStore store;
  store.racks().push_back(fuses);
  InventoryItem part;
  part.id = "tme-scanned-fuse";
  part.partName = "Scanned TME Item";
  part.manufacturer = "Unknown";
  part.category = "Unsorted";
  part.quantity = 5;
  part.location = "Scan Inbox";
  part.inventatoryId = "Inventatory:TME-0ZCM0010FF2G";
  part.machineCode = "0100";
  store.items().push_back(part);
  assert(service.buildLabelPlan(store.items().back()).categoryHeader == "Unsorted");

  assert(app_actions::mergeTmeMetadata(store.items().back(), fuse));
  assert(reconcileRackAssignment(store, store.items().back()));
  const auto& merged = store.items().back();
  const auto placed = rackLocation(merged, store.racks());
  assert(!placed.empty());
  const auto plan = service.buildLabelPlan(merged, placed);
  assert(plan.categoryHeader == "SMD Polymer Fuses");
  // The part number is the printed name; the description is too long for the label.
  assert(plan.mainValue == "0ZCM0010FF2G");
  assert(!plan.mainIsMeasuredValue);
  assert(plan.manufacturerLine == "BEL FUSE");
  assert(plan.packageLine == "0603");
  assert(plan.inventatoryId == "Inventatory:TME-0ZCM0010FF2G");
  assert(plan.barcodeHint == "0100");
  assert(plan.rackCode == "R3");
  assert(!plan.rackCell.empty());
  // The rating and the limits fill the four tiles, as the DigiKey tiles do for a fuse.
  assert(plan.parameters.size() == 4);
  assert(plan.parameters[0].caption == "RATED CURRENT");
  assert(plan.parameters[0].value == "100mA");
  assert(plan.parameters[1].caption == "MAX VOLTAGE");
  assert(plan.parameters[1].value == "15V");
  assert(plan.parameters[2].caption == "MAX CURRENT");
  assert(plan.parameters[2].value == "40A");
  assert(plan.parameters[3].caption == "POWER");
  assert(plan.parameters[3].value == "500mW");

  // A typed name prints as is; a supplier's description is replaced by the part number.
  InventoryItem connector;
  connector.id = "connector";
  connector.partName = "CONN HEADER 10POS 2.54MM";
  connector.category = "Connectors";
  connector.quantity = 1;
  connector.vendorMetadata.title = "CONN HEADER 10POS 2.54MM";
  connector.vendorMetadata.manufacturerPartNumber = "B10B-PH-K-S";
  assert(service.buildLabelPlan(connector).mainValue == "B10B-PH-K-S");
  connector.partName = "Panel header";
  assert(service.buildLabelPlan(connector).mainValue == "Panel header");
}

// One rack per part type the rack rules place, so each part's rack type matches its class.
InventoryStore parityRacks() {
  InventoryStore store;
  int number = 1;
  for (const auto* type : {"Resistors", "Capacitors", "Inductors", "Diodes", "Indicators", "Timing",
                           "Integrated Circuits", "Transistors", "Connectors", "Fuses"}) {
    InventatoryRack rack;
    rack.id = "parity-rack-" + std::to_string(number);
    rack.code = "R" + std::to_string(number);
    rack.componentType = type;
    rack.rows = 5;
    rack.columns = 5;
    store.racks().push_back(rack);
    ++number;
  }
  return store;
}

std::string parityRackType(const InventoryStore& store, const InventoryItem& item) {
  for (const auto& rack : store.racks()) {
    if (rack.id == item.rackId) return rack.componentType;
  }
  return {};
}

// Case, spacing and the plus-or-minus sign do not change what a label says.
std::string parityText(const std::string& text) {
  std::string out;
  for (size_t index = 0; index < text.size();) {
    if (text.compare(index, 2, "\xC2\xB1") == 0) {
      index += 2;
      continue;
    }
    const auto character = static_cast<unsigned char>(text[index++]);
    if (!isspace(character)) out += static_cast<char>(tolower(character));
  }
  return out;
}

// Letters and digit groups of a package name: "SOT-23-3" is "sot", 23, 3; "SOT23" is "sot", 23.
struct PackageShape {
  std::string letters;
  std::vector<std::string> digits;
};

PackageShape packageShape(const std::string& name) {
  PackageShape shape;
  std::string run;
  for (const unsigned char character : name) {
    if (isdigit(character)) {
      run += static_cast<char>(character);
      continue;
    }
    if (!run.empty()) shape.digits.push_back(run);
    run.clear();
    if (isalpha(character)) shape.letters += static_cast<char>(tolower(character));
  }
  if (!run.empty()) shape.digits.push_back(run);
  return shape;
}

// One outline under two naming systems: the JEDEC name and the maker's name for the same package.
std::string packageAliasKey(const std::string& name) {
  static const std::map<std::string, std::string> aliases = {{"do204al", "do41"}, {"do214ab", "smc"},
                                                             {"do214ac", "sma"},  {"do214aa", "smb"},
                                                             {"micro3", "sot23"}, {"tsot236", "tsot26"}};
  std::string key;
  for (const unsigned char character : name) {
    if (isalnum(character)) key += static_cast<char>(tolower(character));
  }
  const auto alias = aliases.find(key);
  return alias == aliases.end() ? key : alias->second;
}

// Vendors spell one package differently ("SOT23" and "SOT-23-3"). Same family and size numbers
// are the same package; different size numbers are not, unless the alias table joins them.
bool samePackage(const std::string& reference, const std::string& tme) {
  if (parityText(reference) == parityText(tme) || packageAliasKey(reference) == packageAliasKey(tme)) return true;
  const auto first = packageShape(reference);
  const auto second = packageShape(tme);
  if (first.letters.size() < 2 || second.letters.size() < 2 ||
      first.letters.substr(0, 2) != second.letters.substr(0, 2)) {
    return false;
  }
  const auto& smaller = first.digits.size() <= second.digits.size() ? first.digits : second.digits;
  const auto& larger = first.digits.size() <= second.digits.size() ? second.digits : first.digits;
  if (smaller.empty()) return false;
  return all_of(smaller.begin(), smaller.end(),
                [&](const std::string& number) { return find(larger.begin(), larger.end(), number) != larger.end(); });
}

// Base-unit form: "600 mV" and "0.6V" are both "0.6|v". Empty for anything else ("-40 to 85°C").
std::string parityQuantity(const std::string& text) {
  std::string compact;
  for (const unsigned char character : text) {
    if (!isspace(character)) compact += static_cast<char>(character);
  }
  size_t index = 0;
  if (index < compact.size() && (compact[index] == '-' || compact[index] == '+')) ++index;
  const auto numberStart = index;
  while (index < compact.size() && (isdigit(static_cast<unsigned char>(compact[index])) || compact[index] == '.')) {
    ++index;
  }
  if (index == numberStart) return {};
  const double number = std::stod(compact.substr(0, index));
  std::string unit = compact.substr(index);
  double factor = 1.0;
  if (unit.rfind("\xC2\xB5", 0) == 0 || unit.rfind("\xCE\xBC", 0) == 0) {  // micro sign, µ or μ (two bytes each)
    factor = 1e-6;
    unit = unit.substr(2);
  } else {
    static const std::map<char, double> prefixes = {{'p', 1e-12}, {'n', 1e-9}, {'m', 1e-3},
                                                    {'k', 1e3},   {'M', 1e6},  {'G', 1e9}};
    const auto prefix = prefixes.find(unit.empty() ? '\0' : unit[0]);
    const auto unitOnly = [&](const std::string& candidate) {
      static const std::set<std::string> units = {"V", "A", "W", "F", "H", "Hz", "\xCE\xA9", "Ohm", "Ohms", "ohm"};
      return units.count(candidate) != 0;
    };
    if (!unitOnly(unit) && prefix != prefixes.end() && unitOnly(unit.substr(1))) {
      factor = prefix->second;
      unit = unit.substr(1);
    }
  }
  static const std::map<std::string, std::string> baseUnits = {{"V", "v"},          {"A", "a"},     {"W", "w"},
                                                               {"F", "f"},          {"H", "h"},     {"Hz", "hz"},
                                                               {"\xCE\xA9", "ohm"}, {"Ohm", "ohm"}, {"Ohms", "ohm"},
                                                               {"ohm", "ohm"}};
  const auto base = baseUnits.find(unit);
  if (base == baseUnits.end()) return {};
  std::ostringstream value;
  value << std::setprecision(9) << number * factor;
  return value.str() + "|" + base->second;
}

// Values agree if they are the same text, or the same quantity with another prefix or unit.
bool sameParityValue(const std::string& reference, const std::string& tme) {
  if (parityText(reference) == parityText(tme)) return true;
  const auto quantity = parityQuantity(reference);
  return !quantity.empty() && quantity == parityQuantity(tme);
}

void testTmeDigiKeyLabelParity() {
  // Both vendors must give the same label and rack. The DigiKey label is the reference;
  // every field it prints must also appear for TME unless the fixture exempts it.
  std::vector<TmeDigiKeyParityExemption> exemptions;
  const auto parts = readTmeDigiKeyParityFixture(exemptions);
  assert(parts.size() >= 100);

  auto backend = make_unique<MockPrinterBackend>();
  LabelPrinterService service(std::move(backend));
  service.setConfiguredPrinter("ZDesigner LP 2824 Plus (ZPL)");

  std::vector<std::string> mismatches;  // "mpn<TAB>check<TAB>DigiKey<TAB>TME"
  std::map<std::string, std::string> familyOf;  // the DigiKey family of each part, for family-wide exemptions
  for (const auto& part : parts) familyOf[part.mpn] = part.digikey.categoryName;
  const auto compare = [&](const std::string& mpn, const std::string& check, const std::string& reference,
                           const std::string& tme) {
    if (!sameParityValue(reference, tme)) mismatches.push_back(mpn + "\t" + check + "\t" + reference + "\t" + tme);
  };
  for (size_t index = 0; index < parts.size(); ++index) {
    const auto& part = parts[index];
    auto digiKeyItem = parityPlaceholder("Scanned DigiKey Item", "parity-dk-" + std::to_string(index));
    app_actions::mergeDigiKeyMetadata(digiKeyItem, part.digikey);
    // A record that conflicts with the stored value is not merged; report it as a conflict.
    if (const auto conflict = app_actions::tmeRecordConflict(digiKeyItem, part.tme); !conflict.empty()) {
      mismatches.push_back(part.mpn + "\tconflict\t" + conflict + "\tTME record disagrees");
      continue;
    }
    auto tmeItem = parityPlaceholder("Scanned TME Item", "parity-tme-" + std::to_string(index));
    app_actions::mergeTmeMetadata(tmeItem, part.tme);

    auto digiKeyRacks = parityRacks();
    digiKeyRacks.items().push_back(digiKeyItem);
    reconcileRackAssignment(digiKeyRacks, digiKeyRacks.items().back());
    auto tmeRacks = parityRacks();
    tmeRacks.items().push_back(tmeItem);
    reconcileRackAssignment(tmeRacks, tmeRacks.items().back());

    const auto reference = service.buildLabelPlan(digiKeyRacks.items().back());
    const auto tme = service.buildLabelPlan(tmeRacks.items().back());
    compare(part.mpn, "header", reference.categoryHeader, tme.categoryHeader);
    compare(part.mpn, "main", reference.mainValue, tme.mainValue);
    compare(part.mpn, "measured", reference.mainIsMeasuredValue ? "yes" : "no", tme.mainIsMeasuredValue ? "yes" : "no");
    compare(part.mpn, "tolerance", reference.mainTolerance, tme.mainTolerance);
    if (!samePackage(reference.packageLine, tme.packageLine)) {
      mismatches.push_back(part.mpn + "\tpackage\t" + reference.packageLine + "\t" + tme.packageLine);
    }
    // Vendors print one maker in different ways; compare the first word ("Panasonic").
    const auto makerName = [](const std::string& name) {
      std::string word;
      for (const unsigned char character : name.substr(0, name.find(' '))) {
        if (isalnum(character)) word += static_cast<char>(tolower(character));
      }
      return word;
    };
    compare(part.mpn, "manufacturer", makerName(reference.manufacturerLine), makerName(tme.manufacturerLine));
    compare(part.mpn, "rack", parityRackType(digiKeyRacks, digiKeyRacks.items().back()),
            parityRackType(tmeRacks, tmeRacks.items().back()));
    for (const auto& tile : reference.parameters) {
      const auto found = std::find_if(tme.parameters.begin(), tme.parameters.end(),
                                      [&](const LabelParameterTile& candidate) {
                                        return candidate.caption == tile.caption;
                                      });
      compare(part.mpn, "tile:" + tile.caption, tile.value,
              found == tme.parameters.end() ? std::string() : found->value);
    }
  }

  // Each difference must be an exempt check for its part, and each exemption must still apply.
  std::vector<std::string> unexplained;
  std::vector<bool> used(exemptions.size(), false);
  for (const auto& mismatch : mismatches) {
    const auto tab1 = mismatch.find('\t');
    const auto tab2 = mismatch.find('\t', tab1 + 1);
    const auto mpn = mismatch.substr(0, tab1);
    const auto check = mismatch.substr(tab1 + 1, tab2 - tab1 - 1);
    bool exempt = false;
    const auto& family = familyOf.at(mpn);
    for (size_t index = 0; index < exemptions.size(); ++index) {
      // "family:<name>" exempts a check for a whole DigiKey family; "*" exempts it for all parts.
      const auto& scope = exemptions[index].mpn;
      const bool applies = scope == "*" || scope == mpn ||
                           (scope.rfind("family:", 0) == 0 && scope.substr(7) == family);
      if (applies && exemptions[index].check == check) {
        used[index] = true;
        exempt = true;
      }
    }
    if (!exempt) unexplained.push_back(mismatch);
  }
  for (const auto& line : unexplained) std::cerr << "PARITY " << line << "\n";
  for (size_t index = 0; index < exemptions.size(); ++index) {
    if (!used[index]) {
      std::cerr << "STALE EXEMPTION " << exemptions[index].mpn << " " << exemptions[index].check << "\n";
    }
  }
  assert(unexplained.empty());
  assert(std::all_of(used.begin(), used.end(), [](bool value) { return value; }));
}

void testTmeVocabularyMapsKinds() {
  // A TME parameter that names the device becomes the matching DigiKey parameter.
  const string discrete = "Discrete Semiconductor Products";
  const auto nChannel = tmeParameters("Type of transistor", "N-MOSFET", discrete);
  assert(nChannel.size() == 1);
  assert(nChannel[0].name == "FET Type");
  assert(nChannel[0].value == "N-Channel");
  const auto pChannel = tmeParameters("Type of transistor", "P-MOSFET", discrete);
  assert(pChannel.size() == 1);
  assert(pChannel[0].name == "FET Type");
  assert(pChannel[0].value == "P-Channel");
  const auto pnp = tmeParameters("Type of transistor", "PNP", discrete);
  assert(pnp.size() == 1);
  assert(pnp[0].name == "Transistor Type");
  assert(pnp[0].value == "PNP");
  const auto schottky = tmeParameters("Type of diode", "Schottky rectifying", discrete);
  assert(schottky.size() == 2);
  assert(schottky[0].name == "Diode Type");
  assert(schottky[1].name == "Technology");
  assert(schottky[1].value == "Schottky");
  const auto universal = tmeParameters("Type of diode", "universal", discrete);
  assert(universal.size() == 2);
  assert(universal[1].value == "Standard");
  const auto tvs = tmeParameters("Type of diode", "TVS", "Circuit Protection");
  assert(tvs.size() == 1);
  assert(tvs[0].value == "TVS");
  const auto rectifier = tmeParameters("Diode Type", "rectifying", discrete);
  assert(rectifier.size() == 2);
  assert(rectifier[1].name == "Technology");
  assert(rectifier[1].value == "Standard");
  // A composite memory field gives the program memory and the RAM, as DigiKey's records do.
  const auto memory = tmeParameters("Memory", "1kB EEPROM, 2kB SRAM, 32kB FLASH", "Integrated Circuits (ICs)");
  const auto figure = [&](const string& name) {
    for (const auto& parameter : memory) {
      if (parameter.name == name) return parameter.value;
    }
    return string();
  };
  assert(memory.size() == 3);
  assert(figure("Program Memory Size") == "32kB");
  assert(figure("RAM Size") == "2kB");
  assert(figure("EEPROM Size") == "1kB");
  assert(tmeParameters("Kind of core", "8-bit", "Integrated Circuits (ICs)")[0].name == "Core Size");
  // An LED's operating voltage is its forward voltage; a diode type of LED adds nothing.
  assert(tmeParameterName("Operating voltage", "Optoelectronics") == "Voltage - Forward (Vf) (Typ)");
  assert(tmeParameterName("Operating voltage", "Integrated Circuits (ICs)") == "Operating Voltage");
  assert(tmeParameters("Diode Type", "LED", "Optoelectronics").empty());

  // Ranges and the direct-current qualifier are written as DigiKey writes them.
  assert(tmeParameterValue("-40...85°C") == "-40 to 85°C");
  assert(tmeParameterValue("16V DC") == "16V");
  assert(tmeParameterValue("AC/DC") == "AC/DC");
  assert(tmeParameterName("Max. off-state voltage", "Circuit Protection") == "Voltage - Reverse Standoff (Typ)");
  assert(tmeParameterName("Max. off-state voltage", discrete) == "Voltage - DC Reverse (Vr) (Max)");
  assert(tmeParameterName("Type of integrated circuit", "Integrated Circuits (ICs)") == "Function");
  assert(tmeParameterName("Something TME-only", discrete) == "Something TME-only");

  // Categories map to DigiKey families by whole word: "handled" is not an LED.
  assert(tmeCategoryFamily("SMD resistors") == "Resistors");
  assert(tmeCategoryFamily("THT electrolytic capacitors") == "Capacitors");
  assert(tmeCategoryFamily("Bidirectional TVS SMD diodes") == "Circuit Protection");
  assert(tmeCategoryFamily("SMD Schottky diodes") == "Discrete Semiconductor Products");
  assert(tmeCategoryFamily("LDO fixed voltage regulators") == "Integrated Circuits (ICs)");
  assert(tmeCategoryFamily("Microswitches TACT") == "Switches");
  assert(tmeCategoryFamily("Ferrite - beads") == "Filters");
  assert(tmeCategoryFamily("SMD colour LEDs") == "Optoelectronics");
  assert(tmeCategoryFamily("Handled widgets") == "");
  assert(tmeCategoryFamily("Unknown gadgets") == "");
}

void testTmeRecordConflictGuard() {
  // A TME record for another value of the same part number is not merged into the stored part.
  InventoryItem stored;
  stored.parameters = {{"Resistance", u8"4.7MΩ"}};
  TmeProductDetails other;
  other.parameters = {{"Resistance", u8"4.7Ω"}};
  assert(app_actions::tmeRecordConflict(stored, other) == "Resistance");
  TmeProductDetails same;
  same.parameters = {{"Resistance", u8"4.7 MΩ"}};
  assert(app_actions::tmeRecordConflict(stored, same).empty());
  // Values that differ only in notation agree; a missing value has nothing to compare.
  InventoryItem capacitor;
  capacitor.parameters = {{"Capacitance", u8"100nF"}};
  TmeProductDetails microfarads;
  microfarads.parameters = {{"Capacitance", u8"0.1µF"}};
  assert(app_actions::tmeRecordConflict(capacitor, microfarads).empty());
  InventoryItem blank;
  assert(app_actions::tmeRecordConflict(blank, other).empty());
}

void testTmeRackAndHeaderIgnoreSpecifications() {
  // A spec list does not set the part type: "controlled parameter" is not an LED, and an MCU's
  // bus list does not make it a transceiver.
  InventoryStore store = parityRacks();
  InventoryItem sensor;
  sensor.id = "tme-sensor";
  sensor.partName = "Sensor: temperature and humidity; OUT: I2C";
  sensor.category = "Sensors, Transducers";
  sensor.quantity = 1;
  sensor.parameters = {{"Controlled parameter", "humidity, pressure, temperature"}, {"Output configuration", "I2C"}};
  store.items().push_back(sensor);
  reconcileRackAssignment(store, store.items().back());
  assert(store.items().back().rackId.empty());

  InventoryItem microcontroller;
  microcontroller.id = "tme-mcu";
  microcontroller.partName = "IC: STM32 ARM microcontroller; 72MHz; LQFP48";
  microcontroller.category = "Integrated Circuits (ICs)";
  microcontroller.quantity = 1;
  microcontroller.parameters = {{"Function", "STM32 ARM microcontroller"}, {"Interface", "CAN, I2C, SPI, USART, USB"}};
  assert(partShortDescription(microcontroller) != "Transceiver");

  // A transceiver names one bus; an LED stays an indicator even if TME lists a diode type.
  InventoryItem transceiver;
  transceiver.id = "tme-transceiver";
  transceiver.partName = "IC: CAN transceiver";
  transceiver.category = "Integrated Circuits (ICs)";
  transceiver.quantity = 1;
  transceiver.parameters = {{"Function", "CAN transceiver"}, {"Interface", "CAN"}};
  assert(partShortDescription(transceiver) == "Transceiver");

  InventoryStore leds = parityRacks();
  InventoryItem led;
  led.id = "tme-led";
  led.partName = "LED; green; SMD; 0805";
  led.category = "Optoelectronics";
  led.quantity = 1;
  led.parameters = {{"Diode Type", "LED"}, {"Mounting Type", "SMD"}, {"Package / Case", "0805 (2012 Metric)"}};
  leds.items().push_back(led);
  reconcileRackAssignment(leds, leds.items().back());
  assert(parityRackType(leds, leds.items().back()) == "Indicators");
}

void testTmeSearchTokens() {
  // tme: finds a part by TME symbol, as the selected source or a record beside a DigiKey part.
  InventoryItem tmeBound;
  tmeBound.id = "tme-bound";
  tmeBound.partName = "Fuse";
  tmeBound.quantity = 1;
  tmeBound.vendorMetadata.provider = "tme";
  tmeBound.vendorMetadata.providerProductNumber = "0ZCM0010FF2G";
  InventoryItem digiKeyBound;
  digiKeyBound.id = "digikey-bound";
  digiKeyBound.partName = "Capacitor";
  digiKeyBound.quantity = 1;
  digiKeyBound.digikeyPartNumber = "1292-1646-1-ND";
  digiKeyBound.vendorMetadata.provider = "digikey";
  digiKeyBound.vendorMetadata.providerProductNumber = "1292-1646-1-ND";
  VendorProductMetadata tmeRecord;
  tmeRecord.provider = "tme";
  tmeRecord.providerProductNumber = "0603X474K100CT";
  digiKeyBound.vendorSources.push_back(tmeRecord);
  InventoryItem plain;
  plain.id = "plain";
  plain.partName = "Resistor";
  plain.quantity = 1;
  const vector<InventoryItem> items = {tmeBound, digiKeyBound, plain};
  const vector<InventatoryRack> racks;
  const auto idsFor = [&](const char* query) {
    vector<string> ids;
    for (size_t index : filterItems(items, query, racks, 5)) ids.push_back(items[index].id);
    return ids;
  };
  assert(idsFor("tme:0ZCM0010FF2G") == vector<string>{"tme-bound"});
  assert(idsFor("tme:0603X474K100CT") == vector<string>{"digikey-bound"});
  // A partial symbol matches as it does for the other field tokens, such as sku:.
  assert(idsFor("tme:0603X474K100C") == vector<string>{"digikey-bound"});
  assert(idsFor("tme:0603X474K100CX") == vector<string>{});
  // Plain text search reaches the TME record beside a DigiKey part as well.
  assert(idsFor("0603X474K100CT") == vector<string>{"digikey-bound"});
}

void testTmeSettingsPersistOptionalKeys() {
  // Storefront keys are optional: a file written with defaults has none, and still loads.
  const auto path = testTempRoot() / "inventatory-tme-settings-test.conf";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  const auto readText = [](const filesystem::path& file) {
    ifstream input(file);
    return string((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
  };

  const AppSettings defaults;
  assert(saveAppSettings(path, defaults));
  assert(readText(path).find("tme_") == string::npos);
  AppSettings loaded;
  assert(loadAppSettings(path, loaded));
  assert(loaded.tmeCountry == "PL");
  assert(loaded.tmeLanguage == "EN");
  assert(loaded.tmeCurrency == "EUR");

  AppSettings changed = defaults;
  changed.tmeCountry = "DE";
  assert(saveAppSettings(path, changed));
  assert(readText(path).find("tme_country=\"DE\"") != string::npos);
  assert(readText(path).find("tme_language") == string::npos);
  assert(loadAppSettings(path, loaded));
  assert(loaded.tmeCountry == "DE");
  assert(loaded.tmeLanguage == "EN");

  // A repeated TME key is refused, as a repeated symbol_standard is.
  {
    ofstream append(path, ios::app);
    append << "tme_country=\"US\"\n";
  }
  AppSettings repeated;
  assert(!loadAppSettings(path, repeated));
  filesystem::remove(path, cleanupError);
}

}  // namespace

void inventatory_test::registerTmeTests(TestList& tests) {
  tests.add("tme", "TmeEncodingPrimitives", testTmeEncodingPrimitives);
  tests.add("tme", "TmeResponseParsing", testTmeResponseParsing);
  tests.add("tme", "TmeHttpErrorIsNotAnAnswer", testTmeHttpErrorIsNotAnAnswer);
  tests.add("tme", "TmeLookupIdentityRules", testTmeLookupIdentityRules);
  tests.add("tme", "TmeMergeKeepsSelectedIdentity", testTmeMergeKeepsSelectedIdentity);
  tests.add("tme", "TmeLabelScan", testTmeLabelScan);
  tests.add("tme", "TmeSourceChangeIsRecorded", testTmeSourceChangeIsRecorded);
  tests.add("tme", "TmeItemsAutoPlaceInRacks", testTmeItemsAutoPlaceInRacks);
  tests.add("tme", "TmeScannedPartLabelPlan", testTmeScannedPartLabelPlan);
  tests.add("tme", "TmeDigiKeyLabelParity", testTmeDigiKeyLabelParity);
  tests.add("tme", "TmeVocabularyMapsKinds", testTmeVocabularyMapsKinds);
  tests.add("tme", "TmeRecordConflictGuard", testTmeRecordConflictGuard);
  tests.add("tme", "TmeRackAndHeaderIgnoreSpecifications", testTmeRackAndHeaderIgnoreSpecifications);
  tests.add("tme", "TmeSearchTokens", testTmeSearchTokens);
  tests.add("tme", "TmeDetailParsing", testTmeDetailParsing);
  tests.add("tme", "TmeOfferParsing", testTmeOfferParsing);
  tests.add("tme", "TmeMergeFillsEnrichment", testTmeMergeFillsEnrichment);
  tests.add("tme", "TmeSettingsPersistOptionalKeys", testTmeSettingsPersistOptionalKeys);
}
