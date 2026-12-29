// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The parts that every page is made of: the frame, rows, buttons, racks and the project bar.

#pragma once

#include "platform/system/Console.h"
#include "ui/look/Canvas.h"
#include "ui/look/PartFacts.h"
#include "ui/look/TextEdit.h"

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace inventatory::look {

inline constexpr int kColumnWidth = 92;

struct KeyHint {
  std::string key;  // as it is shown: "t", "Enter", "Up/Down"
  std::string word;
};

struct FrameText {
  int page = -1;        // 0 Parts, 1 Racks, 2 Projects, 3 History
  std::string text;     // what is typed in the line on top, or the job
  std::string hint;     // shown while the text is empty
  std::string note;     // at the right end of the line
  bool typing = false;  // the cursor is in the line
  bool chosen = false;  // the next letter replaces the text
  bool searchable = true;
  bool pages = true;    // false while a setup is open, which has no other pages to go to
  std::vector<KeyHint> keys;
  std::string state;    // at the top right: the scanner, or what was just done
  Ink stateInk = Ink::Muted;
  std::string notice;   // above the keys, when something needs the user
  Ink noticeInk = Ink::Warn;
};

enum class ButtonKind { Normal, Main };
struct Button {
  std::string label;
  std::string key;
  ButtonKind kind = ButtonKind::Normal;
};

// One page while it is being drawn. Columns are the same on every page: `left` is the edge of the column,
// `text` where text starts, `right` the last column of numbers.
class PageCanvas {
 public:
  // press gets the keys that a click stands for. A page number is not one of them: while a count is being typed,
  // it would be a digit.
  PageCanvas(int width, int height, std::string hovered, std::function<void(const KeyEvent&)> press,
             std::function<void(int)> openPage);

  Canvas canvas;
  int left;
  int text;
  int right;
  bool small;   // too low for the tall line on top
  int top;      // first row for content
  int bottom;   // last row for content

  void frame(const FrameText& about);
  void opened(int y, int height, Ink edge = Ink::Accent);
  // Returns the column after the last button.
  int buttons(int x, int y, const std::vector<Button>& items);
  void buttonsRight(int y, const std::vector<Button>& items);
  void field(int x, int y, int width, const std::string& value, bool typing, Ink ink = Ink::Text);
  // The same with a cursor that can stand anywhere. A long text moves so that the cursor stays in view.
  void editField(int x, int y, int width, const TextEdit& edit, bool active);
  void pieces(int y, int count, Ink ink, bool bold = true);
  void heading(int y, const std::string& words, const std::string& count = {}, Ink countInk = Ink::Muted);
  void press(const std::string& key) const;

 private:
  std::function<void(const KeyEvent&)> press_;
  std::function<void(int)> openPage_;
  int button(int x, int y, const Button& item);
};

struct PartRow {
  PartFacts facts;
  std::string place;
  bool placed = false;
  int count = 0;
  Ink countInk = Ink::Text;
};
enum class RowLook { Plain, Chosen, Faint };
// The first line of an opened part: value, type, package and rating.
void partHead(PageCanvas& page, int y, const PartFacts& facts);
// `repeated`: the row above has the same value.
void partRow(PageCanvas& page, int y, const PartRow& part, RowLook look, bool repeated);

using SlotAt = std::pair<int, int>;  // letter across, number down, both from 0
std::string slotName(const SlotAt& slot);
std::optional<SlotAt> slotAt(const std::string& name);  // nothing when it isn't a slot such as A1

struct SlotFace {
  std::string value;
  std::string rating;
  std::string package;
  std::string count;
  bool low = false;
  std::string instead;  // in place of package and count: "Take 5"
  bool counted = false;
  std::string note;     // in place of the package, or of the rating where there are two lines
};
struct StoreFace {
  std::string name;
  int across = 0;
  int down = 0;
  std::map<SlotAt, SlotFace> slots;
  std::set<SlotAt> lit;
  std::string extra;  // a number beside the name
};

// The small pictures of all storage in one line. Returns nothing; clicks go to choose(index).
void storeLine(PageCanvas& page, int y, const std::vector<StoreFace>& stores, std::size_t active,
               const std::function<void(std::size_t)>& choose);
// The storage itself, with 21 rows of room: the letters and up to ten rows of slots.
// `dimOthers`: some slots matter now, so the rest is quiet.
int slotGridRows(const StoreFace& store);
void slotGrid(PageCanvas& page, int y, const StoreFace& store, const SlotAt& active, bool dimOthers,
              const std::function<void(SlotAt)>& choose);
// Opens the rows below the storage, for what is in the chosen slot. Returns the first of the two rows to write in.
int openSlotStrip(PageCanvas& page, Ink edge = Ink::Accent);
// Where a part is, beside its details: the name and the slot, and the storage below them. {-1, -1} for the storage alone.
void placePicture(PageCanvas& page, int y, const StoreFace& store, const SlotAt& here);

struct BarPart {
  int count = 0;
  Ink ink = Ink::BarStock;
  std::string word;
  bool needsYou = false;
};
void projectBar(PageCanvas& page, int y, const std::vector<BarPart>& parts);

// Blocks below each other in the rows top..bottom. It scrolls until the rows with the cursor are in view.
class Flow {
 public:
  // draw gets the row on the screen where the block starts. Counted blocks are the ones that draw() reports.
  void add(int height, std::function<void(int)> draw, bool counted = false);
  // One row that is left out when the first row of what it names does not fit any more.
  void addHeading(int gapBelow, std::function<void(int)> draw);
  void gap(int rows) { height_ += rows; }
  // The rows from..to of the block that comes next have the cursor in them.
  void cursorInNext(int from, int to);
  // Returns how many counted blocks are below the last row.
  int draw(PageCanvas& page, int top, int bottom, int& scroll) const;
  int height() const { return height_; }

 private:
  struct Block {
    int top;
    int height;
    std::function<void(int)> draw;
    bool counted;
    int needs;  // rows that have to be in view
  };
  std::vector<Block> blocks_;
  int height_ = 0;
  int cursorFrom_ = -1;
  int cursorTo_ = -1;
};

// Shorter by an ellipsis if it does not fit.
std::string fit(const std::string& words, int columns);
// The same for a place: a long name is cut before its slot, "Second drawer..., A2".
std::string fitPlace(const std::string& place, int columns);

}  // namespace inventatory::look
