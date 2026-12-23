// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - Private label-printer implementation contracts.

#pragma once

#include "label_printer/core/LabelPrinter.h"

#include <unordered_map>
#include <ctime>
#include <initializer_list>

namespace inventatory {
namespace label_printer_detail {

using std::initializer_list;

// Width in dots available to a parameter tile value on the 32 x 25 mm label.
inline constexpr int kLabelTileWidth = 78;
// The smallest size a tile value is printed at; longer values are left off.
inline constexpr int kLabelTileMinSize = 13;

// Text that is safe inside a ZPL field: "^", "~" and control characters would start a printer command, so
// each run of them and of spaces becomes one space.
string sanitizeLabelText(const string& value);
// The same, cut to maxLength characters.
string clippedLabelText(const string& value, size_t maxLength);
string shortParameterLabel(const string& label);
const std::unordered_map<std::string, std::string>& standardParameterCaptions();
string standardParameterCaption(const string& upperCaption);
string normalizeResistanceValue(string value);

struct CableFlagFont {
  int height;
  int width;
};

// Font 0 text fitted to a box: the largest size that fits, else the smallest, ellipsized.
struct FittedLabelText {
  string text;
  int size = 0;
  int width = 0;
};

int estimateFont0Width(const string& text, int width);
FittedLabelText fitFont0Text(const string& text, int maxWidth, initializer_list<int> sizes);

CableFlagFont cableFlagFont(const string& text);
bool itemTextContains(const InventoryItem& item, initializer_list<const char*> needles);

string diodeMainLabelValue(const InventoryItem& item);
bool isIcLikeItem(const InventoryItem& item);

bool isMeasuredValueItem(const InventoryItem& item);
string mainLabelValue(const InventoryItem& item);
string mainLabelTolerance(const InventoryItem& item);
string shortPackageLine(const InventoryItem& item);
string manufacturerLine(const InventoryItem& item);
// Manufacturer names from fullest to shortest: "Infineon Technologies", "Infineon".
vector<string> manufacturerWordCandidates(const string& name);
// The word cuts, then the short brand names ("ST" for STMicroelectronics).
vector<string> manufacturerCandidates(const string& name);
string normalizedShieldingLine(const optional<string>& value);
string labelTileValue(const string& value);
void splitMeasuredValue(const string& value, string& number, string& unit);
void splitRackLocation(const string& location, string& rackCode, string& rackCell);
vector<LabelParameterTile> fallbackParameterTiles(const InventoryItem& item, size_t maxTiles);
vector<LabelParameterTile> parameterTilesForItem(const InventoryItem& item);

string makeJobName(const InventoryItem& item);
string rackDisplayCategory(string value);
string rackNumberText(const string& code);
string rackShortCategory(const string& componentType);
string makeRackJobName(const InventatoryRack& rack);
string partContextHeader(const InventoryItem& item);
string partContextHeaderFull(const InventoryItem& item);
bool shortNameCutsWords(const string& shortName, const string& fullName);

}  // namespace label_printer_detail

std::unique_ptr<PrinterBackend> createPlatformPrinterBackend();
}  // namespace inventatory
