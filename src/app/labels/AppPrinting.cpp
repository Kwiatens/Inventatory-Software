// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Printing labels, and what the user is told about each job.
//
// A print action checks that a printer is configured, fills a PrinterJob and queues it. The main
// loop calls processPrinterWork() on every tick, which reports the finished job and starts the
// next. The queue and the worker thread are in PrinterJobs.

#include "App.h"

#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>

namespace inventatory {

using namespace std;

bool App::printLabelForItem(const InventoryItem& item, const string& successPrefix, bool openSetupOnMissingPrinter,
                            bool byItself, size_t slot) {
  if (!printerService_.hasConfiguredPrinter()) {
    setMessage("Choose your label printer first", 3);
    if (openSetupOnMissingPrinter) {
      openPrinterSetup();
    }
    return false;
  }

  auto job = beginPrinterJob(PrinterJobKind::PrintItem);
  if (!job) return false;
  job->item = item;
  job->rackLocation = rackLocationAt(item, store_.racks(), slot);
  job->successPrefix = successPrefix;
  job->byItself = byItself;
  return queuePrinterJob(move(*job));
}

bool App::printSelectedRackLabel() {
  const auto* rack = selectedRack();
  if (rack == nullptr) {
    setMessage("Choose a rack first", 2);
    return false;
  }

  if (!printerService_.hasConfiguredPrinter()) {
    setMessage("Choose your label printer first", 3);
    openPrinterSetup();
    return false;
  }
  return printRackLabel(*rack);
}

// The caller has checked that a printer is configured.
bool App::printRackLabel(const InventatoryRack& rack, bool byItself) {
  auto job = beginPrinterJob(PrinterJobKind::PrintRack);
  if (!job) return false;
  job->rack = rack;
  job->byItself = byItself;
  job->symbolStandard = settings_.symbolStandard;
  return queuePrinterJob(move(*job));
}

bool App::printWireLabel(const string& text) {
  if (!printerService_.hasConfiguredPrinter()) {
    setMessage("Choose your label printer first", 3);
    openSettings("printer");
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
    setMessage("Your inventory is just being opened. Try again in a moment", 4);
    return nullopt;
  }
  if (printerJobs_.running()) {
    setMessage("The printer is still busy, try again in a moment", 3);
    return nullopt;
  }
  PrinterJob job;
  job.kind = kind;
  job.workspaceGeneration = context->generation;
  job.printerName = printerService_.configuredPrinter();
  return job;
}

// A label that prints by itself doesn't talk over a warning. The user has not asked about it.
bool App::keepsWarning(const PrinterJob& job) const {
  return job.byItself && messageVisible() &&
         (messageSeverity_ == UiMessageSeverity::Warning || messageSeverity_ == UiMessageSeverity::Error);
}

bool App::queuePrinterJob(PrinterJob job) {
  const bool quiet = keepsWarning(job);
  if (!printerJobs_.add(move(job))) {
    setMessage("The printer is still busy, try again in a moment", 4);
    return false;
  }
  if (!quiet) setMessage("Printing...", 3);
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
    printerCheck_ = {false, "The printer is still busy"};
    setMessage("The printer is still busy, try again in a moment", 4);
    return;
  }
  printerCheck_ = {false, "Checking the printer..."};
  dirty_ = true;
}

bool App::enqueuePrinterProbe(const string& printerName) {
  return enqueuePrinterJob(PrinterJobKind::Probe, printerName);
}

// For a printer that is chosen in Settings and not saved yet.
bool App::enqueuePrinterJob(PrinterJobKind kind, const string& printerName) {
  const auto context = currentWorkspaceContext();
  if (context == nullptr || trim(printerName).empty()) return false;
  PrinterJob job;
  job.kind = kind;
  job.workspaceGeneration = context->generation;
  job.printerName = printerName;
  return printerJobs_.add(move(job));
}

void App::publishConfiguredPrinter() { scannerLink_.setPrinter(printerService_.configuredPrinter()); }

void App::processPrinterWork() {
  if (const auto finished = printerJobs_.takeFinished()) finishPrinterJob(*finished);
  const auto context = currentWorkspaceContext();
  printerJobs_.startNext(context == nullptr ? 0 : context->generation);
  if (printerJobs_.running()) return;
  if (!waitingRackLabels_.empty()) {
    const auto [rackId, byItself] = waitingRackLabels_.front();
    waitingRackLabels_.erase(waitingRackLabels_.begin());
    for (const auto& rack : store_.racks())
      if (rack.id == rackId) printRackLabel(rack, byItself);
  } else if (!waitingLabels_.empty()) {
    const auto next = waitingLabels_.front();
    waitingLabels_.erase(waitingLabels_.begin());
    const auto* item = store_.findById(next.partId);
    if (item != nullptr && (!next.byItself || settings_.autoPrintScannedLabels)) {
      printLabelForItem(*item, next.byItself ? "Auto-printed label for " : "Printed label for ", false, next.byItself,
                        next.slot);
    }
  }
}

void App::printAllLabels(const InventoryItem& item, bool openSetupOnMissingPrinter) {
  if (!printLabelForItem(item, "Printed label for ", openSetupOnMissingPrinter)) return;
  // The others wait until the printer is free again.
  for (size_t slot = 1; slot <= item.moreSlots.size(); ++slot) waitingLabels_.push_back({item.id, slot, false});
}

void App::queueSlotLabels(const InventoryItem& item) {
  for (size_t slot = 0; slot <= item.moreSlots.size(); ++slot) waitingLabels_.push_back({item.id, slot});
}

void App::openPrinterSetup() {
  openSettings("printer");
  setMessage("Choose your label printer first", 5, UiMessageSeverity::Warning);
}

// Shows the outcome of a job and logs a printed label.
void App::finishPrinterJob(const PrinterJobResult& result) {
  if (!workspaceIsCurrent(result.job.workspaceGeneration)) return;
  switch (result.job.kind) {
    case PrinterJobKind::Refresh:
      printerQueues_ = result.queues;
      printerCheck_ = result.check;
      if (!result.success && printerCheck_.message.empty()) {
        printerCheck_.message = result.error.empty() ? "The printer didn't answer" : result.error;
      }
      break;
    case PrinterJobKind::Probe:
      printerCheck_ = result.check;
      setMessage(result.check.message.empty()
                     ? (result.success ? "Printer is ready" : "The printer didn't answer")
                     : result.job.printerName + ": " + printerStatusWords(result.check.message),
                 4);
      break;
    case PrinterJobKind::PrintTest:
      printerCheck_ = result.check;
      if (!result.success) {
        setMessage("Test label not printed: " +
                       (result.error.empty() ? string("the printer gave no reason") : result.error),
                   6, UiMessageSeverity::Error);
      } else if (!result.check.ok) {
        // The system takes the label and keeps it until the printer is back.
        setMessage("The printer is " + printerStatusWords(result.check.message) + ", so the test label waits", 7,
                   UiMessageSeverity::Warning);
      } else {
        setMessage("Test label sent to " + result.job.printerName, 4);
      }
      break;
    case PrinterJobKind::PrintItem:
      if (result.success) {
        logActivity("print", result.job.item.partName + " label printed");
        const bool saved = saveState();
        if (saved && keepsWarning(result.job)) break;
        setMessage(saved ? result.job.successPrefix + result.job.item.partName
                         : result.job.successPrefix + result.job.item.partName +
                               ", but it isn't in your history yet. Press R to try again",
                   saved ? 3 : 6);
      } else {
        setMessage("Couldn't print it: " + (result.error.empty() ? string("the printer gave no reason") : result.error),
                   4);
      }
      break;
    case PrinterJobKind::PrintWire:
      if (result.success) {
        logActivity("print", "wire label printed");
        const bool saved = saveActivitiesChecked(false);
        if (result.job.quickLabel.has_value()) {
          scannerLink_.quickLabelEnded(*result.job.quickLabel, true, {});
          setMessage(saved ? "Quick label sent"
                           : "Quick label sent, but it isn't in your history yet. Press R to try again",
                     saved ? 3 : 6);
        } else {
          const auto message = result.job.successPrefix.empty() ? string("Wire label sent") : result.job.successPrefix;
          setMessage(saved ? message : message + ", but it isn't in your history yet. Press R to try again",
                     saved ? 3 : 6);
        }
      } else {
        const auto error = result.error.empty() ? string("the printer gave no reason") : result.error;
        if (result.job.quickLabel.has_value()) {
          scannerLink_.quickLabelEnded(*result.job.quickLabel, false, error);
          setMessage("Couldn't print the label: " + error, 4);
        } else {
          setMessage("Couldn't print the label: " + error, 4);
        }
      }
      break;
    case PrinterJobKind::PrintRack:
      if (result.success) {
        logActivity("print", result.job.rack.code + " rack label printed");
        const bool saved = saveState();
        if (saved && keepsWarning(result.job)) break;
        const auto message = "Label sent for " + result.job.rack.code;
        setMessage(saved ? message : message + ", but it isn't in your history yet. Press R to try again",
                   saved ? 3 : 6);
      } else {
        setMessage("Couldn't print it: " + (result.error.empty() ? string("the printer gave no reason") : result.error),
                   4);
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
      if (result.job.quickLabel.has_value()) {
        scannerLink_.quickLabelEnded(*result.job.quickLabel, sent,
                                     result.error.empty() ? string("the printer gave no reason") : result.error);
      }
      break;
    case PrinterJobKind::Refresh:
    case PrinterJobKind::Probe:
    case PrinterJobKind::PrintTest:
      // Only UI printer status, which the stopped workspace discards.
      break;
  }
}

void App::stopPrinterWork() {
  const auto stopped = printerJobs_.stop();
  if (stopped.finished) recordStoppedPrinterJob(*stopped.finished);
  scannerLink_.printingStopped(stopped.interrupted && stopped.interrupted->quickLabel
                                   ? stopped.interrupted->quickLabel->request.requestId
                                   : string());
}

}  // namespace inventatory
