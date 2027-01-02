// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

// Printer jobs, one at a time and off the main loop.
//
//   add()           any thread: puts a job in the queue
//   takeFinished()  main loop, every tick: the job that has just ended, if any
//   startNext()     main loop, every tick: starts the oldest waiting job when none is running
//   stop()          main loop: the workspace changes or the app closes
//
// A spooler call can block for many seconds, so every job runs on its own thread, with its own
// LabelPrinterService and a copy of all it prints. stop() never waits for that thread. The two
// share only a Slot: the thread sees `cancelled` there and drops its result.
//
// What the user is told about a finished job is in AppPrinting.cpp.

#include "app/labels/QuickLabelPrint.h"
#include "app/workspace/WorkspaceContext.h"
#include "core/inventory/Inventory.h"
#include "core/settings/AppSettings.h"
#include "label_printer/core/LabelPrinter.h"

#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace inventatory {

enum class PrinterJobKind { Refresh, Probe, PrintItem, PrintWire, PrintRack, PrintTest };

struct PrinterJob {
  PrinterJobKind kind = PrinterJobKind::Refresh;
  WorkspaceGeneration workspaceGeneration = 0;
  std::string printerName;
  InventoryItem item;
  InventatoryRack rack;
  std::string text;
  std::string rackLocation;
  // Saved setting, captured when the rack label job is queued.
  SymbolStandard symbolStandard = SymbolStandard::Eu;
  std::string successPrefix;
  bool byItself = false;  // nobody pressed a key for it
  // Set when the Scan R1 asked for a quick label.
  std::optional<QuickLabelPrintCacheIdentity> quickLabel;
};

struct PrinterJobResult {
  PrinterJob job;
  std::vector<PrinterQueueInfo> queues;
  PrinterCheckResult check;
  bool success = false;
  std::string error;
};

// Does the job on the calling thread, with a LabelPrinterService of its own.
PrinterJobResult runPrinterJob(const PrinterJob& job);

class PrinterJobs {
 public:
  static constexpr std::size_t kQueueLimit = 32;
  using Run = std::function<PrinterJobResult(const PrinterJob&)>;

  // Tests pass their own `run`, so no printer is needed.
  explicit PrinterJobs(Run run = runPrinterJob) : run_(std::move(run)) {}

  // Any thread. False if the queue is full.
  bool add(PrinterJob job);

  // Everything below is for the main loop only.
  bool running() const { return slot_ != nullptr; }
  // A printer check for this workspace is waiting or running.
  bool refreshPending(WorkspaceGeneration generation) const;
  std::optional<PrinterJobResult> takeFinished();
  // Jobs that were queued in another workspace are dropped.
  void startNext(WorkspaceGeneration current);

  struct Stopped {
    std::optional<PrinterJobResult> finished;  // ended, but not taken yet
    std::optional<PrinterJob> interrupted;     // may or may not have reached the printer
  };
  // Forgets all waiting jobs and lets go of the running one.
  Stopped stop();

 private:
  struct Slot {
    std::mutex mutex;
    std::optional<PrinterJobResult> result;
    bool cancelled = false;
  };

  Run run_;
  mutable std::mutex queueMutex_;  // guards queue_
  std::deque<PrinterJob> queue_;
  std::shared_ptr<Slot> slot_;       // of the running job; shared with its thread
  std::optional<PrinterJob> active_;  // the running job
};

}  // namespace inventatory
