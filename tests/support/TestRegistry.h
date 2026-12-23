// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// How the core test program finds its tests.
//
// Every test file ends with one register...Tests() function that adds its tests, in the order
// they should run, with an area and a name. The runner (TestMain.cpp) calls those functions in
// the order of kTestFiles below. The full name of a test is "area/name"; `--list` prints them
// and `--area <area>` runs one area. CMake runs each area as its own CTest case.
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

// One per test file, defined at the end of that file.
void registerHistoryTests(TestList& tests);    // history/HistoryRowsTests.cpp
void registerPrinterTests(TestList& tests);    // printer/PrinterJobsTests.cpp
void registerScannerTests(TestList& tests);    // scanner/ScannerTests.cpp
void registerScannerLinkTests(TestList& tests);  // scanner/ScannerLinkTests.cpp
void registerRemainingTests(TestList& tests);  // inventatory_tests.cpp, until its areas move out

}  // namespace inventatory_test
