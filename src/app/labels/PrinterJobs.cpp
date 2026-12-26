// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "app/labels/PrinterJobs.h"

#include <algorithm>
#include <thread>
#include <utility>

namespace inventatory {

using namespace std;

PrinterJobResult runPrinterJob(const PrinterJob& job) {
  PrinterJobResult result;
  LabelPrinterService printer;
  printer.setConfiguredPrinter(job.printerName);
  switch (job.kind) {
    case PrinterJobKind::Refresh:
      result.queues = printer.enumeratePrinters();
      result.check = printer.probeConfiguredPrinter();
      result.success = true;
      break;
    case PrinterJobKind::Probe:
      result.check = printer.probeConfiguredPrinter();
      result.success = result.check.ok;
      result.error = result.check.message;
      break;
    case PrinterJobKind::PrintTest:
      result.check = printer.probeConfiguredPrinter();
      result.success = printer.printWireLabel("TEST", &result.error);
      break;
    case PrinterJobKind::PrintItem:
      result.success = printer.printItemLabel(job.item, &result.error, job.rackLocation);
      break;
    case PrinterJobKind::PrintWire:
      result.success = printer.printWireLabel(job.text, &result.error);
      break;
    case PrinterJobKind::PrintRack:
      result.success = printer.printRackLabel(job.rack, &result.error, job.symbolStandard);
      break;
  }
  return result;
}

bool PrinterJobs::add(PrinterJob job) {
  lock_guard<mutex> lock(queueMutex_);
  if (queue_.size() >= kQueueLimit) return false;
  queue_.push_back(move(job));
  return true;
}

bool PrinterJobs::refreshPending(WorkspaceGeneration generation) const {
  if (active_ && active_->kind == PrinterJobKind::Refresh) return true;
  lock_guard<mutex> lock(queueMutex_);
  return any_of(queue_.begin(), queue_.end(), [&](const PrinterJob& job) {
    return job.kind == PrinterJobKind::Refresh && job.workspaceGeneration == generation;
  });
}

optional<PrinterJobResult> PrinterJobs::takeFinished() {
  if (slot_ == nullptr) return nullopt;
  optional<PrinterJobResult> finished;
  {
    lock_guard<mutex> lock(slot_->mutex);
    finished = move(slot_->result);
  }
  if (!finished) return nullopt;
  finished->job = move(*active_);
  slot_.reset();
  active_.reset();
  return finished;
}

void PrinterJobs::startNext(WorkspaceGeneration current) {
  if (running()) return;
  {
    lock_guard<mutex> lock(queueMutex_);
    while (!queue_.empty() && !workspaceGenerationMatches(current, queue_.front().workspaceGeneration)) {
      queue_.pop_front();
    }
    if (queue_.empty()) return;
    active_ = move(queue_.front());
    queue_.pop_front();
  }
  slot_ = make_shared<Slot>();
  try {
    thread([slot = slot_, run = run_, job = *active_] {
      PrinterJobResult result;
      try {
        result = run(job);
      } catch (...) {
        result.success = false;
        result.error = "Printer operation failed unexpectedly";
      }
      lock_guard<mutex> lock(slot->mutex);
      if (!slot->cancelled) slot->result = move(result);
    }).detach();
  } catch (...) {
    // The job still ends with a result, so a scanner that waits for its label gets an answer.
    PrinterJobResult result;
    result.error = "Printer worker could not be started";
    lock_guard<mutex> lock(slot_->mutex);
    slot_->result = move(result);
  }
}

PrinterJobs::Stopped PrinterJobs::stop() {
  {
    lock_guard<mutex> lock(queueMutex_);
    queue_.clear();
  }
  Stopped stopped;
  if (running()) {
    // One lock: the job either ended before this or its result is dropped.
    lock_guard<mutex> lock(slot_->mutex);
    slot_->cancelled = true;
    stopped.finished = move(slot_->result);
  }
  slot_.reset();
  if (stopped.finished) {
    stopped.finished->job = move(*active_);
  } else {
    stopped.interrupted = move(active_);
  }
  active_.reset();
  return stopped;
}

}  // namespace inventatory
