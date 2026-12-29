// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// A grid of characters that the pages draw on, with the places you can click.

#pragma once

#include <ftxui/dom/elements.hpp>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace inventatory::look {

// Colours by what they mean. The values for both themes are in Canvas.cpp.
enum class Ink : std::uint8_t {
  Page,
  Panel,
  Raised,
  Line,
  Selected,
  Accent,
  Lit,
  LitText,
  LitCursor,
  Text,
  Second,
  Muted,
  Dim,
  Good,
  Stripe,
  Used,
  UsedStripe,
  Counted,
  Empty,
  EmptyStripe,
  BarStock,
  BarConfirm,
  BarChosen,
  BarOrdered,
  BarOpen,
  Warn,
  Bad,
  Link,
  Paper,
  PaperText,
  PaperMuted,
};

struct ClickArea {
  std::string id;
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
  std::function<void()> run;
};

class Canvas {
 public:
  Canvas(int width, int height);

  int width() const { return width_; }
  int height() const { return height_; }

  // Rows outside top..bottom are not drawn until the clip is taken off again.
  void clipRows(int top, int bottom);
  void unclip() { clipRows(0, height_ - 1); }

  void fill(int x, int y, int width, int height, Ink background);
  // Both return the column after the text, or before it. What does not fit on the grid is left out.
  int put(int x, int y, const std::string& text, Ink ink = Ink::Text, bool bold = false);
  int putRight(int lastColumn, int y, const std::string& text, Ink ink = Ink::Text, bool bold = false);

  void click(int x, int y, int width, int height, std::string id, std::function<void()> run);
  const std::vector<ClickArea>& clickAreas() const { return areas_; }

  // The area under the mouse, from the frame before this one.
  void setHovered(std::string id) { hovered_ = std::move(id); }
  bool hovered(const std::string& id) const { return !id.empty() && hovered_ == id; }

  ftxui::Element element(bool lightTheme) const;

 private:
  struct Cell {
    std::string glyph = " ";
    Ink ink = Ink::Text;
    Ink background = Ink::Page;
    bool bold = false;
  };
  friend class CanvasNode;

  bool visible(int x, int y) const { return x >= 0 && x < width_ && y >= top_ && y <= bottom_; }
  Cell& at(int x, int y) { return cells_[static_cast<std::size_t>(y * width_ + x)]; }

  int width_;
  int height_;
  int top_ = 0;
  int bottom_ = 0;
  std::vector<Cell> cells_;
  std::vector<ClickArea> areas_;
  std::string hovered_;
};

}  // namespace inventatory::look
