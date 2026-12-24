// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "import/kicad/KicadBom.h"

#include <string>

namespace inventatory {

using std::string;

// Parses an Altium Designer BOM report saved as CSV, finding columns by header name. Rows need a Designator
// and a value (Comment, or Description). Ambiguous input is refused with `ok = false`. BomImport.h selects
// this parser.
KicadBomFile parseAltiumBomText(const string& text, const string& projectName);

}  // namespace inventatory
