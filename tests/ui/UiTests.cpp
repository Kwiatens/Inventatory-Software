// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Text in columns, typed input, and what the pages say about a part and a change.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/TestRegistry.h"
#include "support/VendorParityFixture.h"

#include "App.h"
#include "app/common/AppActionSupport.h"
#include "app/persistence/HistoryWords.h"
#include "core/inventory/Inventory.h"
#include "platform/system/Console.h"
#include "ui/shared/AppUiShared.h"
#include "ui/shared/ConfirmGuard.h"
#include "ui/shared/NumericPrompt.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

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

  const std::string capacitor =
      "Kondensator 1000\xC2\xB5"
      "F";  // 18 cells, 19 bytes
  assert(capacitor.size() == 19);
  assert(displayWidth(capacitor) == 18);
  assert(ellipsize(capacitor, 18) == capacitor);                    // fits: nothing is dropped early
  assert(ellipsize(capacitor, 17) == "Kondensator 10...");
  assert(displayWidth("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E") == 6);  // wide glyphs count 2 cells

  const std::vector<std::string> samples = {
      capacitor,
      ("\xCE\xA9mega 10k\xCE\xA9 \xC2\xB1"
       "1% 25\xC2\xB0"
       "C"),
      "Pojemno\xC5\x9B\xC4\x87 kondensatora ceramicznego",
      "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x83\x86\xE3\x82\xAD\xE3\x82\xB9\xE3\x83\x88",
      ("e\xCC\x81"
       "e\xCC\x81"
       "e\xCC\x81"
       "e\xCC\x81")};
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
      for (char ch : sample)
        if (ch != ' ') expected.push_back(ch);
      assert(wellFormedUtf8(rejoined));
      std::string rejoinedNoSpace;
      for (char ch : rejoined)
        if (ch != ' ') rejoinedNoSpace.push_back(ch);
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

// Older versions wrote the counts behind every message, and a message of their own says more than the changes do.
void testHistoryWords() {
  InventoryCommitDetail typed;
  typed.commit.message = "Took 5 of 10k";
  assert(historyCommitWords(typed) == "Took 5 of 10k");
  InventoryCommitDetail legacy;
  legacy.commit.message = "Updated inventory \xC2\xB7 1 part, 0 racks";
  assert(historyCommitWords(legacy) == "Updated inventory");
}

void testSizesInWords() {
  assert(formatBytes(1522032) == "1.5 MB");
  assert(formatBytes(640U * 1024U) == "640 KB");
}

}  // namespace

void inventatory_test::registerUiTests(TestList& tests) {
  tests.add("ui", "HistoryWords", testHistoryWords);
  tests.add("ui", "SizesInWords", testSizesInWords);
  tests.add("ui", "SplitPartNameSeparatesTypeValueAndSpec", testSplitPartNameSeparatesTypeValueAndSpec);
  tests.add("ui", "NumericPromptReplacesDefault", testNumericPromptReplacesDefault);
  tests.add("ui", "ConfirmGuard", testConfirmGuard);
  tests.add("ui", "Utf8AwareTextLayout", testUtf8AwareTextLayout);
  tests.add("ui", "BoxContains", testBoxContains);
  tests.add("ui", "Utf8TextInputEditing", testUtf8TextInputEditing);
  tests.add("ui", "StockElectricalFieldsForVendorParts", testStockElectricalFieldsForVendorParts);
}
