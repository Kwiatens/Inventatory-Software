// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Runs every file of tests/fuzz/<target>/ through its readers. It finds nothing new, but an input that
// has broken a reader once can never do it again. A failure prints the name of the file.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "fuzz/FuzzTargets.h"
#include "support/TestRegistry.h"

#include <fstream>

using namespace inventatory_test;
using namespace std;

namespace {

void testFuzzReplay() {
  for (const auto& target : fuzzTargets()) {
    size_t files = 0;
    for (const auto& entry : filesystem::directory_iterator(filesystem::path(INVENTATORY_FUZZ_FOLDER) / target.name)) {
      setTestNote(entry.path().u8string());
      ifstream file(entry.path(), ios::binary);
      const string input((istreambuf_iterator<char>(file)), istreambuf_iterator<char>());
      target.run(input);
      ++files;
    }
    assert(files > 0);
  }
}

}  // namespace

void inventatory_test::registerFuzzReplayTests(TestList& tests) { tests.add("fuzz", "FuzzReplay", testFuzzReplay); }
