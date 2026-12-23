// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - ZPL drawing helpers shared by the part and rack labels.
//
// Labels are 256 x 200 dots (203 dpi). Test prints land about 3 dots right and 10 below the ^FO
// origin, so layouts start at x 7 / y 0 and end at x 243 / y 179 for an even margin.

#pragma once

#include "label_printer/core/LabelPrinterPrivate.h"
#include "label_printer/symbols/RackSymbols.h"

#include <iomanip>
#include <sstream>

namespace inventatory {
namespace label_printer_detail {

inline constexpr int kLabelLeft = 7;
inline constexpr int kLabelWidth = 236;
inline constexpr int kLabelBottom = 179;
inline constexpr int kHeaderHeight = 22;
// Font 0 capitals start at the field origin; their baseline is at y + 0.74 * height.
inline constexpr double kCapHeight = 0.74;

// The >| brand mark as a 5 x 5 pixel glyph, drawn as 3 dot squares.
inline constexpr const char* kLogoRows[] = {"X...X", ".X..X", "..X.X", ".X..X", "X...X"};
inline constexpr int kLogoInset = 4;
inline constexpr int kTitleInset = 6;
inline constexpr int kLogoSize = 15;

// Opens a label: UTF-8 text, 256 x 200 dots, origin at the corner, speed 3, darkness 12.
inline void writeLabelStart(std::ostringstream& out) {
  out << "^XA\r\n^CI28\r\n^PW256\r\n^LL200\r\n^LH0,0\r\n^PR3\r\n^MD12\r\n";
}

inline int scaledDots(int value, double factor) {
  return static_cast<int>(value * factor + 0.5);
}

// Top of a font 0 line whose capitals are centred on centerY.
inline int centeredTop(double centerY, int size) {
  return static_cast<int>(centerY - size * kCapHeight / 2 + 0.5);
}

// Left edge that centres a text of the given estimated width in a box.
inline int centeredLeft(int boxX, int boxWidth, int textWidth) {
  return boxX + (boxWidth - textWidth) / 2;
}

inline void writeText(std::ostringstream& out, int x, int y, int height, int width, const string& text,
                      const string& extra = {}) {
  out << "^FO" << x << ',' << y << "^A0N," << height << ',' << width << extra << "^FD" << sanitizeLabelText(text)
      << "^FS\r\n";
}

inline void writeBox(std::ostringstream& out, int x, int y, int width, int height, int thickness, int rounding = 0,
                     bool reverse = false) {
  out << "^FO" << x << ',' << y << (reverse ? "^FR" : "") << "^GB" << width << ',' << height << ',' << thickness;
  if (rounding > 0) out << ",B," << rounding;
  out << "^FS\r\n";
}

// A 1-bit symbol as an ASCII hex graphic field (^GFA): 1 = black.
inline void writeGraphic(std::ostringstream& out, int x, int y, const RackSymbolBitmap& bitmap) {
  const auto bytes = static_cast<size_t>(bitmap.bytesPerRow) * static_cast<size_t>(bitmap.height);
  out << "^FO" << x << ',' << y << "^GFA," << bytes << ',' << bytes << ',' << bitmap.bytesPerRow << ',';
  out << std::uppercase << std::hex << std::setfill('0');
  for (size_t index = 0; index < bytes; ++index) out << std::setw(2) << static_cast<int>(bitmap.data[index]);
  out << std::dec << std::nouppercase << std::setfill(' ') << "^FS\r\n";
}

// Space kept between the header title and the brand mark: one character of the title's size.
inline int headerLogoGap(int size) { return estimateFont0Width("0", size); }

// Header bar: title at the left, brand mark at the right. Titles are tried in order, each at
// every size, and the first that fits whole prints: the full part name before its short form.
// If none fits, the last is cut to fit. Returns the width the printed title had to fit.
inline int writeBrandHeader(std::ostringstream& out, std::initializer_list<string> titles) {
  writeBox(out, kLabelLeft, 0, kLabelWidth, kHeaderHeight, kHeaderHeight, 4);
  const auto logoX = kLabelLeft + kLabelWidth - kLogoInset - kLogoSize;
  for (int row = 0; row < 5; ++row) {
    for (int column = 0; column < 5; ++column) {
      if (kLogoRows[row][column] == 'X') writeBox(out, logoX + column * 3, 4 + row * 3, 3, 3, 3, 0, true);
    }
  }
  const auto titleX = kLabelLeft + kTitleInset;
  const auto budgetAt = [&](int size) { return logoX - headerLogoGap(size) - titleX; };
  for (const auto& title : titles) {
    for (const int size : {16, 15, 14, 13, 12}) {
      const auto fitted = fitFont0Text(title, budgetAt(size), {size});
      if (fitted.text.empty() || fitted.text != sanitizeLabelText(title)) continue;
      writeText(out, titleX, centeredTop(kHeaderHeight / 2.0, size), size, size, fitted.text, "^FR");
      return budgetAt(size);
    }
  }
  if (titles.size() == 0) return budgetAt(12);
  const auto fitted = fitFont0Text(*(titles.end() - 1), budgetAt(12), {12});
  if (!fitted.text.empty()) {
    writeText(out, titleX, centeredTop(kHeaderHeight / 2.0, 12), 12, 12, fitted.text, "^FR");
  }
  return budgetAt(12);
}

}  // namespace label_printer_detail
}  // namespace inventatory
