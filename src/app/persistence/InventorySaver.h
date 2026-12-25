// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

// How a change in the live inventory gets into inventory.db.
//
// The live inventory (App::store_) is changed first and saved right after. InventorySaver knows
// what is on disk and what still has to get there:
//
//   save() works   the file and the live inventory are the same again, nothing waits
//   save() fails   the edit stays in the live inventory, and its draft waits here. The timer tries an
//                  ordinary edit again (retryDue()), the user tries anything again (R)
//
// App::saveInventoryState() calls save() and then writes the smaller files: printer, scanner and
// application settings, and the activity list. Only save() decides whether the stock is safe on
// disk. Tests use the same class with a real database.

#include "core/inventory/Inventory.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <optional>
#include <utility>

namespace inventatory {

// Main loop only. All deadlines refer to the first failed save, including manual retries.
struct InventoryRetry {
  using Time = std::chrono::steady_clock::time_point;
  static constexpr int deadlines[] = {1, 3, 7, 15, 30};
  Time start{};
  int next = -1;

  bool active() const { return next >= 0; }
  bool exhausted() const { return next == static_cast<int>(std::size(deadlines)); }
  bool due(Time now) const {
    return active() && !exhausted() && now - start >= std::chrono::seconds(deadlines[next]);
  }
  void failed(Time now) {
    if (!active()) {
      start = now;
      next = 0;
    }
    while (due(now)) ++next;
  }
};

struct InventorySaveStep {
  InventoryWriteFailure failure = InventoryWriteFailure::None;
  // True if the write succeeded or there was nothing to write.
  bool inventorySaved = false;
  // True when the write records a history commit (field changes or a checkpoint).
  bool needsCommit = false;
  // True when the changed projects went into the file in the same transaction as the stock.
  bool projectsSaved = false;
  // The draft as written, with the default message filled in when the caller gave none.
  InventoryCommitDraft draft;
};

// Writes `live` to `inventoryPath` in one transaction with the stock movements and history
// commit that lead from `saved`, the inventory last written. It first gives new items their
// identifiers and places them in their racks, in `live` itself, as the App always has.
// With `savedValid` false the previous state is unknown: no movements or field changes are
// recorded, and only a checkpoint draft records a commit. The caller publishes `live` as saved
// only when `inventorySaved` is true; a retry after a failure computes the movements again from
// the same `saved`, so the change is recorded once.
InventorySaveStep saveInventoryChanges(const std::filesystem::path& inventoryPath, InventoryStore& live,
                                       const InventoryStore& saved, bool savedValid,
                                       const InventoryCommitDraft& draft,
                                       const BomProjectChanges* projects = nullptr);

// What the bottom row says about the inventory. A failure that no retry can clear is Quiet here
// and shown as an ordinary error message.
enum class InventorySaveStatus {
  Quiet,
  Unsaved,   // the first second after a failed save
  Delayed,   // still trying
  GaveUp,    // the last automatic retry failed
  Conflict,  // inventory.db is not the file that was saved last: nothing is written over it
};

// The inventory just before a change that can still be discarded. See InventorySaver::takeBack().
struct InventoryBefore {
  InventoryStore store;
  std::optional<InventoryCommitDraft> waiting;  // an older edit that was not on disk yet
  std::uint64_t saves = 0;                      // how often the inventory had been on disk by then
};

// Main loop only. The App has one, for the open workspace.
class InventorySaver {
 public:
  // Another workspace opens: what its file holds is unknown until markSaved(), and nothing waits.
  void reset() {
    const auto saves = saves_ + 1;
    *this = {};
    saves_ = saves;
  }

  // `live` is exactly what inventory.db holds: it was just loaded, or a scan committed it.
  void markSaved(const InventoryStore& live) {
    saved_ = live;
    ++saves_;
  }

  // The inventory as inventory.db holds it. nullptr until it was loaded or first saved.
  const InventoryStore* saved() const { return saved_ ? &*saved_ : nullptr; }

  // True if `live` has edits that are not in the file. False while saved() is unknown.
  bool hasUnsavedEdits(const InventoryStore& live) const;

  // Saves `live`. On success nothing waits any more. On failure the draft waits for retryDraft().
  // A later edit also saves a build that still waits, so it keeps the build's mark. The retry
  // deadlines count from `now` of the first save that failed. `projects` are written with the stock, so
  // after a failure they are still to be written too. A save without a stock change does not write them.
  InventorySaveStep save(const std::filesystem::path& inventoryPath, InventoryStore& live, InventoryCommitDraft draft,
                         InventoryRetry::Time now, const BomProjectChanges* projects = nullptr);

  // A save failed and its change is still only in memory.
  bool waiting() const { return waiting_.has_value(); }
  // What to save again: the draft that waits, else an ordinary manual save.
  InventoryCommitDraft retryDraft() const { return waiting_.value_or(InventoryCommitDraft{}); }
  bool retryDue(InventoryRetry::Time now) const { return retry_.due(now); }

  // For a change the user may still discard when its save fails, such as a stocktake or an import:
  // take before() first, then change and save the inventory. takeBack() returns `live` to it, and an
  // older edit that waited then waits again. It does nothing and returns false once a save has worked:
  // the change is on disk by then, and only History can revert it.
  InventoryBefore before(InventoryStore live) const { return {std::move(live), waiting_, saves_}; }
  bool canTakeBack(const InventoryBefore& before) const { return before.saves == saves_; }
  bool takeBack(InventoryBefore before, InventoryStore& live, InventoryRetry::Time now);

  // A scan is held in the inbox because of the unsaved edit. Shown next to the status.
  void holdScans() { scansHeld_ = true; }
  bool scansHeld() const { return scansHeld_; }

  InventorySaveStatus status() const;

 private:
  // False if the file cannot be read, or not repaired.
  bool learnWhatIsSaved(const std::filesystem::path& inventoryPath);

  std::optional<InventoryStore> saved_;
  std::optional<InventoryCommitDraft> waiting_;
  InventoryRetry retry_;
  bool conflict_ = false;
  bool scansHeld_ = false;
  std::uint64_t saves_ = 0;  // never starts over, so an old InventoryBefore cannot match again
};

}  // namespace inventatory
