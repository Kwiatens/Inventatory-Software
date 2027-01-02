// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// How the core test program finds its tests.
//
// There are two programs with the same runner (TestMain.cpp): inventatory_app_tests holds tests/app/,
// inventatory_tests holds the rest. Every test file ends with one register...Tests() function that
// adds its tests, in the order they should run, with an area and a name. The runner calls the
// functions listed in CoreTestFiles.cpp or app/AppTestFiles.cpp. The full name of a test is
// "area/name"; `--list` prints them and `--area <area>` runs one area. CMake runs each area as its
// own CTest case.
//
// To add a test: write the function in the file of its area, then add it to that file's
// register function. A test that is not registered never runs.
#pragma once

#include <string>
#include <vector>

namespace inventatory_test {

struct TestCase {
  std::string area;
  std::string name;
  void (*run)();
};

class TestList final {
 public:
  void add(const char* area, const char* name, void (*run)()) { tests_.push_back({area, name, run}); }
  const std::vector<TestCase>& tests() const { return tests_; }

 private:
  std::vector<TestCase> tests_;
};

using RegisterTests = void (*)(TestList& tests);
std::vector<RegisterTests> testFiles();  // CoreTestFiles.cpp or app/AppTestFiles.cpp

// One per test file, defined at the end of that file.
void registerAppDiskFaultTests(TestList& tests);    // app/DiskFaultTests.cpp
void registerAppFolderTests(TestList& tests);       // app/FolderTests.cpp
void registerAppImportTests(TestList& tests);       // app/ImportTests.cpp
void registerAppPageTests(TestList& tests);         // app/PageTests.cpp
void registerAppOrderTests(TestList& tests);        // app/OrderTests.cpp
void registerAppQuestionTests(TestList& tests);     // app/QuestionTests.cpp
void registerAppCheckpointTests(TestList& tests);     // app/CheckpointTests.cpp
void registerAppRandomWorkTests(TestList& tests);   // app/RandomWorkTests.cpp
void registerAppScanTests(TestList& tests);         // app/ScanTests.cpp
void registerAppSlotTests(TestList& tests);         // app/SlotTests.cpp
void registerAppStockTests(TestList& tests);        // app/StockTests.cpp
void registerStartTests(TestList& tests);           // app/StartTests.cpp
void registerBomMatchingTests(TestList& tests);     // bom/BomMatchingTests.cpp
void registerBomPickerTests(TestList& tests);       // bom/BomPickerTests.cpp
void registerBomProjectTests(TestList& tests);      // bom/BomProjectTests.cpp
void registerBomReadingTests(TestList& tests);      // bom/BomReadingTests.cpp
void registerCredentialTests(TestList& tests);      // credentials/CredentialTests.cpp
void registerFuzzReplayTests(TestList& tests);      // fuzz/FuzzReplayTests.cpp
void registerDigiKeyTests(TestList& tests);         // digikey/DigiKeyTests.cpp
void registerCommitTests(TestList& tests);          // history/CommitTests.cpp
void registerHistoryTests(TestList& tests);         // history/HistoryRowsTests.cpp
void registerCsvReaderTests(TestList& tests);       // import/CsvReaderTests.cpp
void registerStockCsvTests(TestList& tests);        // import/StockCsvTests.cpp
void registerDigiKeyImportTests(TestList& tests);   // import/DigiKeyImportTests.cpp
void registerInventorySearchTests(TestList& tests); // inventory/InventorySearchTests.cpp
void registerInventoryTests(TestList& tests);       // inventory/InventoryTests.cpp
void registerPhysicalValueTests(TestList& tests);   // inventory/PhysicalValueTests.cpp
void registerStorageLocationTests(TestList& tests); // inventory/StorageLocationTests.cpp
void registerSlotFitTests(TestList& tests);        // inventory/SlotFitTests.cpp
void registerLabelTests(TestList& tests);           // label/LabelTests.cpp
void registerPartDescriptorTests(TestList& tests);  // label/PartDescriptorTests.cpp
void registerMouserTests(TestList& tests);          // mouser/MouserTests.cpp
void registerPlatformTests(TestList& tests);        // platform/PlatformTests.cpp
void registerPrinterTests(TestList& tests);         // printer/PrinterJobsTests.cpp
void registerPrinterSetupTests(TestList& tests);    // printer/PrinterTests.cpp
void registerScanTests(TestList& tests);            // scan/ScanTests.cpp
void registerScannerLinkTests(TestList& tests);     // scanner/ScannerLinkTests.cpp
void registerScannerTests(TestList& tests);         // scanner/ScannerTests.cpp
void registerSettingsTests(TestList& tests);        // settings/SettingsTests.cpp
void registerDiskFaultTests(TestList& tests);       // storage/DiskFaultTests.cpp
void registerKillTests(TestList& tests);            // storage/KillTests.cpp
void registerStorageTests(TestList& tests);         // storage/StorageTests.cpp
void registerTmeTests(TestList& tests);             // tme/TmeTests.cpp
void registerTransferTests(TestList& tests);        // transfer/TransferTests.cpp
void registerUiTests(TestList& tests);              // ui/UiTests.cpp
void registerUpdateTests(TestList& tests);          // update/UpdateTests.cpp
void registerVendorTests(TestList& tests);          // vendor/VendorTests.cpp
void registerHttpTests(TestList& tests);            // web/HttpTests.cpp
void registerJsonTests(TestList& tests);            // web/JsonTests.cpp

}  // namespace inventatory_test
