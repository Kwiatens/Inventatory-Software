// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// What the pages show, and focus and navigation.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/TestRegistry.h"
#include "support/VendorParityFixture.h"

#include "App.h"
#include "app/common/AppActionSupport.h"
#include "app/shell/AppNavigation.h"
#include "core/inventory/Inventory.h"
#include "platform/system/Console.h"
#include "ui/pages/history/HistoryPagePrivate.h"
#include "ui/pages/racks/RackManagementPagePrivate.h"
#include "ui/pages/settings/SettingsPagePrivate.h"
#include "ui/pages/stock/StockFilterState.h"
#include "ui/shared/ActionSheetLayout.h"
#include "ui/shared/AppUiShared.h"
#include "ui/shared/ConfirmGuard.h"
#include "ui/shared/NumericPrompt.h"
#include "ui/shared/UiFocus.h"

#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

time_t localTime(int year, int month, int day, int hour = 12, int minute = 0) {
  tm value{};
  value.tm_year = year - 1900;
  value.tm_mon = month - 1;
  value.tm_mday = day;
  value.tm_hour = hour;
  value.tm_min = minute;
  value.tm_isdst = -1;
  return mktime(&value);
}

void testHistoryPagePresentationData() {
  using history_page_detail::HistoryCommitGroup;
  using history_page_detail::HistoryFieldDiff;
  using history_page_detail::HistoryRecord;
  using history_page_detail::HistorySourceFilter;

  InventoryCommit manual;
  manual.id = "manual-id";
  manual.sequence = 24;
  manual.timestamp = localTime(2026, 9, 16, 19, 27);
  manual.source = "manual";
  manual.message = "Updated inventory";
  manual.changedItemCount = 1;

  InventoryCommit corrective;
  corrective.id = "corrective-id";
  corrective.sequence = 23;
  corrective.timestamp = localTime(2026, 9, 16, 19, 20);
  corrective.source = "revert";
  corrective.message = "Restored snapshot";
  corrective.corrective = true;
  corrective.changedItemCount = 1;

  InventoryCommit digiKey;
  digiKey.id = "digikey-id";
  digiKey.sequence = 16;
  digiKey.timestamp = localTime(2026, 9, 4, 23, 47);
  digiKey.source = "digikey";
  digiKey.message = "DigiKey refresh batch";
  digiKey.changedItemCount = 94;

  InventoryCommit checkpoint;
  checkpoint.id = "checkpoint-id";
  checkpoint.sequence = 15;
  checkpoint.timestamp = localTime(2026, 9, 4, 18, 24);
  checkpoint.source = "checkpoint";
  checkpoint.message = "Before reorg";
  checkpoint.checkpoint = true;

  const vector<InventoryCommit> commits = {manual, corrective, digiKey, checkpoint};
  assert(history_page_detail::historyCommitType(manual) == "MANUAL");
  assert(history_page_detail::historyCommitType(corrective) == "CORRECTIVE");
  assert(history_page_detail::historyCommitType(digiKey) == "DIGIKEY");
  assert(history_page_detail::historyCommitType(checkpoint) == "CHECKPOINT");
  assert(history_page_detail::historyCommitImpactSummary(manual) == "1 part changed");
  assert(history_page_detail::historyCommitImpactSummary(digiKey) == "94 parts changed");
  assert(history_page_detail::historyCommitImpactSummary(checkpoint) == "No inventory changes");

  const auto correctiveOnly = history_page_detail::filteredHistoryIndices(commits, {}, HistorySourceFilter::Corrective);
  assert(correctiveOnly == vector<size_t>{1});
  const auto searchResults = history_page_detail::filteredHistoryIndices(commits, "refresh", HistorySourceFilter::All);
  assert(searchResults == vector<size_t>{2});
  const auto messageAndTypeResults =
      history_page_detail::filteredHistoryIndices(commits, "DIGI", HistorySourceFilter::All);
  assert(messageAndTypeResults == vector<size_t>{2});

  const auto groups = history_page_detail::groupedHistoryCommits(commits, {}, HistorySourceFilter::All,
                                                                  localTime(2026, 9, 16, 20));
  assert(groups.size() == 2);
  assert(groups[0].label == "Today");
  assert(groups[0].indices == vector<size_t>{0, 1});
  assert(groups[1].label == "Sep 04, 2026");
  assert(groups[1].indices == vector<size_t>{2, 3});

  InventoryCommit legacyMessage;
  legacyMessage.message = "Updated inventory · 1 part, 0 racks";
  assert(history_page_detail::historyCommitDisplayMessage(legacyMessage) == "Updated inventory");

  HistoryRecord record;
  record.entityType = "item";
  record.entityId = "item-id";
  record.label = "RES-10K";
  record.changes = {
      {"item", "item-id", "RES-10K", "record", "", "modified"},
      {"item", "item-id", "RES-10K", "quantity", "8", "12"},
      {"item", "item-id", "RES-10K", "location", "R2-B3", "R2-B4"},
  };
  const auto diffs = history_page_detail::historyFieldDiffs(record);
  assert(diffs.size() == 2);
  assert(diffs[0].field == "Quantity");
  assert(diffs[0].previous == "8");
  assert(diffs[0].next == "12");
  assert(diffs[1].field == "Location");
  assert(diffs[1].previous == "R2-B3");
  assert(diffs[1].next == "R2-B4");

  HistoryRecord providerRecord;
  providerRecord.entityType = "item";
  providerRecord.entityId = "provider-item";
  providerRecord.label = "Provider item";
  providerRecord.changes.push_back({"item", "provider-item", "Provider item", "parameters",
                                    "Quantity Available=118283;Package=0603",
                                    "Quantity Available=117833;Package=0603"});
  providerRecord.changes.push_back({"item", "provider-item", "Provider item", "vendor parameters",
                                    "Stock=118283", "Stock=117833"});
  providerRecord.changes.push_back({"item", "provider-item", "Provider item", "quantity", "7", "12"});
  const auto providerDiffs = history_page_detail::historyFieldDiffs(providerRecord);
  assert(providerDiffs.size() == 1);
  assert(providerDiffs.front().field == "Quantity");
  assert(providerDiffs.front().previous == "7");
  assert(providerDiffs.front().next == "12");
}

void testHistoryPageLayoutData() {
  const auto wide = history_page_detail::historyPaneWidths(179);
  assert(wide[0] == 89);
  assert(wide[1] == 89);
  assert(wide[0] + wide[1] + 1 == 179);

  const auto minimum = history_page_detail::historyPaneWidths(98);
  assert(minimum[0] == 48);
  assert(minimum[1] == 49);
  assert(minimum[0] + minimum[1] + 1 == 98);
}

void testPrimaryNavigationContract() {
  const auto& entries = inventatory::app_navigation::primaryNavigationEntries();
  assert(entries.size() == 6);
  const std::array<std::string, 6> expectedIds = {"stock", "racks", "import", "projects", "history", "settings"};
  const std::array<std::string, 6> expectedLabels = {"Stock", "Racks", "Import", "Projects", "History", "Settings"};
  for (size_t index = 0; index < entries.size(); ++index) {
    assert(entries[index].shortcut == static_cast<char>('1' + index));
    assert(std::string(entries[index].id) == expectedIds[index]);
    assert(std::string(entries[index].label) == expectedLabels[index]);
    assert(static_cast<unsigned int>(entries[index].page) == index);
  }
  assert(inventatory::app_navigation::primaryNavigationEntryForShortcut('1') == &entries[0]);
  assert(inventatory::app_navigation::primaryNavigationEntryForShortcut('6') == &entries[5]);
  assert(inventatory::app_navigation::primaryNavigationEntryForShortcut('7') == nullptr);
}

void testSplitPartNameSeparatesTypeValueAndSpec() {
  const auto expectSplit = [](const string& name, const string& type, const string& value, const string& spec) {
    const auto parts = splitPartName(name);
    assert(parts.type == type);
    assert(parts.value == value);
    assert(parts.spec == spec);
  };
  expectSplit("CAP CER 0.1UF 16V X7R 0603", "CAP CER", "0.1UF", "16V X7R 0603");
  expectSplit("RES 470 OHM 1% 1/4W 1206", "RES", "470 OHM", "1% 1/4W 1206");
  expectSplit("IC REG BUCK 3.3V 2A TSOT23-6", "IC REG BUCK", "3.3V", "2A TSOT23-6");
  expectSplit("DIODE SCHOTTKY 40V 1A DO41", "DIODE SCHOTTKY", "40V", "1A DO41");
  // A package code is specification when a real value follows it.
  expectSplit("CAP CER 0603 10NF 16V X7R 10%", "CAP CER 0603", "10NF", "16V X7R 10%");
  expectSplit("CAP CER 0603", "CAP CER", "0603", "");
  // No recognizable value: the whole name is the value, so nothing is dropped.
  expectSplit("STM32F103C8T6", "", "STM32F103C8T6", "");
  expectSplit("", "", "", "");
  // Runs of whitespace collapse, and a name that starts with its value has no type.
  expectSplit("  CAP   CER  1UF ", "CAP CER", "1UF", "");
  expectSplit("10K RESISTOR", "", "10K", "RESISTOR");
  // Re-joining the pieces yields the original words.
  const string original = "FIXED IND 1.5UH 6A 25 MOHM SMD";
  const auto parts = splitPartName(original);
  assert(parts.type + " " + parts.value + " " + parts.spec == original);
}

void testQuantityColorSeparatesOutLowAndHealthyStock() {
  applyUiAppearance(AppearanceSettings{});
  InventoryItem item;
  item.reorderThreshold = 5;
  item.quantity = 0;
  assert(uiQuantityColor(item, 5) == uiDangerColor());
  item.quantity = 3;
  assert(uiQuantityColor(item, 5) == uiWarnColor());
  item.quantity = 5;
  assert(uiQuantityColor(item, 5) == uiWarnColor());
  item.quantity = 6;
  assert(uiQuantityColor(item, 5) == uiPrimaryText());
  // Low and out are distinct hues so state never rests on brightness alone.
  assert(!(uiWarnColor() == uiDangerColor()));
  assert(AppearanceSettings{}.theme == AppearanceTheme::Light);
  assert(AppearanceSettings{}.colors == kLightAppearancePalette);
}

// Focus is tracked by target id, so a changing target list cannot send Enter to another control.
// Only Tab creates a focus.
void testUiFocusTracking() {
  using inventatory::ui_focus::Candidate;
  namespace uf = inventatory::ui_focus;
  std::vector<Candidate> targets = {
      {"nav.stock", true, true}, {"row.a", true, true},  {"row.b", true, true},
      {"hidden", false, true},   {"static", true, false}, {"stock.print", true, true}};

  // Tab walks focusable, enabled targets in order and wraps.
  std::string focus;
  focus = uf::next(targets, focus, 1);
  assert(focus == "nav.stock");
  focus = uf::next(targets, focus, 1);
  assert(focus == "row.a");
  focus = uf::next(targets, "row.b", 1);
  assert(focus == "stock.print");  // skips disabled and non-focusable targets
  assert(uf::next(targets, "stock.print", 1) == "nav.stock");
  // Shift+Tab with no focus lands on the last target, not the one before it.
  assert(uf::next(targets, "", -1) == "stock.print");
  assert(uf::next(targets, "nav.stock", -1) == "stock.print");
  assert(uf::next(targets, "stock.print", -1) == "row.b");

  // The focus follows the id when the list changes between frames.
  std::vector<Candidate> filtered = {{"nav.stock", true, true}, {"row.b", true, true}, {"stock.print", true, true}};
  assert(uf::next(filtered, "row.b", 1) == "stock.print");
  assert(uf::indexOf(filtered, "row.a") == -1);
  // A focus that vanished starts over instead of pointing at a stranger.
  assert(!uf::isActivatable(filtered, "row.a"));
  assert(uf::isActivatable(filtered, "row.b"));
  assert(uf::next(filtered, "row.a", 1) == "nav.stock");

  assert(uf::next({}, "", 1).empty());
  assert(uf::next({{"off", false, true}}, "", 1).empty());
  assert(!uf::isActivatable({{"off", false, true}}, "off"));
}

// The header drops the clock before the Actions control runs out of room.
void testHeaderClockYieldsToActionsControl() {
  using inventatory::app_navigation::HeaderClock;
  using inventatory::app_navigation::headerClockFor;
  // Brand (13) + six destinations (63) + " Actions " (9) = 85 fixed columns.
  constexpr int kFixed = 85;
  assert(headerClockFor(91, kFixed) == HeaderClock::Hidden);
  assert(headerClockFor(92, kFixed) == HeaderClock::Compact);
  assert(headerClockFor(100, kFixed) == HeaderClock::Compact);
  assert(headerClockFor(105, kFixed) == HeaderClock::Compact);
  assert(headerClockFor(106, kFixed) == HeaderClock::Full);
  assert(headerClockFor(120, kFixed) == HeaderClock::Full);
  assert(headerClockFor(240, kFixed) == HeaderClock::Full);
  // Whatever clock is chosen, the row must not overflow.
  for (int width = 100; width <= 240; ++width) {
    int used = kFixed;
    switch (headerClockFor(width, kFixed)) {
      case HeaderClock::Full: used += inventatory::app_navigation::kHeaderClockFullColumns; break;
      case HeaderClock::Compact: used += inventatory::app_navigation::kHeaderClockCompactColumns; break;
      case HeaderClock::Hidden: break;
    }
    assert(used <= width);
  }
}

// Each group header appears once, and the cursor row stays visible when scrolling.
void testActionSheetLayout() {
  namespace as = inventatory::action_sheet;
  const std::vector<std::string> stock = {
      "Edit",  "Edit",   "Edit",  "Edit",   "Edit",  "Links", "Links", "Links",  "Print", "Print",  "Go",    "View",
      "View",  "System", "Search", "System", "System", "System", "Data", "Data",  "Data",  "System", "Search"};
  assert(stock.size() == 23);

  // Merging repeated groups keeps the registry order inside each group.
  const auto order = as::groupedOrder(stock);
  assert(order.size() == stock.size());
  std::vector<std::string> ordered;
  for (const auto index : order) ordered.push_back(stock[index]);
  size_t headers = 0;
  for (size_t index = 0; index < ordered.size(); ++index) {
    if (index == 0 || ordered[index] != ordered[index - 1]) ++headers;
  }
  assert(headers == 8);  // Edit Links Print Go View System Search Data
  assert(as::rowCountFor(ordered) == stock.size() + 8);
  for (size_t index = 1; index < order.size(); ++index) {
    if (stock[order[index]] == stock[order[index - 1]]) assert(order[index] > order[index - 1]);
  }
  // The unmerged list needed one header per run of groups.
  assert(as::rowCountFor(stock) > as::rowCountFor(ordered));

  // At 30 rows the sheet uses at most 18 body rows, and the whole sheet must fit the terminal.
  assert(as::maxBodyRows(30) == 18);
  assert(as::maxBodyRows(30) + as::kTitleRows + as::kChromeRows + as::kMinPageRows <= 30);
  assert(as::maxBodyRows(10) == as::kMinBodyRows);
  assert(as::maxBodyRows(60) > as::maxBodyRows(30));

  const auto rows = as::rowsFor(ordered);
  for (int terminalRows : {30, 31, 45, 80}) {
    const size_t maxRows = static_cast<size_t>(as::maxBodyRows(terminalRows));
    for (size_t action = 0; action < ordered.size(); ++action) {
      const auto cursor = as::rowOfAction(rows, action);
      const auto window = as::windowFor(rows.size(), cursor, maxRows);
      assert(window.count <= maxRows);
      assert(window.count == std::min(maxRows, rows.size()));
      assert(window.first <= cursor);
      assert(cursor < window.first + window.count);  // cursor row is drawn
      assert(window.first + window.count <= rows.size());
    }
  }
  // Small lists are never windowed; windows move one row at a time with the cursor.
  assert(as::windowFor(10, 9, 18).first == 0);
  assert(as::windowFor(10, 9, 18).count == 10);
  size_t previous = as::windowFor(rows.size(), 0, 18).first;
  assert(previous == 0);
  for (size_t cursor = 1; cursor < rows.size(); ++cursor) {
    const auto first = as::windowFor(rows.size(), cursor, 18).first;
    assert(first >= previous);
    assert(first - previous <= 1);
    previous = first;
  }
  assert(as::windowFor(0, 0, 18).count == 0);
  assert(as::windowFor(5, 3, 0).count == 0);
}

// A pre-filled prompt acts like a selected field: the first digit replaces the default.
void testNumericPromptReplacesDefault() {
  namespace np = inventatory::numeric_prompt;
  std::string buffer = "5";
  bool replace = true;
  assert(np::applyDigit(buffer, '1', replace, 9));
  assert(buffer == "1");
  assert(!replace);  // "5" then "10" must never become "510"
  assert(np::applyDigit(buffer, '0', replace, 9));
  assert(buffer == "10");
  assert(!np::applyDigit(buffer, 'x', replace, 9));
  assert(buffer == "10");  // non-digits are ignored

  // Backspace edits the default as text and ends replacement.
  buffer = "25";
  replace = true;
  assert(np::applyBackspace(buffer, replace));
  assert(buffer == "2");
  assert(!replace);
  assert(np::applyDigit(buffer, '7', replace, 9));
  assert(buffer == "27");

  // A non-pre-filled prompt just appends and honours the digit limit.
  buffer.clear();
  replace = false;
  for (char ch : std::string("123456789")) assert(np::applyDigit(buffer, ch, replace, 9));
  assert(!np::applyDigit(buffer, '0', replace, 9));
  assert(buffer == "123456789");
  assert(!np::applyBackspace(buffer = "", replace));
}

// Below 100x30 the resize notice replaces the workspace and input is ignored.
void testTerminalSizeGate() {
  namespace nav = inventatory::app_navigation;
  assert(!nav::terminalTooSmall(100, 30));
  assert(!nav::terminalTooSmall(240, 60));
  assert(nav::terminalTooSmall(99, 30));
  assert(nav::terminalTooSmall(100, 29));
  assert(nav::terminalTooSmall(80, 24));
}

// Discarding in-memory work needs a second request inside the window.
void testConfirmGuard() {
  namespace cg = inventatory::confirm_guard;
  std::time_t armed = 0;
  const std::time_t now = 1000;
  assert(cg::confirmed(now, armed, 6, false));
  assert(armed == 0);  // nothing to lose: no prompt
  assert(!cg::confirmed(now, armed, 6, true));                 // first request only arms
  assert(armed == now + 6);
  assert(cg::confirmed(now + 3, armed, 6, true));
  assert(armed == 0);  // repeat inside the window confirms
  assert(!cg::confirmed(now + 10, armed, 6, true));              // a fresh request re-arms
  assert(!cg::confirmed(now + 20, armed, 6, true));              // an expired window never confirms
  assert(armed == now + 26);
  assert(cg::confirmed(now + 26, armed, 6, true));
  assert(cg::confirmed(now + 30, armed, 6, false));
  assert(armed == 0);
}

void testUiDeleteConfirmationLayout() {
  // Without cooldown (secondsLeft == 0): direct Enter confirmation, no timer mention
  {
    auto el = inventatory::uiDeleteConfirmation(ftxui::text("background"), 80, "Delete item", "part", "100nF capacitor", 0);
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(80), ftxui::Dimension::Fixed(20));
    ftxui::Render(screen, el);
    const auto str = screen.ToString();
    assert(str.find("Are you sure you want to delete this part from the database?") != string::npos);
    assert(str.find("Selected: 100nF capacitor") != string::npos);
    assert(str.find("Press Enter to confirm.") != string::npos);
    assert(str.find("Press Esc to cancel.") != string::npos);
    assert(str.find("timer") == string::npos);
    assert(str.find("remaining") == string::npos);
  }
  // With cooldown (secondsLeft > 0): timer unlock notice and remaining seconds shown
  {
    auto el = inventatory::uiDeleteConfirmation(ftxui::text("background"), 80, "Delete rack", "rack", "R1", 3);
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(80), ftxui::Dimension::Fixed(20));
    ftxui::Render(screen, el);
    const auto str = screen.ToString();
    assert(str.find("Are you sure you want to delete this rack from the database?") != string::npos);
    assert(str.find("Selected: R1") != string::npos);
    assert(str.find("Press Enter to confirm after the timer unlocks.") != string::npos);
    assert(str.find("Press Esc to cancel.") != string::npos);
    assert(str.find("3 seconds remaining") != string::npos);
  }
}

// UI text helpers measure and cut in cells, never inside a UTF-8 sequence.
bool wellFormedUtf8(const std::string& text) {
  size_t index = 0;
  while (index < text.size()) {
    const auto lead = static_cast<unsigned char>(text[index]);
    size_t length = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xE ? 3 : (lead >> 3) == 0x1E ? 4 : 0;
    if (length == 0 || index + length > text.size()) return false;
    for (size_t offset = 1; offset < length; ++offset) {
      if ((static_cast<unsigned char>(text[index + offset]) & 0xC0U) != 0x80U) return false;
    }
    index += length;
  }
  return true;
}

void testUtf8AwareTextLayout() {
  using inventatory::displayWidth;
  using inventatory::ellipsize;
  using inventatory::takeCells;
  using inventatory::wrapText;

  const std::string capacitor = "Kondensator 1000\xC2\xB5" "F";  // 18 cells, 19 bytes
  assert(capacitor.size() == 19);
  assert(displayWidth(capacitor) == 18);
  assert(ellipsize(capacitor, 18) == capacitor);                    // fits: nothing is dropped early
  assert(ellipsize(capacitor, 17) == "Kondensator 10...");
  assert(displayWidth("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E") == 6);  // wide glyphs count 2 cells

  const std::vector<std::string> samples = {
      capacitor, "\xCE\xA9mega 10k\xCE\xA9 \xC2\xB1" "1% 25\xC2\xB0" "C", "Pojemno\xC5\x9B\xC4\x87 kondensatora ceramicznego",
      "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x83\x86\xE3\x82\xAD\xE3\x82\xB9\xE3\x83\x88", "e\xCC\x81" "e\xCC\x81" "e\xCC\x81" "e\xCC\x81"};
  for (const auto& sample : samples) {
    for (size_t limit = 1; limit <= 24; ++limit) {
      const auto cut = ellipsize(sample, limit);
      assert(wellFormedUtf8(cut));
      assert(displayWidth(cut) <= limit);
      assert(wellFormedUtf8(takeCells(sample, limit)));
      assert(displayWidth(takeCells(sample, limit)) <= limit);
    }
    for (int width = 1; width <= 24; ++width) {
      std::string rejoined;
      for (const auto& line : wrapText(sample, width)) {
        assert(wellFormedUtf8(line));
        // A double-width glyph cannot be split, so a 1-cell line may hold one 2-cell glyph.
        assert(displayWidth(line) <= static_cast<size_t>(std::max(width, 2)));
        rejoined += line;
      }
      std::string expected;
      for (char ch : sample) if (ch != ' ') expected.push_back(ch);
      assert(wellFormedUtf8(rejoined));
      std::string rejoinedNoSpace;
      for (char ch : rejoined) if (ch != ' ') rejoinedNoSpace.push_back(ch);
      assert(rejoinedNoSpace == expected);  // wrapping neither loses nor splits a character
    }
  }
  // A long unbroken word is hard-wrapped instead of overflowing.
  const auto url = wrapText("https://example.com/a-very-long-datasheet-path/part.pdf", 20);
  assert(url.size() == 3);  // 55 characters at width 20: 20 + 20 + 15
  for (const auto& line : url) assert(displayWidth(line) <= 20);
  assert(wrapText("alpha beta gamma", 11) == (std::vector<std::string>{"alpha beta", "gamma"}));
  assert(wrapText("", 10) == std::vector<std::string>{""});
  assert(wrapText("x", 0).empty());
}

void testStockFilterState() {
  // Panel rows and option counts. Clamping keeps focus inside a row.
  assert(stockFilterOptionCount(0) == 3);
  assert(stockFilterOptionCount(1) == 5);
  assert(stockFilterOptionCount(2) == 1);
  assert(clampStockFilterOption(0, 7) == 2);
  assert(clampStockFilterOption(1, -1) == 0);
  assert(clampStockFilterOption(2, 3) == 0);

  // Panel positions round-trip, so the applied option is marked on its own row.
  assert(stockSortOrderAt(0) == StockSortOrder::Az);
  assert(stockSortOrderAt(1) == StockSortOrder::Za);
  assert(stockSortOrderAt(2) == StockSortOrder::Quantity);
  for (int option = 0; option < kStockSortOptionCount; ++option) {
    assert(stockSortOrderIndex(stockSortOrderAt(option)) == option);
  }
  assert(stockDateFilterAt(4) == StockDateFilter::OlderThan30Days);
  for (int option = 0; option < kStockDateFilterOptionCount; ++option) {
    assert(stockDateFilterIndex(stockDateFilterAt(option)) == option);
  }

  // Header summary names the sort and the date filter in use.
  assert(stockFilterSummary(StockSortOrder::Az, StockDateFilter::All) == "A-Z, all dates");
  assert(stockFilterSummary(StockSortOrder::Quantity, StockDateFilter::Last30Days) == "Quantity, last 30 days");
  assert(stockFilterSummary(StockSortOrder::Za, StockDateFilter::OlderThan30Days) == "Z-A, over 30 days");

  // At 100 columns, an A-Z or Z-A summary fits beside the category and the Filter button.
  for (const auto sortOrder : {StockSortOrder::Az, StockSortOrder::Za}) {
    for (int option = 0; option < kStockDateFilterOptionCount; ++option) {
      assert(stockFilterSummary(sortOrder, stockDateFilterAt(option)).size() <= 17);
    }
  }

  // At 100 columns the 57-cell panel cannot fit the full "Stock N matches, ranked by value"
  // header (60 cells) beside the summary and Filter button, so the short form is used.
  assert(stockListOuterWidth(100) == 57);
  assert(stockListOuterWidth(120) == 77);
  assert(displayWidth("Stock  12 matches, ranked by value") + 1 + displayWidth("A-Z, all dates") + 1 +
             kStockFilterButtonCells > 57);
  const auto narrowRanked = stockRankedHeaderFor(12, "A-Z, all dates", stockListOuterWidth(100));
  assert(narrowRanked.label == "Ranked  12 matches");
  assert(narrowRanked.showSummary);
  assert(narrowRanked.cells <= 57);
  // Wider panels keep the full wording when it fits.
  const auto wideRanked = stockRankedHeaderFor(12, stockFilterSummary(StockSortOrder::Quantity,
                                                                      StockDateFilter::Last30Days),
                                               stockListOuterWidth(120));
  assert(wideRanked.label == "Stock  12 matches, ranked by value");
  assert(wideRanked.showSummary);
  assert(wideRanked.cells <= 77);
  // At 100, 120 and 160 columns, every summary and count keeps the Filter button in the panel.
  for (const int screenWidth : {100, 120, 160}) {
    const int listWidth = stockListOuterWidth(screenWidth);
    for (const size_t matchCount : {size_t{0}, size_t{9}, size_t{10}, size_t{99}, size_t{999}, size_t{12345}}) {
      for (const auto sortOrder : {StockSortOrder::Az, StockSortOrder::Quantity, StockSortOrder::Za}) {
        for (int option = 0; option < kStockDateFilterOptionCount; ++option) {
          const auto summary = stockFilterSummary(sortOrder, stockDateFilterAt(option));
          const auto header = stockRankedHeaderFor(matchCount, summary, listWidth);
          assert(header.cells <= static_cast<size_t>(listWidth));
          assert(header.label.rfind("Stock  ", 0) == 0 || header.label.rfind("Ranked  ", 0) == 0);
          if (!header.showSummary) assert(header.label == "Ranked  " + to_string(matchCount) + " matches");
        }
      }
    }
  }

  // Reset clears the date filter and the sort order together.
  auto dateFilter = StockDateFilter::Last30Days;
  auto sortOrder = StockSortOrder::Quantity;
  resetStockFilterState(dateFilter, sortOrder);
  assert(dateFilter == StockDateFilter::All);
  assert(sortOrder == StockSortOrder::Az);
}

void testUiMessagePresentation() {
  const auto info = uiMessagePresentation(UiMessageSeverity::Info);
  const auto success = uiMessagePresentation(UiMessageSeverity::Success);
  const auto warning = uiMessagePresentation(UiMessageSeverity::Warning);
  const auto error = uiMessagePresentation(UiMessageSeverity::Error);
  const auto legacy = uiMessagePresentation(kLegacyMessageSeverity);
  assert(string(info.prefix).empty());
  assert(info.color == UiMessageColorRole::Info);
  assert(string(success.prefix).empty());
  assert(success.color == UiMessageColorRole::Success);
  assert(string(warning.prefix) == "Warning: ");
  assert(warning.color == UiMessageColorRole::Warning);
  assert(string(error.prefix) == "Error: ");
  assert(error.color == UiMessageColorRole::Error);
  assert(string(legacy.prefix).empty());
  assert(legacy.color == UiMessageColorRole::Info);
  assert(uiMessageAcknowledgementPulseActive(100, 100));
  assert(uiMessageAcknowledgementPulseActive(100, 299));
  assert(!uiMessageAcknowledgementPulseActive(100, 300));
  assert(!uiMessageAcknowledgementPulseActive(-1, 100));
  assert(uiMessageRowHeight() == 1);
}

void testRackShortComponentType() {
  assert(rack_page_detail::shortComponentType("Integrated Circuits") == "ICs");
  assert(rack_page_detail::shortComponentType("integrated circuits") == "ICs");
  assert(rack_page_detail::shortComponentType("Integrated circuits") == "ICs");
  assert(rack_page_detail::shortComponentType("Integrated Circuits (ICs)") == "ICs");
  assert(rack_page_detail::shortComponentType("Resistors") == "Resistors");
  assert(rack_page_detail::shortComponentType("Transistors") == "Transistors");
}

void testSettingsCategoryEntries() {
  const auto categories = settings_page_detail::settingsCategoryEntries();
  assert(categories.size() == 7);
  assert(categories[0].categoryIndex == 0);
  assert(categories[1].categoryIndex == 1);
  assert(categories[2].categoryIndex == 2);
  assert(categories[3].categoryIndex == 3);
  assert(categories[4].categoryIndex == 4);
  assert(categories[5].categoryIndex == 5);
  assert(categories[6].categoryIndex == 6);
  assert(categories[3].indent == 0);
  assert(categories[4].indent == 1);
  assert(categories[5].indent == 0);
  assert(categories[6].indent == 0);

  using settings_page_detail::VendorSection;
  using settings_page_detail::vendorFieldRef;
  assert(vendorFieldRef(0).section == VendorSection::DigiKey);
  assert(vendorFieldRef(1).section == VendorSection::DigiKey);
  assert(vendorFieldRef(2).section == VendorSection::Tme);
  assert(vendorFieldRef(3).section == VendorSection::Tme);
  assert(vendorFieldRef(4).section == VendorSection::Mouser);
  assert(vendorFieldRef(5).section == VendorSection::Mouser);
  assert(vendorFieldRef(6).section == VendorSection::Currency);
  assert(vendorFieldRef(7).section == VendorSection::Region);
  assert(vendorFieldRef(8).section == VendorSection::Refresh);
  assert(vendorFieldRef(9).section == VendorSection::None);
}

void testStockElectricalFieldsForVendorParts() {
  std::vector<TmeDigiKeyParityExemption> exemptions;
  const auto parts = readTmeDigiKeyParityFixture(exemptions);
  const auto checkPart = [&](const char* mpn, std::initializer_list<const char*> expected,
                             std::initializer_list<const char*> absent) {
    const auto part = std::find_if(parts.begin(), parts.end(), [&](const auto& entry) { return entry.mpn == mpn; });
    assert(part != parts.end());
    for (const bool isTme : {true, false}) {
      auto item = parityPlaceholder(isTme ? "Scanned TME Item" : "Scanned DigiKey Item", mpn);
      if (isTme) {
        app_actions::mergeTmeMetadata(item, part->tme);
      } else {
        app_actions::mergeDigiKeyMetadata(item, part->digikey);
      }
      const auto fields = electricalFieldsForItem(item);
      const auto fieldNamed = [&](const char* label) {
        return std::find_if(fields.begin(), fields.end(), [&](const auto& field) { return field.label == label; });
      };
      for (const auto* label : expected) assert(fieldNamed(label) != fields.end());
      for (const auto* label : absent) assert(fieldNamed(label) == fields.end());
      if (part->mpn == "MMBT4403") {
        assert(fieldNamed("Collector Current: ")->value == (isTme ? "0.6A" : "600 mA"));
      }
    }
  };
  for (const auto* mpn : {"1N5819", "SS34", "SS14-E3/61T", "BAT54S-7-F", "1N4148W-7-F", "1N4007-E3/54", "ES1D-13-F"}) {
    checkPart(mpn, {"Forward Voltage: ", "Reverse Voltage: ", "Current: ", "Package: "}, {"Drain-Source Voltage: "});
  }
  checkPart("BZX84C5V1-7-F", {"Zener Voltage: ", "Tolerance: ", "Power Dissipation: "}, {"Current: "});
  checkPart("MMBT4403", {"Collector-Emitter Voltage: ", "Collector Current: ", "DC Current Gain: "}, {"Current: "});
  checkPart("2N7002", {"Drain-Source Voltage: ", "RDS On: "}, {"Collector Current: "});
  checkPart("SMBJ16A", {"Reverse Standoff: ", "Breakdown: "}, {"Zener Voltage: "});
  checkPart("ATMEGA328P-AU", {"Flash: ", "RAM: ", "I/O: ", "Connectivity: ", "Peripherals: "}, {"Memory: "});
  checkPart("STM32F103C8T6", {"Flash: ", "RAM: ", "Core: "}, {"Memory: "});
  checkPart("24LC256-I/SM", {"Memory: ", "Memory Type: "}, {"Flash: ", "RAM: "});

  InventoryItem legacy;
  legacy.category = "Discrete Semiconductor Products";
  legacy.labelOverride = "Stockroom label";
  legacy.parameters = {{"Voltage - DC Reverse (Vr) (Max)", "40 V"}, {"Voltage - Forward (Vf) (Max) @ If", "0.6 V"}};
  const auto fields = electricalFieldsForItem(legacy);
  assert(fields.size() == 2);
  assert(fields[0].label == "Forward Voltage: ");
  assert(fields[0].value == "0.6 V");
  assert(fields[1].label == "Reverse Voltage: ");
  assert(fields[1].value == "40 V");
}

void testBoxContains() {
  const ftxui::Box box{2, 6, 4, 8};
  assert(uiBoxContains(box, 2, 4));
  assert(uiBoxContains(box, 6, 8));
  assert(uiBoxContains(box, 4, 6));
  assert(!uiBoxContains(box, 1, 6));
  assert(!uiBoxContains(box, 4, 9));
}

void testUtf8TextInputEditing() {
  // Typed characters keep their UTF-8 sequence, and Backspace removes whole characters.
  string buffer;
  appendKeyText(buffer, KeyEvent{KeyType::Character, 'a', ""});
  appendKeyText(buffer, KeyEvent{KeyType::Character, '\0', "\xC5\x82"});      // ł
  appendKeyText(buffer, KeyEvent{KeyType::Character, '\0', "\xC2\xB5"});      // µ
  appendKeyText(buffer, KeyEvent{KeyType::Character, '\0', "\xE2\x84\xA6"});  // Ω
  assert(buffer == "a\xC5\x82\xC2\xB5\xE2\x84\xA6");
  eraseLastCharacter(buffer);
  assert(buffer == "a\xC5\x82\xC2\xB5");
  eraseLastCharacter(buffer);
  eraseLastCharacter(buffer);
  assert(buffer == "a");
  eraseLastCharacter(buffer);
  assert(buffer.empty());
  eraseLastCharacter(buffer);
  assert(buffer.empty());
  appendKeyText(buffer, KeyEvent{KeyType::Character, '\0', ""});
  assert(buffer.empty());
}

void testTransferProgressRowRenders() {
  assert(formatBytes(1522032) == "1.5 MB");
  assert(formatBytes(640U * 1024U) == "640 KB");
  const UiTransferProgress row{"Sending firmware 0.2.0 to the scanner:", true, 42, 100, "42 B of 100 B"};
  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(100), ftxui::Dimension::Fixed(1));
  ftxui::Render(screen, uiTransferProgressRow(row));
  // ToString keeps the colour codes, so the bar and the percentage are checked as separate pieces.
  const auto text = screen.ToString();
  assert(text.find("Sending firmware 0.2.0 to the scanner:") != string::npos);
  assert(text.find("[####------]") != string::npos);
  assert(text.find("42%") != string::npos);
  assert(text.find("42 B of 100 B") != string::npos);

  // The longest line, a stalled transfer, still fits 100 columns in full.
  const UiTransferProgress stalled{"Sending firmware 0.2.0 to the scanner:", true, 655360, 1522032,
                                   "640 KB of 1.5 MB, no request for 45 s"};
  auto stalledScreen = ftxui::Screen::Create(ftxui::Dimension::Fixed(100), ftxui::Dimension::Fixed(1));
  ftxui::Render(stalledScreen, uiTransferProgressRow(stalled));
  assert(stalledScreen.ToString().find("no request for 45 s") != string::npos);
}

}  // namespace

void inventatory_test::registerUiTests(TestList& tests) {
  tests.add("ui", "HistoryPagePresentationData", testHistoryPagePresentationData);
  tests.add("ui", "HistoryPageLayoutData", testHistoryPageLayoutData);
  tests.add("ui", "PrimaryNavigationContract", testPrimaryNavigationContract);
  tests.add("ui", "UiFocusTracking", testUiFocusTracking);
  tests.add("ui", "SplitPartNameSeparatesTypeValueAndSpec", testSplitPartNameSeparatesTypeValueAndSpec);
  tests.add("ui", "QuantityColorSeparatesOutLowAndHealthyStock", testQuantityColorSeparatesOutLowAndHealthyStock);
  tests.add("ui", "HeaderClockYieldsToActionsControl", testHeaderClockYieldsToActionsControl);
  tests.add("ui", "ActionSheetLayout", testActionSheetLayout);
  tests.add("ui", "NumericPromptReplacesDefault", testNumericPromptReplacesDefault);
  tests.add("ui", "TerminalSizeGate", testTerminalSizeGate);
  tests.add("ui", "ConfirmGuard", testConfirmGuard);
  tests.add("ui", "DeleteConfirmationLayout", testUiDeleteConfirmationLayout);
  tests.add("ui", "Utf8AwareTextLayout", testUtf8AwareTextLayout);
  tests.add("ui", "UiMessagePresentation", testUiMessagePresentation);
  tests.add("ui", "RackShortComponentType", testRackShortComponentType);
  tests.add("ui", "SettingsCategoryEntries", testSettingsCategoryEntries);
  tests.add("ui", "StockFilterState", testStockFilterState);
  tests.add("ui", "BoxContains", testBoxContains);
  tests.add("ui", "Utf8TextInputEditing", testUtf8TextInputEditing);
  tests.add("ui", "StockElectricalFieldsForVendorParts", testStockElectricalFieldsForVendorParts);
  tests.add("ui", "TransferProgressRow", testTransferProgressRowRenders);
}
