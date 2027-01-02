// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "app/common/AppActionSupport.h"
#include "core/bom/BomRatings.h"

#include "core/inventory/InventoryMerge.h"
#include "core/text/Voice.h"
#include "import/csv/CsvFormat.h"
#include "import/csv/CsvReader.h"
#include "core/storage/InventorySqlite.h"
#include "platform/security/CredentialStore.h"
#include "ui/shared/AppUiShared.h"
#include "ui/shared/ConfirmGuard.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <fstream>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <sstream>
#include <system_error>

namespace inventatory {

using namespace std;
using namespace app_actions;

void App::beginCsvImport() {
  filesystem::path selectedPath;
  const auto result = openCsvFileDialog(selectedPath);
  choosePath(result, selectedPath,
             {PathKind::OpenFile,
              "CSV file",
              "Nothing was added",
              [this](const filesystem::path& path) { beginCsvImportFile(path); },
              {}});
}

bool App::importDroppedText(const string& text) {
  const auto path = parseDroppedPath(text);
  error_code error;
  if (!path || !filesystem::is_regular_file(*path, error)) return false;
  beginCsvImportFile(*path);
  return true;
}

// A file can be dropped on any page at any time, so it has to ask what changePage() asks.
bool App::finishBeforeImport() {
  if ((page_ != Page::Import || formOpen()) && pagesAreBusy()) return true;
  if (import_.commitPending) {
    setMessage("The last order isn't saved yet. Press R to try again, or Esc to drop it", 6,
               UiMessageSeverity::Warning);
    return true;
  }
  if (import_.stageActive && import_.changes > 0) {
    setMessage("Finish this order first, you have changed " + voiceCount(import_.changes, "row", "rows") + " in it", 6,
               UiMessageSeverity::Warning);
    return true;
  }
  return false;
}

void App::beginCsvImportFile(const filesystem::path& selectedPath) {
  if (finishBeforeImport()) return;
  string text;
  string error;
  if (!readCsvFile(selectedPath, text, error)) {
    setMessage(error, 7);
    return;
  }

  // Detection replaces asking the user which CSV dialect was exported.
  const auto format = detectCsvFormat(text);
  if (format == CsvFormat::KicadBom || format == CsvFormat::EasyEdaBom) {
    beginBomProject(text, projectNameFromPath(selectedPath), selectedPath);
    return;
  }
  if (format == CsvFormat::BomMissingValue) {
    setMessage(
        "This file has no column with values. Export it again with Value (KiCad), Name (EasyEDA) or Comment (Altium)",
        8);
    return;
  }

  const auto result = parseDigiKeyCsvText(text, store_.items());
  if (!result.ok) {
    beginColumns(text, selectedPath);
    return;
  }
  startImportReview(result, selectedPath);
  import_.supplierOrder = true;
}

void App::startImportReview(const CsvImportResult& result, const filesystem::path& selectedPath) {
  ui_.columns = {};
  stopImportLookup();
  import_ = {};
  import_.number = ++importReviews_;
  import_.unreadRows = result.warnings;
  import_.sourcePath = selectedPath;
  import_.reference = importReference(selectedPath.filename().u8string(), result.fingerprint);
  import_.candidates = result.candidates;
  if (const auto earlier = earlierImports(inventoryCommits_, import_.reference); !earlier.empty()) {
    const auto pieces = [](const vector<CsvImportCandidate>& rows) {
      return accumulate(rows.begin(), rows.end(), 0, [](int sum, const CsvImportCandidate& row) {
        return sum + row.item.quantity + row.item.onTheWay;
      });
    };
    import_.repeatPrompt = true;
    import_.earlierImport = importFileName(earlier.front()->reference) + ", " +
                            nowTimestampString(earlier.front()->timestamp);
    // Another order can have the same file name, so only the fingerprint says that the rest belongs to this one.
    if (all_of(earlier.begin(), earlier.end(),
               [](const InventoryCommit* commit) { return !importFingerprint(commit->reference).empty(); })) {
      import_.notImportedThen = rowsWithoutPieces(import_.candidates, earlier);
    }
    import_.piecesNotImportedThen = pieces(import_.notImportedThen);
    if (import_.piecesNotImportedThen == pieces(import_.candidates)) import_.piecesNotImportedThen = 0;
  }
  import_.originalStore = store_;
  import_.stagedStore = store_;
  import_.stageActive = true;
  inputMode_ = InputMode::None;
  page_ = Page::Import;

  ui_.mode = PageState::Mode::Browse;
  ui_.arrived.clear();
  sortImport();
  message_.clear();
  // Else it waits: for the answer about adding the same order again, or for the stores to finish the order before.
  if (!import_.repeatPrompt) beginImportLookup();
}

vector<CsvImportCandidate> App::rowsWithoutPieces(vector<CsvImportCandidate> rows,
                                                  const vector<const InventoryCommit*>& imports) const {
  // By the numbers that the parts had at that time. Since then they may have been changed or deleted.
  struct Arrived {
    string digiKey;
    string manufacturer;
    int pieces;
    bool hasRow = false;
  };
  const auto key = [](const string& number) { return toLower(trim(number)); };
  vector<Arrived> arrived;
  for (const auto* commit : imports) {
    InventoryCommitDetail detail;
    if (!loadInventoryCommit(inventoryPath_, commit->id, detail)) return {};
    map<string, int> before;
    // Pieces that were left on the way count as brought: they come in on the part itself, not from this file.
    for (const auto& item : detail.parentSnapshot.items()) before[item.id] = item.quantity + item.onTheWay;
    for (const auto& item : detail.snapshot.items()) {
      const int pieces = item.quantity + item.onTheWay - before[item.id];
      if (pieces > 0) arrived.push_back({key(item.digikeyPartNumber), key(item.sku), pieces});
    }
  }
  const auto take = [&](string Arrived::* number, string InventoryItem::* rowNumber) {
    for (auto& row : rows) {
      const auto wanted = key(row.item.*rowNumber);
      if (wanted.empty()) continue;
      for (auto& part : arrived) {
        if (part.*number != wanted) continue;
        part.hasRow = true;
        const int known = min(part.pieces, row.item.quantity + row.item.onTheWay);
        const int inBag = min(known, row.item.quantity);
        part.pieces -= known;
        row.item.quantity -= inBag;
        row.item.onTheWay -= known - inBag;
        row.backordered = row.item.onTheWay;
      }
    }
  };
  // All rows by the store's number first: a reel and its cut tape share the number of the maker.
  take(&Arrived::digiKey, &InventoryItem::digikeyPartNumber);
  take(&Arrived::manufacturer, &InventoryItem::sku);
  // A number that was typed in during the review. Its row would look as if nothing had arrived.
  if (any_of(arrived.begin(), arrived.end(), [](const Arrived& part) { return !part.hasRow; })) return {};
  const auto nothingLeft = [](const CsvImportCandidate& row) { return row.item.quantity + row.item.onTheWay <= 0; };
  rows.erase(remove_if(rows.begin(), rows.end(), nothingLeft), rows.end());
  return rows;
}

bool App::cancelImportSession() {
  if (!import_.stageActive && !import_.commitPending) return true;
  bool cancelled = true;
  if (import_.commitPending && import_.before) {
    // The save failed, but the import is in store_ already.
    cancelled = inventorySaver_.takeBack(move(*import_.before), store_, chrono::steady_clock::now());
    if (cancelled) persistenceError_.clear();
  }
  stopImportLookup();
  import_ = {};
  inputMode_ = InputMode::None;
  dirty_ = true;
  return cancelled;
}

// What was changed in the review is only in memory, so leaving asks once.
void App::requestImportDiscard() {
  const bool ask = import_.stageActive && import_.changes > 0;
  if (!confirm_guard::confirmed(time(nullptr), import_.discardArmedUntil, 6, ask)) {
    setMessage("You have changed " + voiceCount(import_.changes, "row", "rows") +
                   ". Press Esc again to leave without adding anything",
               6, UiMessageSeverity::Warning);
    return;
  }
  leaveCancelledImport();
  message_.clear();
}

void App::answerRepeatedImport(RepeatedImport answer) {
  import_.repeatPrompt = false;
  dirty_ = true;
  if (answer == RepeatedImport::None) leaveCancelledImport();
  if (answer == RepeatedImport::OnlyTheRest) import_.candidates = move(import_.notImportedThen);
  if (answer != RepeatedImport::None) beginImportLookup();
}

void App::leaveCancelledImport() {
  const bool cancelled = cancelImportSession();
  changePage(Page::Stock);
  setMessage(cancelled ? "Nothing was added" : "The parts you added are saved", 3);
}

bool App::commitImportStage() {
  if (!import_.stageActive) return true;
  if (!import_.commitPending) {
    // The scanner changes store_ during review, so replay only this import's changes, by item id.
    // A retry after a failed save must not replay again: store_ already holds the merged result.
    import_.mergeNotices.clear();
    auto merged = mergeInventoryChanges(import_.originalStore, import_.stagedStore, store_, QuantityMerge::ApplyDelta,
                                        &import_.mergeNotices);
    import_.before = inventorySaver_.before(move(store_));
    store_ = move(merged);
  }
  if (!saveState("import", import_.reference)) {
    import_.commitPending = true;
    setMessage("The order isn't saved yet. Press R to try again, or Esc to drop it", 7, UiMessageSeverity::Error);
    dirty_ = true;
    return false;
  }
  import_.stageActive = false;
  import_.commitPending = false;
  import_.notFound.clear();  // R is free again for saving
  import_.before.reset();
  if (!inventoryCommits_.empty()) import_.commitId = inventoryCommits_.front().id;
  queueImportLabels();
  if (!import_.mergeNotices.empty()) {
    for (const auto& notice : import_.mergeNotices) logActivity("import conflict", notice);
    setMessage("Saved. " + import_.mergeNotices.front() +
                   (import_.mergeNotices.size() > 1
                        ? " (+" + to_string(import_.mergeNotices.size() - 1) + " more in History)"
                        : string()),
               8, UiMessageSeverity::Warning);
    import_.mergeNotices.clear();
  }
  return true;
}

// With labels set to print by themselves, an order prints one for each of its parts and each rack it started.
void App::queueImportLabels() {
  const auto& racksBefore = import_.originalStore.racks();
  vector<string> parts;
  import_.newRackIds.clear();
  for (const auto& itemId : import_.acceptedItemIds) {
    const auto* item = store_.findById(itemId);
    if (item == nullptr || find(parts.begin(), parts.end(), itemId) != parts.end()) continue;
    parts.push_back(itemId);
    for (const auto& held : heldSlots(*item)) {
      const auto& rackId = held.rackId;
      const bool known = find(import_.newRackIds.begin(), import_.newRackIds.end(), rackId) !=
                             import_.newRackIds.end() ||
                         any_of(racksBefore.begin(), racksBefore.end(),
                                [&](const InventatoryRack& rack) { return rack.id == rackId; });
      if (!known) import_.newRackIds.push_back(rackId);
    }
  }
  if (!import_.supplierOrder || !settings_.autoPrintScannedLabels || !printerService_.hasConfiguredPrinter()) return;
  for (const auto& rackId : import_.newRackIds) waitingRackLabels_.emplace_back(rackId, true);
  // A part with all of it still on the way gets its label when it arrives.
  for (const auto& itemId : parts) {
    const auto& item = *store_.findById(itemId);
    if (item.quantity <= 0) continue;
    // Later slots of a part that had one before are already queued, as new ones.
    const auto* old = import_.originalStore.findById(itemId);
    if (old == nullptr || old->rackId.empty()) queueSlotLabels(item);
    else waitingLabels_.push_back({itemId});
  }
}

void App::printNewRackLabels() {
  if (!printerService_.hasConfiguredPrinter()) {
    openPrinterSetup();
    return;
  }
  // These were asked for, so the setting for labels that print by themselves no longer has a say.
  for (const auto& rackId : import_.newRackIds) {
    const auto queued = find_if(waitingRackLabels_.begin(), waitingRackLabels_.end(),
                                [&](const auto& each) { return each.first == rackId; });
    if (queued == waitingRackLabels_.end()) waitingRackLabels_.emplace_back(rackId, false);
    else queued->second = false;
  }
}

CsvImportCandidate* App::currentImportCandidate() {
  if (import_.candidates.empty()) {
    return nullptr;
  }
  import_.selection = min(import_.selection, import_.candidates.size() - 1);
  return &import_.candidates[import_.selection];
}

const CsvImportCandidate* App::currentImportCandidate() const {
  if (import_.candidates.empty()) {
    return nullptr;
  }
  const auto index = min(import_.selection, import_.candidates.size() - 1);
  return &import_.candidates[index];
}

void App::moveImportSelection(int delta) {
  if (import_.candidates.empty()) {
    import_.selection = 0;
    dirty_ = true;
    return;
  }

  const auto current = static_cast<int>(min(import_.selection, import_.candidates.size() - 1));
  import_.selection = static_cast<size_t>(clamp(current + delta, 0, static_cast<int>(import_.candidates.size() - 1)));
  dirty_ = true;
}

// Puts one row into `store` and returns the id of its part. `merged`: it went to a part that was there already.
string App::putImportRow(InventoryStore& store, const CsvImportCandidate& row, bool& merged) const {
  merged = false;
  if (row.hasConflict) {
    if (auto* existing = store.findById(row.existingItemId)) {
      existing->quantity = row.item.quantity > 0 && existing->quantity > numeric_limits<int>::max() - row.item.quantity
                               ? numeric_limits<int>::max()
                               : max(0, existing->quantity + row.item.quantity);
      existing->onTheWay = static_cast<int>(
          min<long long>(static_cast<long long>(existing->onTheWay) + row.item.onTheWay, numeric_limits<int>::max()));
      existing->lastUpdated = time(nullptr);
      // A part that has a location stays there, whatever the list says. One without takes the list's.
      const bool placed = !storageLocation(*existing, store.racks()).empty();
      const auto location = existing->location;
      const auto own = existing->parameters;
      // A list can call another product by the same SKU. Then only its pieces and what was typed are added.
      const auto ownNumber = normalizeKey(existing->vendorMetadata.manufacturerPartNumber);
      const auto rowNumber = normalizeKey(row.item.vendorMetadata.manufacturerPartNumber);
      if (ownNumber.empty() || rowNumber.empty() || ownNumber == rowNumber) {
        mergeImportedMetadata(*existing, row.item);
        // The line above only fills blanks, so the part gets the store's record itself as well.
        if (const auto found = import_.found.find(row.sourceRow); found != import_.found.end())
          found->second(*existing);
      }
      // What the part already says stays, and what was typed in the review beats the part and the store.
      for (const auto* values : {&own, &row.typed}) {
        for (const auto& value : *values) upsertParameter(existing->parameters, value.name, value.value);
        keepRatingNames(*values, existing->parameters);
      }
      existing->location = location;
      if (!placed && row.item.rackAssignment != RackAssignmentMode::Automatic) {
        existing->rackId = row.item.rackId;
        existing->rackSlot = row.item.rackSlot;
        existing->rackAssignment = row.item.rackAssignment;
        existing->location = row.item.location;
      }
      reconcileRackAssignment(store, *existing);
      merged = true;
      return existing->id;
    }
  }
  store.items().push_back(row.item);
  reconcileRackAssignment(store, store.items().back());
  return store.items().back().id;
}

void App::acceptImportCandidate() {
  auto* candidate = currentImportCandidate();
  if (candidate == nullptr) {
    finishImportReview();
    return;
  }

  bool merged = false;
  const auto acceptedId = putImportRow(import_.stagedStore, *candidate, merged);
  if (merged) ++import_.mergedCount;
  else ++import_.createdCount;
  import_.piecesOnTheWay += candidate->item.onTheWay;

  import_.acceptedItemIds.push_back(acceptedId);
  import_.candidates.erase(import_.candidates.begin() + static_cast<ptrdiff_t>(import_.selection));
  if (import_.selection >= import_.candidates.size() && !import_.candidates.empty()) {
    import_.selection = import_.candidates.size() - 1;
  }

  if (import_.candidates.empty()) {
    finishImportReview();
  }
  dirty_ = true;
}

void App::skipImportCandidate() {
  if (import_.candidates.empty()) {
    finishImportReview();
    return;
  }

  const auto row = import_.candidates[import_.selection].sourceRow;
  for (auto* rows : {&import_.waitingFor, &import_.notFound})
    rows->erase(remove(rows->begin(), rows->end(), row), rows->end());
  import_.candidates.erase(import_.candidates.begin() + static_cast<ptrdiff_t>(import_.selection));
  ++import_.skippedCount;
  ++import_.changes;
  if (import_.selection >= import_.candidates.size() && !import_.candidates.empty()) {
    import_.selection = import_.candidates.size() - 1;
  }

  if (import_.candidates.empty()) {
    finishImportReview();
  } else {
    setMessage("Left it out", 2, UiMessageSeverity::Info);
  }
  dirty_ = true;
}

void App::finishImportReview() {
  if (import_.stageActive && !commitImportStage()) return;
  if (import_.commitPending) return;
  if (import_.acceptedItemIds.empty()) {
    finishCsvImport();
    return;
  }
  import_.showArrivals = true;
  page_ = Page::Import;
  inputMode_ = InputMode::None;
  dirty_ = true;
}

void App::finishCsvImport() {
  const auto summary = importCompletionMessage();
  logActivity("import", summary);
  const bool missing = import_.piecesOnTheWay > 0;
  stopImportLookup();
  import_ = {};
  changePage(Page::Stock);
  setMessage(summary, 8, missing ? UiMessageSeverity::Warning : UiMessageSeverity::Success);
}

string App::importCompletionMessage() const {
  const int taken = import_.createdCount + import_.mergedCount;
  if (taken == 0) return "Nothing was imported";
  string text = "Imported ";
  if (import_.mergedCount == 0) {
    text += voiceCount(taken, "new part", "new parts");
  } else {
    text += voiceCount(taken, "part", "parts") + ", " +
            (import_.createdCount == 0 ? string("none") : to_string(import_.createdCount)) + " of them new";
  }
  // What is missing from the bag comes first, the end of the line can be cut.
  if (import_.piecesOnTheWay > 0) text += ". " + to_string(import_.piecesOnTheWay) + " pcs on the way";
  if (import_.skippedCount > 0) text += ". " + to_string(import_.skippedCount) + " skipped";
  return text;
}

}  // namespace inventatory
