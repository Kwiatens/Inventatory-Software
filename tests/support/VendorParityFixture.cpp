// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "support/VendorParityFixture.h"

#include "support/TestSupport.h"

using namespace std;

namespace inventatory_test {

using namespace inventatory;

std::vector<TmeDigiKeyParityPart> readTmeDigiKeyParityFixture(std::vector<TmeDigiKeyParityExemption>& exemptions) {
  const auto path = filesystem::path(Inventatory_TEST_SOURCE_DIR) / "tests" / "fixtures" / "tme-digikey-parity.tsv";
  std::ifstream input(path);
  assert(input.good());
  std::vector<TmeDigiKeyParityPart> parts;
  std::string line;
  while (std::getline(input, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::vector<std::string> fields;
    std::string field;
    std::istringstream stream(line);
    while (std::getline(stream, field, '\t')) fields.push_back(field);
    const auto value = [&](size_t index) { return index < fields.size() ? fields[index] : std::string(); };
    const auto key = value(0);
    if (key == "exempt") {
      exemptions.push_back({value(1), value(2), value(3)});
      continue;
    }
    if (key == "part") {
      parts.push_back({value(1), {}, {}});
      continue;
    }
    assert(!parts.empty());
    auto& part = parts.back();
    auto& tme = part.tme;
    auto& dk = part.digikey;
    if (key == "tme.symbol") {
      tme.vendorMetadata.provider = "tme";
      tme.vendorMetadata.providerProductNumber = value(1);
    } else if (key == "tme.mpn") {
      if (tme.manufacturerPartNumbers.empty()) tme.vendorMetadata.manufacturerPartNumber = value(1);
      tme.manufacturerPartNumbers.push_back(value(1));
    } else if (key == "tme.manufacturer") {
      tme.manufacturerName = value(1);
    } else if (key == "tme.description") {
      tme.productDescription = value(1);
      tme.vendorMetadata.title = value(1);
    } else if (key == "tme.category") {
      tme.categoryName = value(1);
    } else if (key == "tme.categoryId") {
      tme.vendorMetadata.categoryId = value(1);
    } else if (key == "tme.package") {
      tme.packageName = value(1);
    } else if (key == "tme.datasheet") {
      tme.datasheetUrl = value(1);
    } else if (key == "tme.url") {
      tme.productUrl = value(1);
      tme.vendorMetadata.productUrl = value(1);
    } else if (key == "tme.quantity") {
      tme.quantityAvailable = value(1);
    } else if (key == "tme.price") {
      tme.unitPrice = value(1);
    } else if (key == "tme.status") {
      tme.productStatus = value(1);
    } else if (key == "tme.orderable") {
      tme.orderable = value(1) == "1";
    } else if (key == "tme.param") {
      tme.parameters.push_back({value(1), value(2)});
    } else if (key == "dk.mpn") {
      dk.manufacturerPartNumber = value(1);
      dk.vendorMetadata.provider = "digikey";
      dk.vendorMetadata.manufacturerPartNumber = value(1);
    } else if (key == "dk.manufacturer") {
      dk.manufacturerName = value(1);
    } else if (key == "dk.category") {
      dk.categoryName = value(1);
    } else if (key == "dk.categoryId") {
      dk.vendorMetadata.categoryId = value(1);
    } else if (key == "dk.description") {
      dk.productDescription = value(1);
      dk.vendorMetadata.title = value(1);
    } else if (key == "dk.package") {
      dk.packageName = value(1);
    } else if (key == "dk.datasheet") {
      dk.datasheetUrl = value(1);
    } else if (key == "dk.url") {
      dk.productUrl = value(1);
      dk.vendorMetadata.productUrl = value(1);
    } else if (key == "dk.quantity") {
      dk.quantityAvailable = value(1);
    } else if (key == "dk.price") {
      dk.unitPrice = value(1);
    } else if (key == "dk.status") {
      dk.productStatus = value(1);
    } else if (key == "dk.digikeyNumber") {
      dk.lookupKey = value(1);
      dk.vendorMetadata.providerProductNumber = value(1);
    } else if (key == "dk.param") {
      dk.parameters.push_back({value(1), value(2)});
    }
  }
  return parts;
}

InventoryItem parityPlaceholder(const std::string& partName, const std::string& id) {
  InventoryItem item;
  item.id = id;
  item.partName = partName;
  item.manufacturer = "Unknown";
  item.category = "Unsorted";
  item.quantity = 1;
  item.location = "Scan Inbox";
  item.inventatoryId = "Inventatory:" + id;
  item.machineCode = "0001";
  return item;
}

}  // namespace inventatory_test
