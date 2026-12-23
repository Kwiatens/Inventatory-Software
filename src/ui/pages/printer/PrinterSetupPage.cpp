// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Printer queue refresh and label printing.

#include "App.h"

#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <string>
#include <vector>

namespace inventatory {

using namespace std;

void App::openPrinterSetup() {
  openSettings(SettingsCategory::Printer);
  setMessage("Select the Zebra queue, then test and save it", 3);
}

PrinterQueueInfo* App::selectedPrinterQueue() {
  if (printerQueues_.empty()) {
    return nullptr;
  }
  printerSelection_ = min(printerSelection_, printerQueues_.size() - 1);
  return &printerQueues_[printerSelection_];
}

const PrinterQueueInfo* App::selectedPrinterQueue() const {
  if (printerQueues_.empty()) {
    return nullptr;
  }
  const auto index = min(printerSelection_, printerQueues_.size() - 1);
  return &printerQueues_[index];
}

}  // namespace inventatory
