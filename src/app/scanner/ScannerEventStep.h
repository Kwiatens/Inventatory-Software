// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

// Inventatory - one step of the Scan R1 event inbox, without the App.
//
// The background service writes scanner events to the inbox table in inventory.db. The
// foreground takes them one at a time: App::processDeviceSyncEvents() decides when to look and
// runs runScannerEventStep(), which decides whether the oldest event may be applied now, asks
// planScannerEvent() what the event does to a copy of the inventory, and commits the copy and the
// event result in one transaction. Tests call the same functions with a real database, so the
// guard against unsaved edits and the retry back-off are checked in the code the application runs.
//
// One event, in order:
//   1. scannerStepDue()       wait out a back-off, else look when hinted or every 5 s
//   2. runScannerEventStep()  oldest pending event; wait if the live inventory has unsaved edits
//   3. planScannerEvent()     the new quantity and the scanner's answer, in memory only
//   4. runScannerEventStep()  one transaction: rows, movement, history, event result
//   5. the App               queues follow-ups and publishes the committed inventory

#include "core/inventory/Inventory.h"
#include "core/scanner/InventatoryScanProtocol.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>

namespace inventatory {

enum class ScannerEventOutcome {
  NothingPending,  // the inbox is empty
  WaitingForSave,  // the live inventory has unsaved edits: nothing was applied or written
  MissingDevice,   // the oldest event has no device identity: it stays pending
  CommitFailed,    // the transaction failed: nothing was written, the event stays pending
  Committed,       // inventory, stock movement, history and event result are on disk together
};

// Supplier lookups and a label the App may start after a commit, never before.
struct ScannerEventFollowUp {
  std::string itemId;
  bool created = false;
  std::string digiKeyProductNumber;
  std::string tmeSymbol;
  std::string mouserPartNumber;
  std::string mouserManufacturer;
};

// Back-off after a failed scanner commit, owned by the foreground thread.
struct ScannerRetryState {
  int consecutiveFailures = 0;
  std::chrono::steady_clock::time_point retryAfter{};
  std::uint64_t workspaceGeneration = 0;  // the workspace the failure happened in
};

// What one event does to the inventory, worked out in memory. Nothing is written.
struct ScannerEventPlan {
  InventoryStore candidate;       // `live` with the event applied; unchanged if the event is refused
  DeviceSyncResult result;        // what the scanner is told
  ScannerEventFollowUp followUp;  // what the App may start once `candidate` is committed
};

struct ScannerEventStep {
  ScannerEventOutcome outcome = ScannerEventOutcome::NothingPending;
  DeviceSyncResult result;      // what the scanner is told; set for CommitFailed and Committed
  InventoryStore committed;     // the inventory now on disk; set only for Committed
  ScannerEventFollowUp followUp;  // set only for Committed
};

// True while the back-off after a failed commit has not run out, whatever workspace it came from.
bool scannerRetryWaiting(const ScannerRetryState& retry, std::chrono::steady_clock::time_point now);

// True if the last failure happened in `workspaceGeneration`, the workspace open now. Generation
// zero means no workspace and never matches, so a leftover back-off cannot hold it.
bool scannerRetryInWorkspace(const ScannerRetryState& retry, std::uint64_t workspaceGeneration);

// Decides whether App::processDeviceSyncEvents() runs a step now. While the back-off from a
// failure in the open workspace (`workspaceGeneration`) runs it waits and leaves `hint` set.
// Otherwise it runs when `hint` was set (other threads set it when an event arrives; it is
// consumed here) or when the 5 s safety poll is due, and then records `now` in `lastPoll`.
bool scannerStepDue(const ScannerRetryState& retry, std::uint64_t workspaceGeneration, std::atomic<bool>& hint,
                    std::chrono::steady_clock::time_point& lastPoll, std::chrono::steady_clock::time_point now);

// Called after each step. A committed event may have more behind it, and a failed one must be
// retried when its back-off ends rather than at the next 5 s poll, so both set `hint` again.
void scannerStepFinished(ScannerEventOutcome outcome, std::atomic<bool>& hint);

// Plans the change on a copy without writing to disk or starting lookups or printing.
// Planning can read the clock and generate IDs. Use the committed plan for follow-ups,
// since planning the same event again can produce a different item ID.
ScannerEventPlan planScannerEvent(const DeviceSyncEvent& event, const InventoryStore& live);

// Takes the oldest pending event in `inventoryPath` and handles it against `live`, the inventory
// the user sees. `saved` is the inventory as last saved, or nullptr if that is unknown. A failed
// commit records the back-off in `retry`, counted from the first failure in this workspace; a
// successful one clears it.
ScannerEventStep runScannerEventStep(const std::filesystem::path& inventoryPath, const InventoryStore& live,
                                     const InventoryStore* saved, ScannerRetryState& retry,
                                     std::chrono::steady_clock::time_point now,
                                     std::uint64_t workspaceGeneration);

}  // namespace inventatory
