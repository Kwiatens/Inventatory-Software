// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Shared terminal UI formatting and inventory detail helpers.

#include "ui/shared/AppUiShared.h"

#include "core/parts/PartDescriptor.h"

#include <ftxui/screen/string.hpp>

#include <algorithm>
#include <limits>
#include <chrono>
#include <iomanip>
#include <optional>
#include <sstream>
#include <utility>

namespace inventatory {

using namespace std;

namespace {

AppearanceSettings g_activeAppearance;

ftxui::Color colorFromRgb(uint32_t rgb) {
  return ftxui::Color::RGB(static_cast<uint8_t>((rgb >> 16) & 0xFFu),
                           static_cast<uint8_t>((rgb >> 8) & 0xFFu),
                           static_cast<uint8_t>(rgb & 0xFFu));
}

}  // namespace

void applyUiAppearance(const AppearanceSettings& appearance) {
  g_activeAppearance = appearance;
}

const AppearanceSettings& activeUiAppearance() {
  return g_activeAppearance;
}

ftxui::Color uiAppearanceColor(AppearanceColorRole role) {
  const auto index = static_cast<size_t>(role);
  if (index >= kAppearanceColorCount) return colorFromRgb(0);
  return colorFromRgb(g_activeAppearance.colors[index]);
}

ftxui::Color uiCanvasBg() {
  return uiAppearanceColor(AppearanceColorRole::CanvasBg);
}

ftxui::Color uiSurfaceBg() {
  return uiAppearanceColor(AppearanceColorRole::SurfaceBg);
}

ftxui::Color uiRaisedSurfaceBg() {
  return uiAppearanceColor(AppearanceColorRole::RaisedSurfaceBg);
}

ftxui::Color uiHoverBg() {
  return uiAppearanceColor(AppearanceColorRole::HoverBg);
}

ftxui::Color uiSelectionBg() {
  return uiAppearanceColor(AppearanceColorRole::SelectionBg);
}

ftxui::Color uiDividerColor() {
  return uiAppearanceColor(AppearanceColorRole::Divider);
}

ftxui::Element uiDivider() {
  return ftxui::separator() | ftxui::color(uiDividerColor());
}

ftxui::Color uiPrimaryText() {
  return uiAppearanceColor(AppearanceColorRole::PrimaryText);
}

ftxui::Color uiSecondaryText() {
  return uiAppearanceColor(AppearanceColorRole::SecondaryText);
}

ftxui::Color uiMutedText() {
  return uiAppearanceColor(AppearanceColorRole::MutedText);
}

ftxui::Color uiInteractiveColor() {
  return uiAppearanceColor(AppearanceColorRole::Interactive);
}

ftxui::Color uiFocusColor() {
  return uiAppearanceColor(AppearanceColorRole::FocusText);
}

ftxui::Color uiTitleColor() {
  return uiPrimaryText();
}

ftxui::Color uiAccentColor() {
  return uiInteractiveColor();
}

ftxui::Color uiInfoColor() {
  return uiPrimaryText();
}

ftxui::Color uiSuccessColor() {
  return uiAppearanceColor(AppearanceColorRole::Success);
}

ftxui::Color uiLinkColor() {
  return uiAppearanceColor(AppearanceColorRole::Link);
}

ftxui::Color uiLabelColor() {
  return uiSecondaryText();
}

ftxui::Color uiWarnColor() {
  return uiAppearanceColor(AppearanceColorRole::WarningText);
}

ftxui::Color uiDangerColor() {
  return uiAppearanceColor(AppearanceColorRole::DangerText);
}

ftxui::Color uiActiveBg() {
  return uiAppearanceColor(AppearanceColorRole::ActiveBg);
}

ftxui::Color uiActiveSoftBg() {
  return uiAppearanceColor(AppearanceColorRole::ActiveSoftBg);
}

ftxui::Color uiWarningBg() {
  return uiAppearanceColor(AppearanceColorRole::WarningBg);
}

ftxui::Color uiDangerBg() {
  return uiAppearanceColor(AppearanceColorRole::DangerBg);
}

ftxui::Color uiMutedColor() {
  return uiMutedText();
}

ftxui::Color uiDimColor() {
  return uiDividerColor();
}

ftxui::Color uiPanelLeftBg() {
  return uiSurfaceBg();
}

ftxui::Color uiPanelRightBg() {
  return uiSurfaceBg();
}

ftxui::Color uiRowSelectedBg() {
  return uiSelectionBg();
}

ftxui::Element styledText(const string& text, optional<ftxui::Color> fg,
                          optional<ftxui::Color> bg) {
  auto element = ftxui::text(text);
  if (fg) {
    element = element | ftxui::color(*fg);
  }
  if (bg) {
    element = element | ftxui::bgcolor(*bg);
  }
  return element;
}

ftxui::Element uiHeaderText(const string& text, optional<ftxui::Color> fg,
                            optional<ftxui::Color> bg) {
  return styledText(text, fg, bg) | ftxui::bold;
}

ftxui::Element uiBodyText(const string& text, optional<ftxui::Color> fg,
                          optional<ftxui::Color> bg) {
  return styledText(text, fg, bg);
}

ftxui::Element uiSectionHeader(const string& text, optional<ftxui::Color> fg,
                               optional<ftxui::Color> bg) {
  const auto fill = bg.value_or(uiSurfaceBg());
  return ftxui::hbox({uiHeaderText(text, fg, fill), ftxui::filler()}) |
         ftxui::bgcolor(fill);
}

ftxui::Element fullLine(const string& text, optional<ftxui::Color> fg,
                        optional<ftxui::Color> bg) {
  auto element = ftxui::hbox({ftxui::text(text), ftxui::filler()});
  if (fg) {
    element = element | ftxui::color(*fg);
  }
  if (bg) {
    element = element | ftxui::bgcolor(*bg);
  }
  return element;
}

ftxui::Element fixedCell(const string& text, int width, ftxui::Color color, bool rightAlign) {
  const auto clipped = ellipsize(text, static_cast<size_t>(max(0, rightAlign ? width - 1 : width)));
  auto content = rightAlign ? ftxui::hbox({ftxui::filler(), styledText(clipped, color), ftxui::text(" ")})
                            : ftxui::hbox({styledText(clipped, color), ftxui::filler()});
  return content | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, width);
}

TableColumn& TableColumn::fit(const string& text) {
  content = max(content, static_cast<int>(displayWidth(text)) + gap);
  return *this;
}

vector<int> fitColumns(const vector<TableColumn>& columns, int available) {
  vector<int> widths;
  vector<int> floors;
  int total = 0;
  for (const auto& column : columns) {
    widths.push_back(max(column.content, 0));
    // A column narrower than its minimum already reads in full, so it never shrinks.
    floors.push_back(min(column.minimum, widths.back()));
    total += widths.back();
  }
  // One cell at a time from the widest column still above its floor, so long columns even out first.
  while (total > available) {
    int widest = -1;
    for (size_t index = 0; index < widths.size(); ++index) {
      if (widths[index] > floors[index] && (widest < 0 || widths[index] > widths[static_cast<size_t>(widest)])) {
        widest = static_cast<int>(index);
      }
    }
    if (widest < 0) break;
    --widths[static_cast<size_t>(widest)];
    --total;
  }
  if (total >= available) return widths;
  // The spare cells go to the flex columns in proportion to their widths, as a browser table spreads its width. The
  // numbers after a column stay at the screen edge, and the gaps stay small and even. The rounding remainder goes to
  // the first flex columns.
  int weightTotal = 0;
  for (size_t index = 0; index < columns.size(); ++index) {
    if (columns[index].flex) weightTotal += max(widths[index], 1);
  }
  if (weightTotal == 0) return widths;
  const int spare = available - total;
  int given = 0;
  for (size_t index = 0; index < columns.size(); ++index) {
    if (!columns[index].flex) continue;
    const int share = spare * max(widths[index], 1) / weightTotal;
    widths[index] += share;
    given += share;
  }
  int remainder = spare - given;
  for (size_t index = 0; index < columns.size() && remainder > 0; ++index) {
    if (!columns[index].flex) continue;
    ++widths[index];
    --remainder;
  }
  return widths;
}

ftxui::Element centered(ftxui::Element element) {
  return ftxui::hbox({ftxui::filler(), move(element), ftxui::filler()});
}

ftxui::Element uiDeleteConfirmation(ftxui::Element page, int screenWidth, const string& title, const string& noun,
                                    const string& selected, int secondsLeft) {
  const int popupWidth = max(48, min(screenWidth - 12, 72));
  ftxui::Elements popupRows;
  const auto question = "Are you sure you want to delete this " + noun + " from the database?";
  popupRows.push_back(ftxui::paragraphAlignLeft(question) | ftxui::color(uiTitleColor()));
  popupRows.push_back(uiDivider());
  popupRows.push_back(ftxui::paragraphAlignLeft("Selected: " + selected) | ftxui::color(uiWarnColor()));
  if (secondsLeft > 0) {
    popupRows.push_back(ftxui::paragraphAlignLeft("Press Enter to confirm after the timer unlocks.") |
                        ftxui::color(uiMutedColor()));
    popupRows.push_back(ftxui::paragraphAlignLeft("Press Esc to cancel.") | ftxui::color(uiMutedColor()));
    popupRows.push_back(ftxui::paragraphAlignLeft(to_string(secondsLeft) + " second" +
                                                  (secondsLeft == 1 ? string() : string("s")) + " remaining") |
                        ftxui::color(uiWarnColor()));
  } else {
    popupRows.push_back(ftxui::paragraphAlignLeft("Press Enter to confirm.") | ftxui::color(uiTitleColor()));
    popupRows.push_back(ftxui::paragraphAlignLeft("Press Esc to cancel.") | ftxui::color(uiMutedColor()));
  }
  auto popup = ftxui::window(styledText(title, uiDangerColor()),
                             ftxui::vbox(move(popupRows)) | ftxui::bgcolor(uiPanelRightBg()) |
                                 ftxui::size(ftxui::WIDTH, ftxui::LESS_THAN, popupWidth)) |
               ftxui::color(uiDangerColor()) | ftxui::clear_under;
  return ftxui::dbox({move(page), ftxui::vbox({ftxui::filler(), centered(move(popup)), ftxui::filler()})});
}

ftxui::Element panel(const string& title, ftxui::Elements body, optional<ftxui::Color> titleColor,
                     optional<ftxui::Color> borderColor) {
  (void)borderColor;
  ftxui::Elements content;
  content.push_back(uiSectionHeader(title, titleColor.value_or(uiSecondaryText()), uiSurfaceBg()));
  content.push_back(uiDivider());
  for (auto& row : body) content.push_back(move(row));
  return ftxui::vbox(move(content)) | ftxui::bgcolor(uiSurfaceBg());
}

ftxui::Element footerField(const string& title, const string& body, ftxui::Color titleColor, ftxui::Color bodyColor,
                           ftxui::Color background, bool flashing) {
  const auto fill = flashing ? uiWarningBg() : background;
  return ftxui::hbox({
             uiHeaderText(" " + title + ": ", titleColor, fill),
             uiBodyText(body, bodyColor, fill),
             ftxui::filler(),
         }) |
         ftxui::bgcolor(fill);
}

ftxui::Element uiPrimaryButton(const string& label, bool enabled) {
  // Inverted (cyan fill, dark text) so the control stands apart from label/value lines.
  if (!enabled) return styledText("  " + label + "  ", uiMutedText(), uiRaisedSurfaceBg());
  return uiHeaderText("  " + label + "  ", uiCanvasBg(), uiInteractiveColor());
}

ftxui::Element uiSecondaryButton(const string& label, optional<ftxui::Color> fg, bool enabled) {
  return styledText(" " + label + " ", enabled ? fg.value_or(uiInteractiveColor()) : uiMutedText(),
                    uiRaisedSurfaceBg());
}

ftxui::Element uiButton(const string& label, const string& key, UiButtonKind kind) {
  const auto bg = kind == UiButtonKind::Primary ? uiActiveBg() : uiRaisedSurfaceBg();
  const auto fg = kind == UiButtonKind::Danger ? uiDangerColor() : uiPrimaryText();
  ftxui::Elements parts;
  parts.push_back(kind == UiButtonKind::Primary ? uiHeaderText(" " + label + " ", fg, bg)
                                                : styledText(" " + label + " ", fg, bg));
  if (!key.empty()) {
    parts.push_back(styledText(key + " ", kind == UiButtonKind::Primary ? uiFocusColor() : uiMutedText(), bg));
  }
  return ftxui::hbox(move(parts));
}

ftxui::Element uiWideButton(const string& label, const string& key, UiButtonKind kind, bool enabled) {
  const auto bg = kind == UiButtonKind::Primary && enabled ? uiActiveBg() : uiRaisedSurfaceBg();
  auto fg = uiPrimaryText();
  if (!enabled) fg = uiMutedText();
  else if (kind == UiButtonKind::Danger) fg = uiDangerColor();
  const auto keyColor = kind == UiButtonKind::Primary && enabled ? uiFocusColor() : uiMutedText();
  auto name = kind == UiButtonKind::Primary && enabled ? uiHeaderText(" " + label, fg, bg) : styledText(" " + label, fg, bg);
  return ftxui::hbox({move(name), ftxui::filler(), styledText(key.empty() ? string() : key + " ", keyColor, bg)}) |
         ftxui::bgcolor(bg);
}

ftxui::Element uiButtonGrid(ftxui::Elements cells, int columns, int width) {
  columns = max(1, columns);
  const int cellWidth = max(1, (width - 2 - (columns - 1)) / columns);
  ftxui::Elements rows;
  for (size_t start = 0; start < cells.size(); start += static_cast<size_t>(columns)) {
    if (!rows.empty()) rows.push_back(ftxui::text(""));
    ftxui::Elements row = {ftxui::text(" ")};
    for (int column = 0; column < columns; ++column) {
      const size_t index = start + static_cast<size_t>(column);
      if (column > 0) row.push_back(ftxui::text(" "));
      row.push_back((index < cells.size() ? move(cells[index]) : ftxui::emptyElement()) |
                    ftxui::size(ftxui::WIDTH, ftxui::EQUAL, cellWidth));
    }
    rows.push_back(ftxui::hbox(move(row)));
  }
  return ftxui::vbox(move(rows));
}

ftxui::Element uiVoiceLine(const VoiceLine& line, optional<ftxui::Color> bg, int maxWidth) {
  ftxui::Elements spans;
  int remaining = maxWidth > 0 ? maxWidth : (std::numeric_limits<int>::max)();
  for (const auto& original : line) {
    if (remaining <= 0) break;
    VoiceSpan span = original;
    const auto width = static_cast<int>(displayWidth(span.text));
    if (width > remaining) span.text = ellipsize(span.text, static_cast<size_t>(remaining));
    remaining -= min(width, remaining);
    switch (span.tone) {
      case VoiceTone::Plain:
        spans.push_back(styledText(span.text, uiSecondaryText(), bg));
        break;
      case VoiceTone::Muted:
        spans.push_back(styledText(span.text, uiMutedText(), bg));
        break;
      case VoiceTone::Strong:
        spans.push_back(uiHeaderText(span.text, uiPrimaryText(), bg));
        break;
      case VoiceTone::Slot:
        spans.push_back(uiHeaderText(span.text, uiFocusColor(), bg));
        break;
      case VoiceTone::Success:
        spans.push_back(uiHeaderText(span.text, uiSuccessColor(), bg));
        break;
      case VoiceTone::Warning:
        spans.push_back(uiHeaderText(span.text, uiWarnColor(), bg));
        break;
      case VoiceTone::Danger:
        spans.push_back(uiHeaderText(span.text, uiDangerColor(), bg));
        break;
    }
  }
  return ftxui::hbox(move(spans));
}

ftxui::Element uiPageHeader(ftxui::Element title, ftxui::Element sub, ftxui::Element right) {
  const auto bg = uiSurfaceBg();
  ftxui::Elements first{ftxui::text(" "), move(title), ftxui::filler()};
  if (right) {
    first.push_back(move(right));
    first.push_back(ftxui::text(" "));
  }
  return ftxui::vbox({
             ftxui::hbox(move(first)),
             ftxui::hbox({ftxui::text(" "), move(sub), ftxui::filler()}),
             ftxui::text(""),
         }) |
         ftxui::bgcolor(bg);
}

bool uiBoxContains(const ftxui::Box& box, int x, int y) {
  return x >= box.x_min && x <= box.x_max && y >= box.y_min && y <= box.y_max;
}

static bool animationClockRead = false;

long long uiAnimationTicks() {
  static const auto start = chrono::steady_clock::now();
  animationClockRead = true;
  return chrono::duration_cast<chrono::milliseconds>(chrono::steady_clock::now() - start).count();
}

bool uiTakeAnimationClockRead() { return exchange(animationClockRead, false); }

bool uiBlinkOn(int periodMs) {
  const auto period = max(1, periodMs);
  return (uiAnimationTicks() / period) % 2 == 0;
}

string displayCategory(const string& category) {
  auto value = trim(category);
  const auto slash = value.find(" / ");
  if (slash != string::npos) {
    value = trim(value.substr(0, slash));
  }

  const auto openParen = value.find(" (");
  if (openParen != string::npos) {
    value = trim(value.substr(0, openParen));
  }

  return value;
}

size_t displayWidth(const string& value) {
  return static_cast<size_t>(max(0, ftxui::string_width(value)));
}

string takeCells(const string& value, size_t cells) {
  // Wide glyphs are followed by an empty entry in Utf8ToGlyphs output; combining marks merge.
  const auto glyphs = ftxui::Utf8ToGlyphs(value);
  string result;
  size_t used = 0;
  for (size_t index = 0; index < glyphs.size();) {
    if (glyphs[index].empty()) {
      ++index;
      continue;
    }
    const size_t width = index + 1 < glyphs.size() && glyphs[index + 1].empty() ? 2 : 1;
    if (used + width > cells) break;
    result += glyphs[index];
    used += width;
    index += width;
  }
  return result;
}

namespace {

bool startsWithDigit(const string& token) {
  return !token.empty() && token.front() >= '0' && token.front() <= '9';
}

bool isImperialPackageCode(const string& token) {
  static const char* const kCodes[] = {"0201", "0402", "0603", "0805", "1206", "1210", "1812", "2010", "2512"};
  for (const auto* code : kCodes) {
    if (token == code) return true;
  }
  return false;
}

bool isBareNumber(const string& token) {
  if (token.empty()) return false;
  for (const char character : token) {
    if (!((character >= '0' && character <= '9') || character == '.' || character == ',')) return false;
  }
  return true;
}

bool isUnitWord(const string& token) {
  static const char* const kUnits[] = {"OHM",  "OHMS", "MOHM", "MOHMS", "KOHM", "KOHMS", "UF",  "NF",
                                       "PF",   "MF",   "UH",   "NH",    "MH",   "V",     "A",   "MA",
                                       "W",    "HZ",   "KHZ",  "MHZ",   "GHZ"};
  for (const auto* unit : kUnits) {
    if (token == unit) return true;
  }
  return false;
}

string joinTokens(const vector<string>& tokens, size_t begin, size_t end) {
  string joined;
  for (size_t index = begin; index < end && index < tokens.size(); ++index) {
    if (!joined.empty()) joined.push_back(' ');
    joined += tokens[index];
  }
  return joined;
}

}  // namespace

PartNameParts splitPartName(const string& name) {
  vector<string> tokens;
  istringstream stream(name);
  for (string token; stream >> token;) tokens.push_back(token);

  size_t valueIndex = tokens.size();
  for (size_t index = 0; index < tokens.size(); ++index) {
    if (!startsWithDigit(tokens[index])) continue;
    if (isImperialPackageCode(tokens[index])) {
      // A package code is specification, not the value, when a real value follows it.
      bool laterValue = false;
      for (size_t later = index + 1; later < tokens.size(); ++later) laterValue = laterValue || startsWithDigit(tokens[later]);
      if (laterValue) continue;
    }
    valueIndex = index;
    break;
  }

  PartNameParts parts;
  if (valueIndex == tokens.size()) {
    parts.value = joinTokens(tokens, 0, tokens.size());
    return parts;
  }
  size_t valueEnd = valueIndex + 1;
  if (isBareNumber(tokens[valueIndex]) && valueEnd < tokens.size() && isUnitWord(tokens[valueEnd])) ++valueEnd;
  parts.type = joinTokens(tokens, 0, valueIndex);
  parts.value = joinTokens(tokens, valueIndex, valueEnd);
  parts.spec = joinTokens(tokens, valueEnd, tokens.size());
  return parts;
}

ftxui::Color uiQuantityColor(const InventoryItem& item, int lowStockThreshold) {
  if (item.quantity <= 0) return uiDangerColor();
  if (isLowStock(item, lowStockThreshold)) return uiWarnColor();
  return uiPrimaryText();
}

ftxui::Element uiPartName(const string& name, int maxWidth, bool selected) {
  const auto parts = splitPartName(name);
  const auto typeColor = selected ? uiLinkColor() : uiMutedText();
  const auto valueColor = selected ? uiFocusColor() : uiPrimaryText();
  string type = parts.type.empty() ? string() : parts.type + " ";
  string spec = parts.spec.empty() ? string() : " " + parts.spec;
  if (maxWidth > 0) {
    // Trim the spec first, then the type, so the value stays readable.
    int room = maxWidth - static_cast<int>(ftxui::string_width(parts.value));
    if (room < 0) {
      return uiHeaderText(ellipsize(parts.value, static_cast<size_t>(maxWidth)), valueColor);
    }
    const int typeWidth = static_cast<int>(ftxui::string_width(type));
    if (typeWidth > room) type = room > 0 ? ellipsize(type, static_cast<size_t>(room)) : string();
    room -= static_cast<int>(ftxui::string_width(type));
    if (static_cast<int>(ftxui::string_width(spec)) > room) {
      spec = room > 0 ? ellipsize(spec, static_cast<size_t>(room)) : string();
    }
  }
  ftxui::Elements pieces;
  if (!type.empty()) pieces.push_back(styledText(type, typeColor));
  pieces.push_back(uiHeaderText(parts.value, valueColor));
  if (!spec.empty()) pieces.push_back(styledText(spec, typeColor));
  return ftxui::hbox(move(pieces));
}

ftxui::Element uiPartNameWithDetail(const string& name, const string& detail, int maxWidth, bool selected) {
  if (detail.empty() || maxWidth < 12) return uiPartName(name, maxWidth, selected);
  // The value stays readable, so the detail never takes more than about two thirds.
  const auto shown = ellipsize(detail, static_cast<size_t>(maxWidth * 2 / 3 - kNameDetailGap));
  const int nameWidth = maxWidth - kNameDetailGap - static_cast<int>(displayWidth(shown));
  return ftxui::hbox({uiPartName(name, nameWidth, selected), ftxui::text(string(kNameDetailGap, ' ')),
                      styledText(shown, selected ? uiLinkColor() : uiMutedText())});
}

string ellipsize(const string& value, size_t maxLength) {
  if (maxLength == 0 || displayWidth(value) <= maxLength) {
    return value;
  }
  if (maxLength <= 3) {
    return takeCells(value, maxLength);
  }
  return takeCells(value, maxLength - 3) + "...";
}

string uiProgressBar(size_t done, size_t total, size_t cells) {
  const size_t filled = total == 0 ? 0 : min(cells, done * cells / total);
  return "[" + string(filled, '#') + string(cells - filled, '-') + "]";
}

ftxui::Element uiTransferProgressRow(const UiTransferProgress& progress) {
  ftxui::Elements parts;
  parts.push_back(styledText(" " + progress.label + " ", uiLinkColor()));
  if (progress.hasBar) {
    const auto percent = progress.total == 0 ? uint64_t{0} : min<uint64_t>(100, progress.done * 100 / progress.total);
    parts.push_back(styledText(uiProgressBar(min(progress.done, progress.total), progress.total) + " ", uiPrimaryText()));
    parts.push_back(uiHeaderText(to_string(percent) + "%", uiPrimaryText()));
  }
  if (!progress.detail.empty()) parts.push_back(styledText("  " + progress.detail, uiMutedColor()));
  parts.push_back(ftxui::filler());
  return ftxui::hbox(move(parts)) | ftxui::bgcolor(uiPanelLeftBg());
}

vector<string> wrapText(const string& text, int width) {
  vector<string> lines;
  if (width <= 0) {
    return lines;
  }
  const size_t limit = static_cast<size_t>(width);

  istringstream words(text);
  string word;
  string line;
  size_t lineWidth = 0;

  const auto flushLine = [&] {
    if (!line.empty()) lines.push_back(move(line));
    line.clear();
    lineWidth = 0;
  };

  while (words >> word) {
    size_t wordWidth = displayWidth(word);
    while (wordWidth > limit) {
      flushLine();
      auto head = takeCells(word, limit);
      if (head.empty()) {
        // A glyph wider than the line is emitted alone, or the loop would never end.
        head = takeCells(word, 2);
        if (head.empty()) head = word.substr(0, 1);
      }
      word.erase(0, head.size());
      lines.push_back(move(head));
      wordWidth = displayWidth(word);
    }
    if (word.empty()) continue;
    if (!line.empty() && lineWidth + wordWidth + 1 > limit) flushLine();
    if (!line.empty()) {
      line.push_back(' ');
      ++lineWidth;
    }
    line += word;
    lineWidth += wordWidth;
  }

  flushLine();
  if (lines.empty()) {
    lines.push_back({});
  }

  return lines;
}

string joinTags(const vector<string>& tags) {
  return join(tags, ',');
}

string renderTags(const vector<string>& tags) {
  if (tags.empty()) {
    return "-";
  }
  return ellipsize(joinTags(tags), 32);
}

string renderUrl(const string& url) {
  if (url.empty()) {
    return "-";
  }
  return ellipsize(url.rfind("//", 0) == 0 ? "https:" + url : url, 32);
}

}  // namespace inventatory
