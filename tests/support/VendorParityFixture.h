// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The same parts as TME and DigiKey describe them, from fixtures/tme-digikey-parity.tsv.
#pragma once

#include "core/inventory/Inventory.h"
#include "platform/digikey/DigiKeyApi.h"
#include "platform/tme/TmeApi.h"

#include <string>
#include <vector>

namespace inventatory_test {

// One part as both vendors list it, read from tests/fixtures/tme-digikey-parity.tsv.
struct TmeDigiKeyParityPart {
  std::string mpn;
  inventatory::TmeProductDetails tme;
  inventatory::DigiKeyProductDetails digikey;
};

// A check that TME cannot meet for a part, with the reason it is accepted.
struct TmeDigiKeyParityExemption {
  std::string mpn;
  std::string check;
  std::string reason;
};

std::vector<TmeDigiKeyParityPart> readTmeDigiKeyParityFixture(std::vector<TmeDigiKeyParityExemption>& exemptions);

// A new stock item as a scan leaves it, before its supplier lookup merges the details.
inventatory::InventoryItem parityPlaceholder(const std::string& partName, const std::string& id);

}  // namespace inventatory_test
