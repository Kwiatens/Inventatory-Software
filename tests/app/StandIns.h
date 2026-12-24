// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Stand-ins for the parts of the computer that App reaches: the keyring, the printer and the entry
// that starts the background service. The tests of App are linked with these instead of the real
// ones, so they never read a real password, print a real label or change the desktop.
#pragma once

#include <map>
#include <string>
#include <vector>

namespace inventatory_test {

struct Keyring {
  std::map<std::string, std::string> secrets;
  bool locked = false;
};
Keyring& keyring();

struct Printer {
  std::vector<std::string> jobs;  // What was sent, oldest first. A job that failed is here too.
  bool jammed = false;            // Every job fails while this is set.
};
Printer& printer();
inline constexpr const char* kTestPrinterName = "Test label printer";

// Empty keyring, working printer. AppDriver calls it, so no test sees what another one left.
void resetStandIns();

}  // namespace inventatory_test
