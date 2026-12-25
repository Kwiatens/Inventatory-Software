// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Parts lists and lines used by the tests of more than one area.
#pragma once

#include "core/bom/BomMatch.h"
#include "import/kicad/KicadBom.h"

#include <string>
#include <vector>

namespace inventatory_test {

// Trimmed KiCad grouped export: semicolons, a non-orderable REF** row, and an unescaped inch mark.
extern const std::string kicadBom;

// A BOM line as the importers make it, for matching tests.
inventatory::BomLine bomTestLine(const std::string& designation, const std::string& footprint, int quantity,
                                 const std::string& supplier = "", const std::string& supplierPart = "",
                                 const std::string& manufacturerPart = "");

inventatory::KicadBomFile bomTestFile(const std::vector<inventatory::BomLine>& lines);

inventatory::BomLine syntheticBomLine(const std::string& designation, const std::string& footprint, int quantity = 1);

}  // namespace inventatory_test
