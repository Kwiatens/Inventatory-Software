// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Text that is measured and cut in columns, and what the name and the specs of a part say. The labels use it too.

#pragma once

#include "core/inventory/Inventory.h"
#include "core/inventory/ParameterLookup.h"
#include "core/text/ByteText.h"

#include <ftxui/screen/box.hpp>

#include <cstddef>
#include <ctime>
#include <initializer_list>
#include <string>
#include <vector>

namespace inventatory {

bool uiBoxContains(const ftxui::Box& box, int x, int y);

std::tm localTime(std::time_t when);
// Counts days, to tell whether two moments fall on the same one.
int dayNumber(std::time_t when);
// "Today", "3 January" or "3 January 2025".
std::string dayText(std::time_t when);

std::string displayCategory(const std::string& category);
// Display width in cells (wide glyphs 2, combining marks 0). Use this, not size(), for columns.
std::size_t displayWidth(const std::string& value);
// Longest prefix of `value` that fits in `cells` columns, cut on a glyph boundary.
std::string takeCells(const std::string& value, std::size_t cells);
// Cuts on glyph boundaries, never inside a UTF-8 sequence. `maxLength` is in cells.
std::string ellipsize(const std::string& value, std::size_t maxLength);
// Word-wraps on spaces; a word wider than the line is split on glyph boundaries.
std::vector<std::string> wrapText(const std::string& text, int width);

// Splits a part name ("CAP CER 0.1UF 16V X7R 0603") into type, first value and spec.
// The pieces rejoin to the original words; a name with no value keeps all in `value`.
struct PartNameParts {
  std::string type;
  std::string value;
  std::string spec;
};
PartNameParts splitPartName(const std::string& name);
bool isImperialPackageCode(const std::string& token);  // "0603"

bool categoryContains(const InventoryItem& item, std::initializer_list<const char*> needles);
std::string prettyLabel(const std::string& label);

struct DetailField {
  std::string label;
  std::string value;
};
// The specs that matter for this kind of part, the most important one first.
std::vector<DetailField> electricalFieldsForItem(const InventoryItem& item);

}  // namespace inventatory
