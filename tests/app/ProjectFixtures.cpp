// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "support/TestSupport.h"
#include "app/ProjectFixtures.h"
#include "support/InventoryFixtures.h"
#include "app/StandIns.h"

#include "core/bom/BomMatch.h"
#include "core/bom/BomProjectProgress.h"
#include "core/inventory/VendorProvider.h"
#include "core/vendor/VendorOfferStore.h"
#include "import/bom/BomImport.h"

using namespace inventatory;
using namespace std;

namespace inventatory_test {

const string kPartsList =
    "\"Id\";\"Designator\";\"Footprint\";\"Quantity\";\"Designation\";\"Supplier and ref\";\n"
    "1;\"R1, R2, R3\";\"R_0603_1608Metric\";3;\"10K\";;;\n"
    "2;\"C1, C2\";\"C_0603_1608Metric\";2;\"100nF\";;;\n";

string lineKey(const string& value) {
  for (const auto& line : parseBomText(kPartsList, "psu").lines) {
    if (line.designation == value) return bomLineKey(line);
  }
  assert(false && "no such line");
  return {};
}

Project::Project() {
  saved.id = saved.name = "psu";
  saved.createdAt = 1700000000;
  saved.bomText = kPartsList;
}

void Project::choose(const AppFolder& folder, const string& value, const string& part, uint64_t minimum,
                     uint64_t inStore) {
  saved.enrichment[lineKey(value)] = encodeBomChoice(part, true, kVendorProviderDigiKey);
  VendorOffer offer;
  offer.provider = kVendorProviderDigiKey;
  offer.sku = part + "-ND";
  offer.manufacturer = "Acme";
  offer.manufacturerPartNumber = part;
  offer.productUrl = "https://www.digikey.com/en/products/detail/" + part;
  offer.currency = "EUR";
  offer.breaks = {{1, 10000}};
  offer.stock = inStore;
  offer.minimumOrder = minimum;
  assert(saveVendorOffers(vendorOfferDatabasePath(folder.data()), offer.provider, part, {offer}));
}

void Project::order(const string& value, const string& part, uint64_t quantity) {
  saved.enrichment[bomOrderKey(lineKey(value))] = encodeBomOrder({kVendorProviderDigiKey, part, quantity, 1700000000});
}

void Project::confirm(const AppFolder& folder, const string& value, const string& itemId) {
  const auto store = folder.load();
  saved.overrides[lineKey(value)] = encodeBomConfirmation({itemId, bomItemFingerprint(*store.findById(itemId))});
}

void Project::save(const AppFolder& folder) const { assert(saveBomProjects(folder.database(), {saved}, {saved.id})); }

vector<BomProject> projectsOnDisk(const AppFolder& folder) {
  vector<BomProject> projects;
  assert(loadBomProjects(folder.database(), projects));
  return projects;
}

optional<uint64_t> orderOnDisk(const AppFolder& folder, const string& value) {
  const auto projects = projectsOnDisk(folder);
  const auto order = bomLineOrder(projects.front().enrichment, lineKey(value));
  return order.has_value() ? optional<uint64_t>(order->quantity) : nullopt;
}

InventoryItem stockPart(const string& id, const string& name, int quantity, const string& part) {
  auto item = mergeTestItem(id, name, quantity);
  item.vendorMetadata.provider = "digikey";
  item.vendorMetadata.manufacturerPartNumber = part;
  return item;
}

void openFirstProject(AppDriver& app) {
  app.press("3");
  app.press(KeyType::Escape, 2);  // from any page of a project back to the list
  app.press(KeyType::Up, 10);
  app.press(KeyType::Enter);
}

void openStep(AppDriver& app, Step step) {
  openFirstProject(app);
  if (step == Step::Choose) app.press(KeyType::Enter);
  if (step == Step::Order) app.press("o");
  if (step == Step::Receive) app.press("r");
}

void walkToTheEndOfTheBuild(AppDriver& app) {
  openFirstProject(app);
  app.press("c");
  for (int stop = 0; stop < 10 && !app.shows("out of your stock?"); ++stop) app.press(KeyType::Enter);
}

string capacitorsAtDigiKey(const vector<string>& numbers) {
  string products;
  for (const auto& number : numbers) {
    products += (products.empty() ? "" : ",") +
                string(R"j({"Description":{"ProductDescription":"CAP 0.1UF 0603"},"Manufacturer":{"Name":"Maker"},
      "ManufacturerProductNumber":")j") +
                number + R"j(","ProductStatus":{"Status":"Active"},"QuantityAvailable":500,
      "Parameters":[{"ParameterText":"Capacitance","ValueText":"0.1 uF"},
      {"ParameterText":"Package / Case","ValueText":"0603 (1608 Metric)"}],"ProductVariations":[
      {"DigiKeyProductNumber":")j" +
                number + R"j(-ND","PackageType":{"Name":"Cut Tape (CT)"},"MinimumOrderQuantity":1,
      "QuantityAvailableforPackageType":500,"StandardPricing":[{"BreakQuantity":1,"UnitPrice":0.09}],"MarketPlace":false}]})j";
  }
  return R"({"SearchLocaleUsed":{"Currency":"EUR"},"ExactMatches":[],"Products":[)" + products + "]}";
}

void setUpDigiKey() {
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.digiKeyClientId = "my-id";
  assert(saveAppSettings(appSettingsPath(), settings));
  keyring().secrets["digikey-client-secret"] = "my-secret";
}

}  // namespace inventatory_test
