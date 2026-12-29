// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "ui/look/Canvas.h"

#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>
#include <ftxui/screen/string.hpp>

#include <algorithm>
#include <array>
#include <memory>
#include <utility>

namespace inventatory::look {

using namespace std;

namespace {

struct InkValue {
  uint32_t dark;
  uint32_t light;
};

// In the order of Ink.
constexpr array<InkValue, 31> kInks = {{
    {0x1F2A35, 0xC9D1D8},  // Page
    {0x263340, 0xD8DEE3},  // Panel
    {0x2F3D4B, 0xB4BFC9},  // Raised
    {0x3B4A58, 0x9DAAB5},  // Line
    {0x2E5C78, 0x8CC3D8},  // Selected
    {0x5CC8E6, 0x14587A},  // Accent
    {0x2F7FA3, 0x1F7399},  // Lit
    {0xFFFFFF, 0xFFFFFF},  // LitText
    {0x5CC8E6, 0xFFFFFF},  // LitCursor, because the light accent is nearly the colour of a lit slot
    {0xEEF3F6, 0x0E1821},  // Text
    {0xC9D3DC, 0x22303C},  // Second
    {0x9FB0BF, 0x435261},  // Muted
    {0x7E90A0, 0x556470},  // Dim
    {0x8FCFAF, 0x1B5A41},  // Good
    {0x31404E, 0xBCC6CE},  // Stripe
    {0x2F5A72, 0x8DB5C8},  // Used
    {0x28506A, 0x7FAABF},  // UsedStripe
    {0x2C4658, 0xA8C0CD},  // Counted
    {0x3B4A58, 0x9DAAB5},  // Empty
    {0x33414E, 0x93A1AD},  // EmptyStripe
    {0x8FCFAF, 0x6FA98D},  // BarStock
    {0xE8C57A, 0xC99A45},  // BarConfirm
    {0x3A8AB0, 0x4892B2},  // BarChosen
    {0x32708F, 0x6CA4BD},  // BarOrdered
    {0x2C4658, 0xA8C0CD},  // BarOpen
    {0xE8C57A, 0x6B4300},  // Warn
    {0xEE8FA0, 0x8C2438},  // Bad
    {0x8CC4E0, 0x1D5A80},  // Link
    {0xF1F1EC, 0xF1F1EC},  // Paper, the same in both themes like a printed label
    {0x15181B, 0x15181B},  // PaperText
    {0x55595E, 0x55595E},  // PaperMuted
}};

ftxui::Color color(Ink ink, bool light) {
  const auto& value = kInks[static_cast<size_t>(ink)];
  const auto rgb = light ? value.light : value.dark;
  return ftxui::Color::RGB(static_cast<uint8_t>(rgb >> 16U), static_cast<uint8_t>(rgb >> 8U),
                           static_cast<uint8_t>(rgb));
}

}  // namespace

class CanvasNode : public ftxui::Node {
 public:
  CanvasNode(Canvas canvas, bool light) : canvas_(move(canvas)), light_(light) {}

  void ComputeRequirement() override {
    requirement_.min_x = canvas_.width_;
    requirement_.min_y = canvas_.height_;
  }

  void Render(ftxui::Screen& screen) override {
    for (int y = 0; y < canvas_.height_ && box_.y_min + y <= box_.y_max; ++y) {
      for (int x = 0; x < canvas_.width_ && box_.x_min + x <= box_.x_max; ++x) {
        const auto& cell = canvas_.at(x, y);
        auto& target = screen.PixelAt(box_.x_min + x, box_.y_min + y);
        target.character = cell.glyph;
        target.foreground_color = color(cell.ink, light_);
        target.background_color = color(cell.background, light_);
        target.bold = cell.bold;
      }
    }
  }

 private:
  Canvas canvas_;
  bool light_;
};

Canvas::Canvas(int width, int height)
    : width_(max(width, 1)),
      height_(max(height, 1)),
      bottom_(height_ - 1),
      cells_(static_cast<size_t>(width_) * static_cast<size_t>(height_)) {}

void Canvas::clipRows(int top, int bottom) {
  top_ = clamp(top, 0, height_);
  bottom_ = clamp(bottom, -1, height_ - 1);
}

void Canvas::fill(int x, int y, int width, int height, Ink background) {
  for (int row = y; row < y + height; ++row) {
    for (int column = x; column < x + width; ++column) {
      if (visible(column, row)) at(column, row) = Cell{" ", Ink::Text, background, false};
    }
  }
}

int Canvas::put(int x, int y, const string& text, Ink ink, bool bold) {
  // A wide character is followed by an empty glyph, so every glyph is one column here.
  for (const auto& glyph : ftxui::Utf8ToGlyphs(text)) {
    if (visible(x, y)) {
      auto& cell = at(x, y);
      cell.glyph = glyph;
      cell.ink = ink;
      cell.bold = bold;
    }
    ++x;
  }
  return x;
}

int Canvas::putRight(int lastColumn, int y, const string& text, Ink ink, bool bold) {
  const int x = lastColumn - ftxui::string_width(text) + 1;
  put(x, y, text, ink, bold);
  return x - 1;
}

void Canvas::click(int x, int y, int width, int height, string id, function<void()> run) {
  const int top = max(y, top_);
  const int bottom = min(y + height - 1, bottom_);
  if (bottom < top) return;
  areas_.push_back({move(id), x, top, width, bottom - top + 1, move(run)});
}

ftxui::Element Canvas::element(bool lightTheme) const { return make_shared<CanvasNode>(*this, lightTheme); }

}  // namespace inventatory::look
