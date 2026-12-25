// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

// The one place where the Scan R1 server's threads and the main loop meet.
//
// LocalHttpServer calls handleSync() on its own threads while the main loop draws and edits. Those
// threads see this class, inventory.db, the printer queue and the firmware courier. They never see
// the App. The App puts in what a scanner may ask for, and takes out what a scanner has sent.
//
// A scan, from the scanner to the stock and back:
//   1. handleSync()                    writes the scan to the inbox in inventory.db. Only then does
//                                      the reply accept it, and the scanner may forget it
//   2. inboxHint()                     tells the main loop to look
//   3. App::processDeviceSyncEvents()  applies the oldest scan: new count, movement, history and the
//                                      scanner's answer in one transaction (ScannerEventStep.h)
//   4. handleSync()                    the next contact carries the answer, until the scanner says
//                                      that it has shown it

#include "app/labels/PrinterJobs.h"
#include "app/labels/QuickLabelPrint.h"
#include "app/workspace/WorkspaceContext.h"
#include "core/scanner/InventatoryScanProtocol.h"
#include "platform/scanner/ScanFirmwareCourier.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace inventatory {

// What a contact said about the scanner itself, and the workspace it was meant for.
struct ScannerContact {
  DeviceStatusReport report;
  WorkspaceGeneration workspaceGeneration = 0;
};

class ScannerLink {
 public:
  // Both must outlive the link. They have locks of their own.
  ScannerLink(PrinterJobs& printer, const ScanFirmwareCourier& firmware) : printer_(printer), firmware_(firmware) {}

  // Server threads. One contact: takes scans and acknowledgments, answers the scanner's questions.
  // False, with `error`, if the scans could not be stored: the scanner keeps them.
  bool handleSync(const DeviceSyncRequest& request, DeviceSyncResponse& response, std::string& error);

  // Everything below is for the main loop.

  // What the scanner may ask for. The quick-label results stay: a scanner that did not hear the end of
  // its label asks again after the folder or the pairing has changed, and must not get a second one.
  void openWorkspace(std::shared_ptr<const WorkspaceContext> workspace);
  void setQuickLabels(std::vector<std::string> presets, std::uint32_t revision);
  void setPrinter(std::string name);

  // What the scanner has sent.
  std::vector<ScannerContact> takeContacts();
  void dropContacts();
  // True once after new scans were stored, so that the list on screen is read again.
  bool takeScansArrived() { return scansArrived_.exchange(false); }
  // Set when the inbox may hold a scan that can be applied now. See scannerStepDue().
  std::atomic<bool>& inboxHint() { return inboxHint_; }

  // A quick label the scanner asked for has been printed, or not. The scanner hears it on its next poll.
  void quickLabelEnded(const QuickLabelPrintCacheIdentity& label, bool printed, const std::string& error);
  // PrinterJobs::stop() was called: no label that still waits will print. The one that was being
  // printed is named, since it may have reached the printer.
  void printingStopped(const std::string& interruptedRequestId);

 private:
  struct QuickLabelEntry {
    QuickLabelPrintCacheIdentity identity;
    DeviceQuickLabelPrintResult result;
  };

  DeviceQuickLabelPrintResult printQuickLabel(const DeviceQuickLabelPrintRequest& request, const std::string& deviceId,
                                              const WorkspaceContext& workspace);
  void storeQuickLabelResult(const DeviceQuickLabelPrintResult& result, const QuickLabelPrintCacheIdentity& identity);

  PrinterJobs& printer_;
  const ScanFirmwareCourier& firmware_;
  std::atomic<bool> inboxHint_{true};
  std::atomic<bool> scansArrived_{false};

  // Guards everything below. Never held during a database, network or printer call.
  std::mutex mutex_;
  std::shared_ptr<const WorkspaceContext> workspace_;
  std::vector<std::string> quickLabels_;
  std::uint32_t quickLabelRevision_ = 1;
  std::string printerName_;
  std::vector<ScannerContact> contacts_;
  std::unordered_map<std::string, QuickLabelEntry> quickLabelResults_;  // by request id
  std::deque<std::string> quickLabelOrder_;                             // the same ids, oldest first
};

}  // namespace inventatory
