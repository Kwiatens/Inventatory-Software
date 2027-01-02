// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The ratings a part is bought by besides its value and package: voltage, tolerance and dielectric.

#pragma once

#include "core/inventory/Inventory.h"
#include "import/kicad/KicadBom.h"

#include <optional>
#include <string>
#include <vector>

namespace inventatory {

using std::optional;
using std::string;
using std::vector;

struct PartRatings {
  optional<double> volts;      // rated voltage
  optional<double> tolerance;  // in percent
  string dielectric;           // "X7R" or "C0G"; empty when none is stated
};

struct RatedValue {
  string value;
  PartRatings ratings;
};
// "22uF 10V" is the value "22uF" rated 10 V. A text with no value left beside its ratings, such as "LM7805 5V",
// stays whole and has none.
RatedValue splitRatings(const string& text);

// The words of a designation or description. "4,7k" and "1/4W" stay whole, and "16 V" is one word.
vector<string> ratingWords(string text);
// Every rating the words of a text state, whatever else it says.
PartRatings ratingsIn(const string& text);

// From the designation and from the line's own rating columns.
PartRatings bomLineRatings(const BomLine& line);
// From the part's parameters, or else read out of its name. Notes are free text, "for the 50V rail".
PartRatings itemRatings(const InventoryItem& item);
// Where `kept` states a voltage or a dielectric, drops the other names for it from `parameters`, which could
// otherwise be the one that is read.
void keepRatingNames(const vector<Parameter>& kept, vector<Parameter>& parameters);

// What stands between a part and the line's ratings. Only a lower voltage rules the part out.
enum class RatingFit { Fits, VoltageTooLow, VoltageUnknown, WorseTolerance, OtherDielectric };
RatingFit compareRatings(const PartRatings& asked, const PartRatings& part);

}  // namespace inventatory
