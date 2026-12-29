// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// A stand-in for the printer, and readers for a finished label.
#pragma once

#include "label_printer/core/LabelPrinter.h"
#include "label_printer/core/LabelPrinterPrivate.h"

#include <string>
#include <vector>

namespace inventatory_test {

using inventatory::label_printer_detail::estimateFont0Width;
using inventatory::label_printer_detail::fitFont0Text;
using inventatory::label_printer_detail::labelTileValue;

// Two printers. It remembers the last job and accepts jobs only for the configured printer.
class MockPrinterBackend final : public inventatory::PrinterBackend {
 public:
  std::vector<inventatory::PrinterQueueInfo> enumeratePrinters() const override { return printers_; }

  inventatory::PrinterCheckResult probePrinter(const std::string& printerName) const override {
    if (printerName == configuredName_) {
      return {true, "Ready"};
    }
    return {false, "Queue not found"};
  }

  bool sendRawJob(const std::string& printerName, const std::string& jobName, const std::string& zpl,
                  std::string* error) const override {
    lastPrinterName_ = printerName;
    lastJobName_ = jobName;
    lastZpl_ = zpl;
    if (printerName != configuredName_) {
      if (error != nullptr) {
        *error = "Wrong printer";
      }
      return false;
    }
    return true;
  }

  std::vector<inventatory::PrinterQueueInfo> printers_ = {
      {"ZDesigner LP 2824 Plus (ZPL)", "ZDesigner", "USB001", "Ready", true, true},
      {"Microsoft Print to PDF", "Microsoft", "PORTPROMPT:", "Ready", false, true},
  };
  std::string configuredName_ = "ZDesigner LP 2824 Plus (ZPL)";
  mutable std::string lastPrinterName_;
  mutable std::string lastJobName_;
  mutable std::string lastZpl_;
};

// The value under a caption on the label, or nothing.
std::string labelTile(const inventatory::InventatoryLabelPlan& plan, const std::string& caption);

}  // namespace inventatory_test
