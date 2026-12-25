// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// DigiKey search.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/TestRegistry.h"

#include "core/bom/BomVendorMatch.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/digikey/DigiKeyApiPrivate.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// Shaped like a v4 keyword search answer: products repeat in ExactMatches, marketplace listings have no offers.
void testDigiKeySearchProducts() {
  using namespace digikey_detail;
  const string product =
      R"j({"Description":{"ProductDescription":"RES 19.1K OHM 1% 1/10W 0603"},"Manufacturer":{"Id":1,"Name":"Synthetic"},)j"
      R"j("ManufacturerProductNumber":"SYN-19K1","ProductStatus":{"Status":"Active"},"QuantityAvailable":5560,)j"
      R"j("Category":{"Name":"Resistors"},"Parameters":[{"ParameterText":"Resistance","ValueText":"19.1 kOhms"},)j"
      R"j({"ParameterText":"Package / Case","ValueText":"0603 (1608 Metric)"}],"ProductVariations":[)j"
      R"j({"DigiKeyProductNumber":"SYN-19K1-CT-ND","PackageType":{"Name":"Cut Tape (CT)"},)j"
      R"j("StandardPricing":[{"BreakQuantity":1,"UnitPrice":0.09}],"MarketPlace":false,)j"
      R"j("QuantityAvailableforPackageType":5560,"MinimumOrderQuantity":1,"StandardPackage":1}]})j";
  const string market =
      R"j({"Manufacturer":{"Name":"Reseller"},"ManufacturerProductNumber":"SYN-19K1-M","ProductStatus":{"Status":"Active"},)j"
      R"j("ProductVariations":[{"DigiKeyProductNumber":"M-ND","PackageType":{"Name":"Bulk"},)j"
      R"j("StandardPricing":[{"BreakQuantity":1,"UnitPrice":0.01}],"MarketPlace":true}]})j";
  string error;
  const auto root = parseJson(R"j({"SearchLocaleUsed":{"Currency":"EUR"},"ExactMatches":[)j" + product +
                                  R"j(],"Products":[)j" + product + "," + market + "]}",
                              &error);
  assert(root.has_value());
  const auto products = parseSearchProducts(*root);
  assert(products.size() == 2);
  const auto candidate = digiKeyCandidate(products[0]);
  assert(candidate.manufacturerPartNumber == "SYN-19K1");
  assert(candidate.stock == 5560ULL);
  assert(vendorParameter(candidate, "Resistance") == "19.1 kOhms");
  assert(candidate.offers.size() == 1);
  assert(candidate.offers[0].currency == "EUR");
  assert(candidate.offers[0].sku == "SYN-19K1-CT-ND");
  assert(vendorCandidateCost(candidate, 10)->totalMicros == 900000);
  // Another seller's listing has no offer, so matching never prefers it.
  assert(digiKeyCandidate(products[1]).offers.empty());
  assert(!vendorCandidateCost(digiKeyCandidate(products[1]), 1));
}

}  // namespace

void inventatory_test::registerDigiKeyTests(TestList& tests) {
  tests.add("digikey", "DigiKeySearchProducts", testDigiKeySearchProducts);
}
