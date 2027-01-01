// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/racks/SlotFit.h"

#include "core/parts/DecimalParse.h"
#include "core/text/AsciiText.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

namespace inventatory {

using namespace std;

namespace {

// The 5 ml tube of the printed rack, inside. The height is what is left below the cap.
constexpr double kTubeDiameter = 11.0;
constexpr double kTubeHeight = 30.0;
// Loose pieces leave this much of the room to air.
constexpr double kFilled = 0.55;

struct Case {
  const char* name;
  double length;
  double width;
  double height;
  double loose;  // height for the count, when legs make it more than half empty. 0 means the same
};

// Sizes by the name of the case, legs and pins included.
constexpr Case kCases[] = {
    {"01005", 0.4, 0.2, 0.2, 0},
    {"0201", 0.6, 0.3, 0.3, 0},
    {"0402", 1.0, 0.5, 0.35, 0},
    {"0603", 1.6, 0.8, 0.47, 0},
    {"0805", 2.0, 1.25, 0.5, 0},
    {"1206", 3.2, 1.6, 0.6, 0},
    {"1210", 3.2, 2.5, 0.6, 0},
    {"1812", 4.5, 3.2, 0.8, 0},
    {"2010", 5.0, 2.5, 0.6, 0},
    {"2512", 6.4, 3.2, 0.6, 0},
    {"sod-123", 3.7, 1.6, 1.2, 0},
    {"sod-323", 2.5, 1.25, 1.0, 0},
    {"sot-23", 2.9, 2.4, 1.1, 0},
    {"sot-323", 2.1, 2.0, 1.0, 0},
    {"sot-223", 6.5, 7.0, 1.7, 0},
    {"soic-8", 4.9, 6.0, 1.75, 0},
    {"soic-14", 8.7, 6.0, 1.75, 0},
    {"soic-16", 9.9, 6.0, 1.75, 0},
    {"to-92", 4.8, 3.8, 17.5, 11.2},
    {"dip-8", 9.8, 7.9, 7.0, 6.7},
    {"dip-14", 19.3, 7.9, 7.0, 6.7},
    {"dip-16", 19.3, 7.9, 7.0, 6.7},
    {"dip-28", 35.0, 7.9, 7.0, 6.7},
    // A TO-220 is as wide as the tube, so only a real try can say. A TO-247 is clearly too big.
    {"to-247", 40.0, 15.9, 5.0, 0},
};

// The value of the first parameter with one of these names.
string parameterText(const InventoryItem& item, initializer_list<const char*> names) {
  for (const char* name : names) {
    for (const auto& parameter : item.parameters) {
      if (toLower(trim(parameter.name)) == name && !trim(parameter.value).empty())
        return toLower(trim(parameter.value));
    }
  }
  return {};
}

// Every number written in front of "mm", as in `0.063" L x 0.031" W (1.60mm x 0.80mm)`.
vector<double> millimetres(const string& text) {
  vector<double> values;
  for (auto at = text.find("mm"); at != string::npos; at = text.find("mm", at + 2)) {
    auto from = at;
    while (from > 0 && (isdigit(static_cast<unsigned char>(text[from - 1])) != 0 || text[from - 1] == '.')) --from;
    double value = 0;
    if (parseClassicDecimal(text.substr(from, at - from), value) && value > 0) values.push_back(value);
  }
  return values;
}

// The box a store gives for a part that sits flat on the board. Legs are not in it, so a part with legs has none.
optional<PartSize> statedSize(const InventoryItem& item) {
  const auto mounting = parameterText(item, {"mounting type"});
  if (mounting.find("through hole") != string::npos) return nullopt;
  const auto sides = millimetres(parameterText(item, {"size / dimension"}));
  const auto high = millimetres(parameterText(item, {"height - seated (max)", "thickness (max)", "height"}));
  if (sides.size() != 2 || high.empty()) return nullopt;
  return PartSize{sides[0], sides[1], high.front(), sides[0] * sides[1] * high.front()};
}

// "8-SOIC", "SOIC-8" and "PDIP-8" are one case, and "SOT-23-3" is a SOT-23.
bool namesCase(const string& text, const string& name) {
  const auto has = [&](const string& word) {
    for (auto at = text.find(word); at != string::npos; at = text.find(word, at + 1)) {
      const bool startsWord = at == 0 || isdigit(static_cast<unsigned char>(text[at - 1])) == 0;
      const auto end = at + word.size();
      if (startsWord && (end >= text.size() || isdigit(static_cast<unsigned char>(text[end])) == 0)) return true;
    }
    return false;
  };
  if (has(name)) return true;
  const auto dash = name.find('-');
  const auto family = name.substr(0, dash);
  if (family != "soic" && family != "dip") return false;
  const auto pins = name.substr(dash + 1);
  return has(pins + "-" + family) || (family == "dip" && has("pdip-" + pins));
}

optional<PartSize> caseSize(const InventoryItem& item) {
  // The store's own name for the case comes first: "TO-236-3, SC-59, SOT-23-3" is listed under several.
  for (const auto* names : {"supplier device package", "package / case", "case / package", "package"}) {
    const auto text = parameterText(item, {names});
    if (text.empty()) continue;
    for (const auto& known : kCases) {
      if (!namesCase(text, known.name)) continue;
      const double loose = known.loose > 0 ? known.loose : known.height;
      return PartSize{known.length, known.width, known.height, known.length * known.width * loose};
    }
  }
  return nullopt;
}

bool printedRack(const InventatoryRack& rack) { return !isOrganizer(rack); }

array<double, 3> sortedSides(const PartSize& size) {
  array<double, 3> sides = {size.length, size.width, size.height};
  sort(sides.begin(), sides.end());
  return sides;
}

// The two short sides go through the round opening, the long one stands in the tube.
bool fitsTube(const PartSize& size) {
  const auto sides = sortedSides(size);
  return hypot(sides[0], sides[1]) <= kTubeDiameter && sides[2] <= kTubeHeight;
}

int piecesIn(double room, const PartSize& size) {
  const double pieces = floor(room * kFilled / size.volume);
  return static_cast<int>(clamp(pieces, 1.0, static_cast<double>(numeric_limits<int>::max())));
}

}  // namespace

optional<PartSize> partSize(const InventoryItem& item) {
  if (auto size = statedSize(item)) return size;
  return caseSize(item);
}

bool fitsInSlot(const InventoryItem& item, const InventatoryRack& rack) {
  const auto size = partSize(item);
  if (!size) return true;
  if (printedRack(rack)) return fitsTube(*size);
  if (rack.slotWidth <= 0 || rack.slotDepth <= 0 || rack.slotHeight <= 0) return true;
  const auto sides = sortedSides(*size);
  double room[] = {static_cast<double>(rack.slotWidth), static_cast<double>(rack.slotDepth),
                   static_cast<double>(rack.slotHeight)};
  sort(begin(room), end(room));
  return sides[0] <= room[0] && sides[1] <= room[1] && sides[2] <= room[2];
}

int piecesPerTube(const InventoryItem& item) {
  if (item.perSlot > 0) return item.perSlot;
  const auto size = partSize(item);
  if (!size || size->volume <= 0 || !fitsTube(*size)) return 0;
  constexpr double kPi = 3.14159265358979323846;
  return piecesIn(kPi * kTubeDiameter * kTubeDiameter / 4 * kTubeHeight, *size);
}

int piecesPerSlot(const InventoryItem& item, const InventatoryRack& rack) {
  if (printedRack(rack)) return piecesPerTube(item);
  if (item.perSlot > 0) return item.perSlot;
  const auto size = partSize(item);
  const double room = static_cast<double>(rack.slotWidth) * rack.slotDepth * rack.slotHeight;
  if (!size || size->volume <= 0 || room <= 0 || !fitsInSlot(item, rack)) return 0;
  return piecesIn(room, *size);
}

int piecesInSlot(const InventoryItem& item, size_t index) {
  if (item.moreSlots.empty()) return item.quantity;
  const long long each = piecesPerTube(item);
  const long long before = each * static_cast<long long>(min(index, item.moreSlots.size()));
  const long long left = max<long long>(0, item.quantity - before);
  return static_cast<int>(index < item.moreSlots.size() ? min(left, each) : left);
}

bool mightNotFit(const InventoryItem& item, const InventatoryRack& rack) {
  if (!fitsInSlot(item, rack)) return true;
  const long long each = piecesPerSlot(item, rack);
  return each > 0 && item.quantity > each * static_cast<long long>(1 + item.moreSlots.size());
}

}  // namespace inventatory
