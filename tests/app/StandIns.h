// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Stand-ins for the parts of the computer that App reaches: the keyring, the printer, file dialogs,
// the browser, the clipboard, the stores' web services, Bluetooth, the announcement on the network and
// the entry that starts the background service. The tests of App are linked with these instead of the real ones, so they never read a real
// password, print a real label, open a window, go online or change the desktop.
#pragma once

#include "platform/scanner/BleProvisioningService.h"

#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace inventatory_test {

struct Keyring {
  std::map<std::string, std::string> secrets;
  bool locked = false;
  bool missing = false;   // A computer without a keyring.
  int refusedWrites = 0;  // A real keyring asks for its password each time.
  int questions = 0;      // How often a locked keyring asked for its password to read something.
};
Keyring& keyring();

// What was sent to the printer, oldest first. A copy, because the app prints on a thread of its own.
std::vector<std::string> printedLabels();
inline constexpr const char* kTestPrinterName = "Test label printer";

struct Desktop {
  // What the user picks in the next file or folder dialog. Empty means that no dialog can open, and
  // the app asks to type the path.
  std::filesystem::path pick;
  // Typed while that dialog was open. The app has not read it from the terminal yet.
  std::string typedBehindWindow;
  std::vector<std::string> openedPages;
  std::vector<std::string> printers = {kTestPrinterName};
};
Desktop& desktop();

struct Web {
  // The answer of a store to a request, as JSON. Empty means that the store cannot be reached, which
  // is also what every request gets while this is not set. It runs on the thread that asks.
  std::function<std::string(const std::string& url, const std::string& body)> answer;
};
Web& web();
// How many requests went to a store.
int webRequests();

struct Bluetooth {
  std::vector<inventatory::BleSetupDevice> nearby;  // scanners that wait for their setup
  inventatory::BleProvisioningOutcome outcome = inventatory::BleProvisioningOutcome::Succeeded;
  // What the scanner was given last. Read it when the setup is over: it runs on a thread of its own.
  inventatory::BleProvisioningRequest received;
};
Bluetooth& bluetooth();

// Empty keyring, working printer, no dialogs, no network, no scanner nearby. AppDriver calls it, so no test sees what another one left.
void resetStandIns();

}  // namespace inventatory_test
