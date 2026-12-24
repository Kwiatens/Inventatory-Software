// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "support/BomFixtures.h"

using namespace std;

namespace inventatory_test {

using namespace inventatory;

const string kicadBom =
    "\"Id\";\"Designator\";\"Footprint\";\"Quantity\";\"Designation\";\"Supplier and ref\";\n"
    "1;\"C1, C15, C16, C22, C23, C25\";\"C_0603_1608Metric\";6;\"1uF\";;;\n"
    "2;\"C2, C4\";\"C_0603_1608Metric\";2;\"100nF\";;;\n"
    "3;\"C9\";\"C_0603_1608Metric\";1;\"0.01uF\";;;\n"
    "4;\"C19, C30\";\"CP_Radial_D5.0mm_P2.50mm\";2;\"100uF\";;;\n"
    "5;\"R1\";\"R_0603_1608Metric\";1;\"10K\";;;\n"
    "6;\"REF**, REF**, REF**, REF**\";\"TestPoint_Bridge_Pitch2.0mm_Drill0.7mm\";4;"
    "\"TestPoint_Bridge_Pitch2.0mm_Drill0.7mm\";;;\n"
    "7;\"U2\";\"JST_PH_B8B-PH-K_1x08_P2.00mm_Vertical\";1;\"2.13\" ePaper\";;;\n"
    "8;\"U3\";\"ESP32-S3-WROOM-1\";1;\"ESP32-S3-WROOM-1\";;;\n";

BomLine bomTestLine(const string& designation, const string& footprint, int quantity, const string& supplier,
                    const string& supplierPart, const string& manufacturerPart) {
  BomLine line;
  line.designators = {"U1"};
  line.designation = designation;
  line.footprint = footprint;
  line.quantityPerBoard = quantity;
  line.supplier = supplier;
  line.supplierPartNumber = supplierPart;
  line.manufacturerPartNumber = manufacturerPart;
  return line;
}

KicadBomFile bomTestFile(const vector<BomLine>& lines) {
  KicadBomFile bom;
  bom.ok = true;
  bom.lines = lines;
  return bom;
}

BomLine syntheticBomLine(const string& designation, const string& footprint, int quantity) {
  BomLine line;
  line.designation = designation;
  line.footprint = footprint;
  line.quantityPerBoard = quantity;
  return line;
}

}  // namespace inventatory_test
