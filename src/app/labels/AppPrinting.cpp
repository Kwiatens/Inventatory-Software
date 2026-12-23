// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - printing labels, and what the user is told about each job.
//
// A print action checks that a printer is configured, fills a PrinterJob and queues it. The main
// loop calls processPrinterWork() on every tick, which reports the finished job and starts the
// next. The queue and the worker thread are in PrinterJobs.

#include "App.h"

#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace inventatory {

using namespace std;

bool App::printSelectedLabel() {
  if (selectedItem() != nullptr) ensureInventoryIdentifiers(store_.items());
  const auto* item = selectedItem();
  if (item == nullptr) {
    setMessage("No item selected", 2);
    return false;
  }
  return printLabelForItem(*item, "Printed label for ", true);
}

bool App::printLabelForItem(const InventoryItem& item, const string& successPrefix, bool openSetupOnMissingPrinter) {
  if (!printerService_.hasConfiguredPrinter()) {
    setMessage("No printer configured", 3);
    if (openSetupOnMissingPrinter) {
      openPrinterSetup();
    }
    return false;
  }

  auto job = beginPrinterJob(PrinterJobKind::PrintItem);
  if (!job) return false;
  job->item = item;
  job->rackLocation = rackLocation(item, store_.racks());
  job->successPrefix = successPrefix;
  return queuePrinterJob(move(*job));
}

bool App::printSelectedRackPartLabel() {
  auto* item = selectedRackItem();
  if (item == nullptr) {
    setMessage("No part in this slot", 2);
    return false;
  }
  // Print the slot's own part, not the Stock selection, which is a sorted position.
  const auto itemId = item->id;
  ensureInventoryIdentifiers(store_.items());
  const auto* printable = store_.findById(itemId);
  if (printable == nullptr) {
    setMessage("Selected part is no longer available", 2);
    return false;
  }
  return printLabelForItem(*printable, "Printed label for ", true);
}

bool App::printSelectedRackLabel() {
  const auto* rack = selectedRack();
  if (rack == nullptr) {
    setMessage("No rack selected", 2);
    return false;
  }

  if (!printerService_.hasConfiguredPrinter()) {
    setMessage("No printer configured", 3);
    openPrinterSetup();
    return false;
  }

  auto job = beginPrinterJob(PrinterJobKind::PrintRack);
  if (!job) return false;
  job->rack = *rack;
  job->symbolStandard = settings_.symbolStandard;
  return queuePrinterJob(move(*job));
}

bool App::printWireLabel(const string& text) {
  if (!printerService_.hasConfiguredPrinter()) {
    setMessage("No printer configured", 3);
    openSettings(SettingsCategory::Printer);
    return false;
  }
  auto job = beginPrinterJob(PrinterJobKind::PrintWire);
  if (!job) return false;
  job->text = text;
  return queuePrinterJob(move(*job));
}

// The caller has checked that a printer is configured.
// Returns nullopt, with a message, if no job can start.
optional<PrinterJob> App::beginPrinterJob(PrinterJobKind kind) {
  const auto context = currentWorkspaceContext();
  if (context == nullptr) {
    setMessage("Printer unavailable while the workspace is changing", 4);
    return nullopt;
  }
  if (printerJobs_.running()) {
    setMessage("A printer job is already running; try again shortly", 3);
    return nullopt;
  }
  PrinterJob job;
  job.kind = kind;
  job.workspaceGeneration = context->generation;
  job.printerName = printerService_.configuredPrinter();
  return job;
}

bool App::queuePrinterJob(PrinterJob job) {
  if (!printerJobs_.add(move(job))) {
    setMessage("Printer request queue is full; try again shortly", 4);
    return false;
  }
  setMessage("Printer job queued", 3);
  return true;
}

void App::refreshPrinterState() {
  const auto context = currentWorkspaceContext();
  if (context == nullptr || printerJobs_.refreshPending(context->generation)) return;

  // Probing can block on the Windows spooler for seconds. Capture only the queue name; the
  // UI-tick worker publishes the result.
  PrinterJob job;
  job.kind = PrinterJobKind::Refresh;
  job.workspaceGeneration = context->generation;
  job.printerName = printerService_.configuredPrinter();
  if (!printerJobs_.add(move(job))) {
    printerCheck_ = {false, "Printer request queue is full"};
    setMessage("Printer request queue is full; try again shortly", 4);
    return;
  }
  printerCheck_ = {false, kPrinterCheckMessage};
  setMessage(kPrinterCheckMessage, 3);
  dirty_ = true;
}

bool App::enqueuePrinterProbe(const string& printerName) {
  const auto context = currentWorkspaceContext();
  if (context == nullptr || trim(printerName).empty()) return false;
  PrinterJob job;
  job.kind = PrinterJobKind::Probe;
  job.workspaceGeneration = context->generation;
  job.printerName = printerName;
  return printerJobs_.add(move(job));
}

void App::publishConfiguredPrinter() {
  const string name = printerService_.configuredPrinter();
  lock_guard<mutex> lock(quickLabelMutex_);
  configuredPrinterSnapshot_ = name;
}

void App::processPrinterWork() {
  if (const auto finished = printerJobs_.takeFinished()) finishPrinterJob(*finished);
  const auto context = currentWorkspaceContext();
  printerJobs_.startNext(context == nullptr ? 0 : context->generation);
}

// Shows the outcome of a job and logs a printed label.
void App::finishPrinterJob(const PrinterJobResult& result) {
  if (!workspaceIsCurrent(result.job.workspaceGeneration)) return;
  switch (result.job.kind) {
    case PrinterJobKind::Refresh:
      printerQueues_ = result.queues;
      printerCheck_ = result.check;
      if (!result.job.printerName.empty()) {
        const auto configuredName = toLower(trim(result.job.printerName));
        const auto it = find_if(printerQueues_.begin(), printerQueues_.end(), [&](const PrinterQueueInfo& entry) {
          return toLower(trim(entry.name)) == configuredName;
        });
        if (it != printerQueues_.end()) {
          printerSelection_ = static_cast<size_t>(distance(printerQueues_.begin(), it));
        }
      }
      if (printerSelection_ >= printerQueues_.size()) printerSelection_ = 0;
      if (!result.success && printerCheck_.message.empty()) {
        printerCheck_.message = result.error.empty() ? "Printer check failed" : result.error;
      }
      // Settings shows the result too. Keep a message that came after the check started, such as a restore.
      if (!messageVisible() || message_ == kPrinterCheckMessage) {
        setMessage(result.success ? (printerCheck_.ok ? "Printer check complete" : "Printer needs attention")
                                  : (printerCheck_.message.empty() ? "Printer check failed" : printerCheck_.message),
                   4);
      }
      break;
    case PrinterJobKind::Probe:
      printerCheck_ = result.check;
      setMessage(result.check.message.empty() ? (result.success ? "Printer is ready" : "Printer test failed")
                                              : result.check.message,
                 4);
      break;
    case PrinterJobKind::PrintItem:
      if (result.success) {
        logActivity("print", result.job.item.partName + " label printed");
        const bool saved = saveState();
        setMessage(saved ? result.job.successPrefix + result.job.item.partName
                         : result.job.successPrefix + result.job.item.partName +
                               "; activity not saved, press R to retry",
                   saved ? 3 : 6);
      } else {
        setMessage("Print failed: " + (result.error.empty() ? string("Printer failed") : result.error), 4);
      }
      break;
    case PrinterJobKind::PrintWire:
      if (result.success) {
        logActivity("print", "wire label printed");
        const bool saved = saveActivitiesChecked(false);
        if (result.job.quickLabel.has_value()) {
          storeQuickLabelPrintResult({result.job.quickLabel->request.requestId, "completed", "", "Label sent"},
                                     *result.job.quickLabel);
          setMessage(saved ? "Quick label sent" : "Quick label sent; activity not saved, press R to retry",
                     saved ? 3 : 6);
        } else {
          const auto message = result.job.successPrefix.empty() ? string("Wire label sent") : result.job.successPrefix;
          setMessage(saved ? message : message + "; activity not saved, press R to retry", saved ? 3 : 6);
        }
      } else {
        const auto error = result.error.empty() ? string("Printer failed") : result.error;
        if (result.job.quickLabel.has_value()) {
          storeQuickLabelPrintResult({result.job.quickLabel->request.requestId, "failed", "printer_failed", error},
                                     *result.job.quickLabel);
          setMessage("Quick label failed: " + error, 4);
        } else {
          setMessage(error, 4);
        }
      }
      break;
    case PrinterJobKind::PrintRack:
      if (result.success) {
        logActivity("print", result.job.rack.code + " rack label printed");
        const bool saved = saveState();
        const auto message = result.job.rack.code + " rack label sent";
        setMessage(saved ? message : message + "; activity not saved, press R to retry", saved ? 3 : 6);
      } else {
        setMessage("Print failed: " + (result.error.empty() ? string("Printer failed") : result.error), 4);
      }
      break;
  }
  dirty_ = true;
}

// Runs on the main loop before the workspace is replaced, so a finished job is logged to it.
void App::recordStoppedPrinterJob(const PrinterJobResult& result) {
  const bool sent = result.success;
  const bool workspaceCurrent = workspaceIsCurrent(result.job.workspaceGeneration);
  switch (result.job.kind) {
    case PrinterJobKind::PrintItem:
      if (sent && workspaceCurrent) {
        logActivity("print", result.job.item.partName + " label printed");
      }
      break;
    case PrinterJobKind::PrintRack:
      if (sent && workspaceCurrent) {
        logActivity("print", result.job.rack.code + " rack label printed");
      }
      break;
    case PrinterJobKind::PrintWire:
      if (sent && workspaceCurrent) logActivity("print", "wire label printed");
      if (!result.job.quickLabel.has_value()) break;
      if (sent) {
        storeQuickLabelPrintResult({result.job.quickLabel->request.requestId, "completed", "", "Label sent"},
                                   *result.job.quickLabel);
      } else {
        const auto error = result.error.empty() ? string("Printer failed") : result.error;
        storeQuickLabelPrintResult({result.job.quickLabel->request.requestId, "failed", "printer_failed", error},
                                   *result.job.quickLabel);
      }
      break;
    case PrinterJobKind::Refresh:
    case PrinterJobKind::Probe:
      // Only UI printer status, which the stopped workspace discards.
      break;
  }
}

void App::stopPrinterWork() {
  const auto stopped = printerJobs_.stop();
  if (stopped.finished) recordStoppedPrinterJob(*stopped.finished);
  const string interruptedRequestId = stopped.interrupted && stopped.interrupted->quickLabel
                                          ? stopped.interrupted->quickLabel->request.requestId
                                          : string();
  lock_guard<mutex> lock(quickLabelMutex_);
  for (auto& entry : quickLabelPrintResults_) {
    if (entry.second.result.status != "pending") continue;
    entry.second.result.status = "failed";
    if (!interruptedRequestId.empty() && entry.first == interruptedRequestId) {
      // The print may have reached the printer. "failed" is terminal: no re-send.
      entry.second.result.code = "cancelled";
      entry.second.result.message = "Printing was cancelled before the label was confirmed";
    } else {
      entry.second.result.code = "workspace_changed";
      entry.second.result.message = "Printing was cancelled while the workspace changed";
    }
  }
}

}  // namespace inventatory
