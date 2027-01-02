// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Reading CSV files and dropped paths.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/BomFixtures.h"
#include "support/TestRegistry.h"

#include "import/csv/CsvFormat.h"
#include "import/csv/CsvReader.h"
#include "import/digikey/DigiKeyCsvImport.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

void testCsvDelimiterSniffing() {
  assert(sniffDelimiter(kicadBom) == ';');
  assert(sniffDelimiter("Digi-Key Part Number,Quantity\n1276-1000-1-ND,25\n") == ',');
  // A quoted comma inside a semicolon file must not swing the vote.
  assert(sniffDelimiter("\"a;b\";\"2,62800\";\"c\"\n") == ';');
  assert(stripByteOrderMark("\xEF\xBB\xBFId") == "Id");
}

void testCsvInchMarkInUnquotedField() {
  // A quote in the middle of an unquoted field is an inch mark, not the start of a quoted section.
  string csvError;
  const string inchText = "Ref;Value\nR1;2.13\" ePaper\nR2;10k\n";
  assert(sniffDelimiter(inchText) == ';');
  const auto rows = parseCsv(inchText, ';', csvError);
  assert(csvError.empty());
  assert(rows.size() == 3);
  assert(rows[1][0] == "R1");
  assert(rows[1][1] == "2.13\" ePaper");
  assert(rows[2][0] == "R2");
  assert(rows[2][1] == "10k");
  // Several marks and delimiters after the quote stay in their own fields.
  const auto multi = parseCsv("a,5\" x 7\",c\nd,e,f\n", ',', csvError);
  assert(csvError.empty());
  assert(multi.size() == 2);
  assert(multi[0].size() == 3);
  assert(multi[0][1] == "5\" x 7\"");
  assert(multi[0][2] == "c");
  // Quoting at the start of a field (also after a blank) still works, with embedded delimiters.
  const auto quoted = parseCsv("x; \"a;b\";\"c\"\"d\"\n", ';', csvError);
  assert(csvError.empty());
  assert(quoted.size() == 1);
  assert(quoted[0].size() == 3);
  assert(quoted[0][1] == "a;b");
  assert(quoted[0][2] == "c\"d");
  assert(sniffDelimiter("\"a,b\";\"c,d\";e\n") == ';');
  // A multi-line quoted cell stays one line; the row after it is still its own row.
  const auto multiline = parseCsv("a,\"first\r\nsecond\nthird\",c\r\nd,e,f\r\n", ',', csvError);
  assert(csvError.empty());
  assert(multiline.size() == 2);
  assert(multiline[0].size() == 3);
  assert(multiline[0][1] == "first second third");
  assert(multiline[1][0] == "d");
}

void testCsvEncodingValidation() {
  // CSV bytes become UTF-8 text, or the import is refused: invalid bytes never reach part names.
  string utf8;
  string encodingError;
  assert(decodeCsvBytes("\xEF\xBB\xBFRef;Ilo\xC5\x9B\xC4\x87\n", utf8, encodingError));
  assert(utf8 == "Ref;Ilo\xC5\x9B\xC4\x87\n");
  assert(encodingError.empty());

  const auto utf16 = [](const string& ascii, bool littleEndian, const vector<unsigned>& extraUnits) {
    string bytes = littleEndian ? string("\xFF\xFE", 2) : string("\xFE\xFF", 2);
    const auto appendUnit = [&](unsigned unit) {
      const char high = static_cast<char>((unit >> 8U) & 0xFFU);
      const char low = static_cast<char>(unit & 0xFFU);
      if (littleEndian) {
        bytes.push_back(low);
        bytes.push_back(high);
      } else {
        bytes.push_back(high);
        bytes.push_back(low);
      }
    };
    for (const unsigned char ch : ascii) appendUnit(ch);
    for (const unsigned unit : extraUnits) appendUnit(unit);
    return bytes;
  };
  for (const bool littleEndian : {true, false}) {
    // 0xB5 is the micro sign, 0xD83D 0xDE00 a surrogate pair (U+1F600).
    const auto bytes = utf16("Ref;Value\r\nR1;10", littleEndian, {0x00B5U, 'F', 0xD83DU, 0xDE00U});
    assert(decodeCsvBytes(bytes, utf8, encodingError));
    assert(utf8 ==
           "Ref;Value\r\nR1;10\xC2\xB5"
           "F\xF0\x9F\x98\x80");
  }
  // Truncated, lone-surrogate and UTF-32 input is refused with a message that says what to do.
  assert(!decodeCsvBytes(utf16("abc", true, {}) + "x", utf8, encodingError));
  assert(encodingError.find("UTF-8") != string::npos);
  assert(!decodeCsvBytes(utf16("abc", true, {0xDC00U}), utf8, encodingError));
  assert(!decodeCsvBytes(utf16("abc", false, {0xD83DU}), utf8, encodingError));
  assert(!decodeCsvBytes(string("\xFF\xFE\x00\x00x\x00\x00\x00", 8), utf8, encodingError));
  assert(encodingError.find("CSV UTF-8") != string::npos);
  // A U+0000 unit would make an embedded NUL byte, so UTF-16 must be refused like UTF-8.
  for (const bool littleEndian : {true, false}) {
    assert(!decodeCsvBytes(utf16("R1;a", littleEndian, {0x0000U, 'b'}), utf8, encodingError));
    assert(encodingError.find("CSV UTF-8") != string::npos);
    assert(utf8.empty());
  }
  // Windows-1250 (0xB5 micro, 0xB3 l-stroke), overlong or truncated UTF-8, and NULs without a BOM.
  for (const string& bad : {string("Description\n10\xB5"
                                   "F\n"),
                            string("Ilo\xB3\xE6\n"),
                            string("a\xC0\x80"
                                   "b"),
                            string("a\xE2\x82"),
                            string("a\xED\xA0\x80"
                                   "b"),
                            string("a\xF5\x80\x80\x80"), string("R\0e\0f\0", 6)}) {
    utf8 = "unchanged";
    assert(!decodeCsvBytes(bad, utf8, encodingError));
    assert(!encodingError.empty());
    assert(utf8 == "unchanged");
  }
  assert(isValidUtf8("zażółć gęślą jaźń \xF0\x9F\x98\x80"));
  assert(!isValidUtf8("\xC3"));
  assert(isValidUtf8("\xF4\x8F\xBF\xBF"));    // U+10FFFF, the last scalar value
  assert(!isValidUtf8("\x80"));                // stray continuation byte
  assert(!isValidUtf8("\xC0\x80"));            // overlong two-byte form
  assert(!isValidUtf8("\xE0\x80\x80"));        // overlong three-byte form
  assert(!isValidUtf8("\xED\xA0\x80"));        // surrogate
  assert(!isValidUtf8("\xF4\x90\x80\x80"));    // above U+10FFFF
  assert(!isValidUtf8("\xF8\x88\x80\x80\x80"));  // five-byte form
  assert(!isValidUtf8("\xE2\x82"));            // truncated

  // The file loaders use the same conversion.
  const auto encodingRoot = testTempRoot() / "inventatory-csv-encoding-test";
  error_code encodingCleanup;
  filesystem::remove_all(encodingRoot, encodingCleanup);
  filesystem::create_directories(encodingRoot);
  const auto writeBytes = [](const filesystem::path& path, const string& bytes) {
    ofstream output(path, ios::binary | ios::trunc);
    output.write(bytes.data(), static_cast<streamsize>(bytes.size()));
  };
  const string digiKeyHeader =
      "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity\n";
  writeBytes(encodingRoot / "cp1250.csv", digiKeyHeader +
                                              "1,100-1-ND,MPN-1,Acme,CAP CER 10\xB5"
                                              "F,2\n");
  string text;
  string error;
  assert(!readCsvFile(encodingRoot / "cp1250.csv", text, error));
  assert(text.empty());
  assert(error == "This file can't be read: its letters aren't in UTF-8. Save it as \"CSV UTF-8\" and open it again");
  string digiKeyUtf16 = string("\xFF\xFE", 2);
  for (const unsigned char ch : string("Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,"
                                       "Quantity\n1,100-1-ND,MPN-1,Acme,RES 10K OHM,2\n")) {
    digiKeyUtf16.push_back(static_cast<char>(ch));
    digiKeyUtf16.push_back('\0');
  }
  writeBytes(encodingRoot / "utf16.csv", digiKeyUtf16);
  assert(readCsvFile(encodingRoot / "utf16.csv", text, error));
  const auto converted = parseDigiKeyCsvText(text, {});
  assert(converted.ok);
  assert(converted.candidates.size() == 1);
  assert(converted.candidates.front().item.partName == "RES 10K OHM");
  writeBytes(encodingRoot / "legacy-bom.csv", "Id;Designator;Footprint;Quantity;Designation\n1;R1;R_0603;1;10k\xB5\n");
  assert(!readCsvFile(encodingRoot / "legacy-bom.csv", text, error));
  assert(error.find("UTF-8") != string::npos);
  filesystem::remove_all(encodingRoot, encodingCleanup);
}

void testCsvFormatDetection() {
  assert(detectCsvFormat(kicadBom) == CsvFormat::KicadBom);
  assert(detectCsvFormat("Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,Quantity\n"
                         "1276-1000-1-ND,CL10B104KB8NNNC,Samsung,CAP CER 100NF 50V X7R 0603,25\n") ==
         CsvFormat::DigiKeyOrder);
  assert(detectCsvFormat("alpha,beta\n1,2\n") == CsvFormat::Unknown);
  assert(detectCsvFormat("") == CsvFormat::Unknown);
}

void testDroppedPathParsing() {
#ifndef _WIN32
  const filesystem::path typedHome = "/home/a";
  assert(parseTypedPath(" ~/Inventory/ ", typedHome).value() == filesystem::path("/home/a/Inventory"));
  assert(parseTypedPath("~", typedHome).value() == typedHome);
  assert(parseTypedPath("/", typedHome).value() == filesystem::path("/"));
  assert(parseTypedPath("'/mnt/My disk/x.csv'", typedHome).value() == filesystem::path("/mnt/My disk/x.csv"));
  assert(parseTypedPath("file:///mnt/My%20disk", typedHome).value() == filesystem::path("/mnt/My disk"));
  assert(!parseTypedPath("Inventory", typedHome) && !parseTypedPath("", typedHome) && !parseTypedPath("~/x", {}));
#endif
  assert(parseDroppedPath("/home/a/BOM.csv").value() == filesystem::path("/home/a/BOM.csv"));
  assert(parseDroppedPath("'/home/a/My BOM.csv' \n").value() == filesystem::path("/home/a/My BOM.csv"));
  assert(parseDroppedPath("\"/home/a/b.csv\"").value() == filesystem::path("/home/a/b.csv"));
  assert(parseDroppedPath("/home/a/My\\ BOM.csv ").value() == filesystem::path("/home/a/My BOM.csv"));
  assert(parseDroppedPath("file:///home/a/My%20BOM.csv\r\n").value() == filesystem::path("/home/a/My BOM.csv"));
  assert(!parseDroppedPath("BOM.csv"));
  assert(!parseDroppedPath("/"));
  // Windows: a backslash separates folders, and a terminal quotes a path with spaces.
  const auto dropped = [](const char* text) { return parseDroppedPath(text).value().u8string(); };
  assert(dropped("C:\\Orders\\order.csv") == "C:\\Orders\\order.csv");
  assert(dropped("\"D:\\My Orders\\\xC5\xBC.csv\" ") == "D:\\My Orders\\\xC5\xBC.csv");
  assert(dropped("\\\\nas\\parts\\order.csv") == "\\\\nas\\parts\\order.csv");
  assert(dropped("file:///C:/My%20Orders/a.csv") == "C:/My Orders/a.csv");
  assert(mayBeDroppedPath("/", false) && mayBeDroppedPath("\"", false) && !mayBeDroppedPath("c", false));
  assert(mayBeDroppedPath("c", true) && mayBeDroppedPath("C:", true) && mayBeDroppedPath("C:\\x", true));
  assert(!mayBeDroppedPath("cx", true) && !mayBeDroppedPath("5", true));
}

// Lenient inch-mark recovery must fail loudly: a quote followed by text must not swallow the file.
void testCsvQuotedFieldRecovery() {
  string error;
  // The inch mark inside a quoted field is content; only the quote before the delimiter closes it.
  const auto inch = parseCsv("\"2.13\" ePaper\",x\n", ',', error);
  assert(error.empty());
  assert(inch.size() == 1);
  assert(inch[0].size() == 2);
  assert(inch[0][0] == "2.13\" ePaper");
  assert(inch[0][1] == "x");

  // A closing quote before CRLF, and one at the very end of the text, both close the field.
  const auto closed = parseCsv("\"a\"\r\n\"b\"", ',', error);
  assert(error.empty());
  assert(closed.size() == 2);
  assert(closed[0] == vector<string>{"a"});
  assert(closed[1] == vector<string>{"b"});

  // A quote followed by text runs the field to the end of the file: an error, with no partial rows.
  const auto swallowed = parseCsv("\"abc\"def,ghi\nnext,row\n", ',', error);
  assert(swallowed.empty());
  assert(error.find("a quotation mark in it never ends") != string::npos);
}

// Spaces or tabs between a closing quote and the delimiter or line break are padding, not content.
void testCsvCellBudgetAndHeaderOnlyDetection() {
  string error;
  // 4,001 rows of 500 cells exceed the total cell budget even though every per-row limit holds.
  string wide;
  const string row = string(499, ',') + "\n";
  for (int line = 0; line < 4001; ++line) wide += row;
  assert(parseCsv(wide, ',', error).empty());
  assert(error.find("too big") != string::npos);
  // A file within the budget still parses.
  string narrow;
  for (int line = 0; line < 100; ++line) narrow += "a,b,c\n";
  assert(parseCsv(narrow, ',', error).size() == 100);
  assert(error.empty());
  // maxRows stops after the header, so a huge body is never scanned.
  const auto header = parseCsv("Designator,Footprint,Quantity\n" + wide, ',', error, 1);
  assert(header.size() == 1);
  assert(header.front().size() == 3);
  assert(error.empty());
  assert(detectCsvFormat("Designator,Footprint,Quantity,Value\nR1,R_0603,1,10k\n" + wide) == CsvFormat::KicadBom);
}

void testCsvClosingQuotePadding() {
  string error;
  const auto spaced = parseCsv("\"abc\" ,x\n", ',', error);
  assert(error.empty());
  assert(spaced.size() == 1);
  assert(spaced[0] == (vector<string>{"abc", "x"}));

  const auto trailing = parseCsv("\"abc\"  \nnext,row\n", ',', error);
  assert(error.empty());
  assert(trailing.size() == 2);
  assert(trailing[0] == vector<string>{"abc"});
  assert(trailing[1] == (vector<string>{"next", "row"}));

  const auto tabbed = parseCsv("\"abc\"\t;x\r\n", ';', error);
  assert(error.empty());
  assert(tabbed.size() == 1);
  assert(tabbed[0] == (vector<string>{"abc", "x"}));

  // When the tab is the delimiter it closes the cell itself and is not skipped as padding.
  const auto tabDelimited = parseCsv("\"abc\"\tx\n", '\t', error);
  assert(error.empty());
  assert(tabDelimited.size() == 1);
  assert(tabDelimited[0] == (vector<string>{"abc", "x"}));

  // An inch mark keeps its content even when spaces follow the closing quote.
  const auto inch = parseCsv("\"2.13\" ePaper\"  ,x\n", ',', error);
  assert(error.empty());
  assert(inch.size() == 1);
  assert(inch[0] == (vector<string>{"2.13\" ePaper", "x"}));
}

}  // namespace

void inventatory_test::registerCsvReaderTests(TestList& tests) {
  tests.add("import", "CsvDelimiterSniffing", testCsvDelimiterSniffing);
  tests.add("import", "CsvInchMarkInUnquotedField", testCsvInchMarkInUnquotedField);
  tests.add("import", "CsvQuotedFieldRecovery", testCsvQuotedFieldRecovery);
  tests.add("import", "CsvClosingQuotePadding", testCsvClosingQuotePadding);
  tests.add("import", "CsvCellBudgetAndHeaderOnlyDetection", testCsvCellBudgetAndHeaderOnlyDetection);
  tests.add("import", "CsvEncodingValidation", testCsvEncodingValidation);
  tests.add("import", "CsvFormatDetection", testCsvFormatDetection);
  tests.add("import", "DroppedPathParsing", testDroppedPathParsing);
}
