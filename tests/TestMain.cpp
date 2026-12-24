// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The core test runner: collects the tests of every test file, selects them from the command line
// and runs them one at a time in this process.

#include "support/TestSupport.h"
#include "support/TestRegistry.h"

using namespace inventatory_test;

namespace {

// Test files in run order. See TestRegistry.h.
constexpr void (*kTestFiles[])(TestList&) = {
    registerAppTests,
    registerBomMatchingTests,
    registerBomPickerTests,
    registerBomProjectTests,
    registerBomReadingTests,
    registerCredentialTests,
    registerDigiKeyTests,
    registerCommitTests,
    registerHistoryTests,
    registerCsvReaderTests,
    registerDigiKeyImportTests,
    registerInventorySearchTests,
    registerInventoryTests,
    registerPhysicalValueTests,
    registerStorageLocationTests,
    registerLabelTests,
    registerPartDescriptorTests,
    registerMouserTests,
    registerPlatformTests,
    registerPrinterTests,
    registerPrinterSetupTests,
    registerScanTests,
    registerScannerLinkTests,
    registerScannerTests,
    registerSettingsTests,
    registerStorageTests,
    registerTmeTests,
    registerTransferTests,
    registerUiTests,
    registerUpdateTests,
    registerVendorTests,
};

std::string testLabel(const TestCase& test) { return test.area + "/" + test.name; }

std::string lowerAscii(std::string text) {
  for (char& ch : text) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  return text;
}

void printUsage(std::ostream& out, const char* program) {
  out << "Usage: " << program << " [--list] [--list-areas] [--area <area>] [--filter <substring>] [--help]\n"
      << "  --list              print every test as area/name and exit\n"
      << "  --list-areas        print every area once and exit\n"
      << "  --area <area>       run only the tests of this area (exact name, as CTest does)\n"
      << "  --check-areas <a,b> fail if a registered area is missing from this comma-separated list\n"
      << "  --filter <text>     run only tests whose area/name contains <text> (case-insensitive)\n"
      << "  --help              show this text\n"
      << "With no arguments every test runs, in the registered order.\n";
}

}  // namespace

int main(int argc, char** argv) {
  bool listOnly = false;
  bool listAreas = false;
  std::string area;
  std::optional<std::string> expectedAreas;
  bool reverseOrder = false;  // Hidden: runs the selection backwards to expose order dependence.
  std::string filter;
  for (int index = 1; index < argc; ++index) {
    const std::string argument = argv[index];
    if (argument == "--list") {
      listOnly = true;
    } else if (argument == "--list-areas") {
      listAreas = true;
    } else if (argument == "--area" && index + 1 < argc) {
      area = argv[++index];
    } else if (argument == "--check-areas" && index + 1 < argc) {
      expectedAreas = argv[++index];
    } else if (argument == "--reverse") {
      reverseOrder = true;
    } else if (argument == "--filter" && index + 1 < argc) {
      filter = argv[++index];
    } else if (argument.rfind("--filter=", 0) == 0) {
      filter = argument.substr(std::string("--filter=").size());
    } else if (argument == "--help" || argument == "-h") {
      printUsage(std::cout, argv[0]);
      return 0;
    } else {
      std::cerr << "Unknown or incomplete argument: " << argument << '\n';
      printUsage(std::cerr, argv[0]);
      return 2;
    }
  }

  TestList registered;
  for (const auto registerFile : kTestFiles) registerFile(registered);

  // Two tests with one name cannot be told apart in a filter or a failure message.
  std::set<std::string> seen;
  for (const TestCase& test : registered.tests()) {
    if (!seen.insert(testLabel(test)).second) {
      std::cerr << "Two tests are registered as " << testLabel(test) << '\n';
      return 2;
    }
  }

  // CTest runs one case per area found in the sources (CMakeLists.txt). This catches an area that
  // the scan missed, which would then run only in the full run.
  if (expectedAreas.has_value()) {
    std::set<std::string> expected;
    std::stringstream list(*expectedAreas);
    for (std::string name; std::getline(list, name, ',');) expected.insert(name);
    bool complete = true;
    for (const TestCase& test : registered.tests()) {
      if (expected.count(test.area) == 0) {
        std::cerr << "Area " << test.area << " has no CTest case (test " << testLabel(test) << ")\n";
        complete = false;
        expected.insert(test.area);
      }
    }
    return complete ? 0 : 1;
  }

  if (listAreas) {
    std::set<std::string> areas;
    for (const TestCase& test : registered.tests()) areas.insert(test.area);
    for (const std::string& name : areas) std::cout << name << '\n';
    return 0;
  }

  const std::string needle = lowerAscii(filter);
  std::vector<const TestCase*> selected;
  for (const TestCase& test : registered.tests()) {
    if (!area.empty() && test.area != area) continue;
    if (needle.empty() || lowerAscii(testLabel(test)).find(needle) != std::string::npos) selected.push_back(&test);
  }
  if (listOnly) {
    for (const TestCase* test : selected) std::cout << testLabel(*test) << '\n';
    return 0;
  }
  if (selected.empty() && !area.empty() && filter.empty()) {
    // CMake finds areas in the sources; an area whose tests are all for another platform is empty here.
    std::cout << "No tests in area " << area << " on this platform: SKIPPED\n";
    return 77;  // CTest SKIP_RETURN_CODE
  }
  if (selected.empty()) {
    std::cerr << "No test matches the filter \"" << filter << "\"; use --list to see the names\n";
    return 2;
  }
  if (reverseOrder) std::reverse(selected.begin(), selected.end());

#ifndef _WIN32
  // Point HOME and the XDG directories at the private temp root, so no test touches real ones.
  const auto isolatedHome = testTempRoot() / "home";
  const struct {
    const char* name;
    std::filesystem::path value;
  } isolatedEnvironment[] = {{"HOME", isolatedHome},
                             {"XDG_CONFIG_HOME", isolatedHome / ".config"},
                             {"XDG_DATA_HOME", isolatedHome / ".local" / "share"},
                             {"XDG_CACHE_HOME", isolatedHome / ".cache"}};
  for (const auto& variable : isolatedEnvironment) {
    std::filesystem::create_directories(variable.value);
    assert(setenv(variable.name, variable.value.c_str(), 1) == 0);
  }
#endif

  // The labels must outlive the loop: a failing assert reads the current one from any thread.
  std::vector<std::string> labels;
  labels.reserve(selected.size());
  for (const TestCase* test : selected) labels.push_back(testLabel(*test));
  for (size_t index = 0; index < selected.size(); ++index) {
    currentTestLabel().store(labels[index].c_str());
    std::cout << "[ RUN  ] " << labels[index] << std::endl;
    const auto began = std::chrono::steady_clock::now();
    selected[index]->run();
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began);
    std::cout << "[  OK  ] " << labels[index] << " (" << elapsed.count() << " ms)" << std::endl;
  }
  currentTestLabel().store("(finished)");

  if (skippedLocaleTests > 0) {
    std::cout << "Inventatory core tests passed, but " << skippedLocaleTests
              << " locale test(s) were SKIPPED: no comma-decimal locale is installed\n";
    return 77;  // CTest SKIP_RETURN_CODE
  }
  if (skippedKeyringTests > 0) {
    std::cout << "Inventatory core tests passed, but " << skippedKeyringTests
              << " keyring test group(s) were SKIPPED: no unlocked keyring available\n";
    return 77;  // CTest SKIP_RETURN_CODE
  }
  std::cout << "Inventatory core tests passed (" << selected.size() << " tests)\n";
  return 0;
}
