// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "app/common/AppActionSupport.h"

#include "core/inventory/InventoryMerge.h"
#include "core/text/Voice.h"
#include "import/csv/CsvFormat.h"
#include "import/csv/CsvReader.h"
#include "core/storage/InventorySqlite.h"
#include "platform/digikey/DigiKeyApi.h"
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
  if (importSyncRunning_) {
    setMessage("DigiKey is still filling in the last order", 4);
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
  import_ = {};
  import_.unreadRows = result.warnings;
  import_.sourcePath = selectedPath;
  import_.reference = importReference(selectedPath.filename().u8string(), result.fingerprint);
  import_.onBackorder = result.onBackorder;
  import_.candidates = result.candidates;
  if (const auto earlier = earlierImports(inventoryCommits_, import_.reference); !earlier.empty()) {
    const auto pieces = [](const vector<CsvImportCandidate>& rows) {
      return accumulate(rows.begin(), rows.end(), 0,
                        [](int sum, const CsvImportCandidate& row) { return sum + row.item.quantity; });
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
  importSyncRunning_ = false;
  importSyncCancelRequested_ = false;
  inputMode_ = InputMode::None;
  page_ = Page::Import;

  string summary = voiceCount(static_cast<int>(import_.candidates.size()), "part", "parts") + " to look through";
  if (!result.warnings.empty()) {
    summary += ". " + voiceCount(static_cast<int>(result.warnings.size()), "row", "rows") + " can't be read";
  }
  if (!import_.onBackorder.empty()) summary += ". " + backorderText();
  setMessage(summary, 6, import_.onBackorder.empty() ? UiMessageSeverity::Info : UiMessageSeverity::Warning);
  ui_.mode = PageState::Mode::Browse;
  ui_.arrived.clear();
  sortImport();
  if (import_.onBackorder.empty()) message_.clear();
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
    for (const auto& item : detail.parentSnapshot.items()) before[item.id] = item.quantity;
    for (const auto& item : detail.snapshot.items()) {
      const int pieces = item.quantity - before[item.id];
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
        const int known = min(part.pieces, row.item.quantity);
        part.pieces -= known;
        row.item.quantity -= known;
      }
    }
  };
  // All rows by the store's number first: a reel and its cut tape share the number of the maker.
  take(&Arrived::digiKey, &InventoryItem::digikeyPartNumber);
  take(&Arrived::manufacturer, &InventoryItem::sku);
  // A number that was typed in during the review. Its row would look as if nothing had arrived.
  if (any_of(arrived.begin(), arrived.end(), [](const Arrived& part) { return !part.hasRow; })) return {};
  rows.erase(remove_if(rows.begin(), rows.end(), [](const CsvImportCandidate& row) { return row.item.quantity <= 0; }),
             rows.end());
  return rows;
}

string App::backorderText() const {
  if (import_.onBackorder.empty()) return {};
  const auto count = static_cast<int>(import_.onBackorder.size());
  if (count == 1) return "On backorder, left out: " + ellipsize(import_.onBackorder.front(), 36);
  return voiceCount(count, "part", "parts") + " on backorder, left out";
}

bool App::cancelImportSession() {
  if (!import_.stageActive && !import_.commitPending) return true;
  bool cancelled = true;
  if (import_.commitPending && import_.before) {
    // The save failed, but the import is in store_ already.
    cancelled = inventorySaver_.takeBack(move(*import_.before), store_, chrono::steady_clock::now());
    if (cancelled) persistenceError_.clear();
  }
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
    const auto& rackId = item->rackId;
    const bool known = rackId.empty() ||
                       find(import_.newRackIds.begin(), import_.newRackIds.end(), rackId) != import_.newRackIds.end() ||
                       any_of(racksBefore.begin(), racksBefore.end(),
                              [&](const InventatoryRack& rack) { return rack.id == rackId; });
    if (!known) import_.newRackIds.push_back(rackId);
  }
  if (!import_.supplierOrder || !settings_.autoPrintScannedLabels || !printerService_.hasConfiguredPrinter()) return;
  waitingRackLabels_.insert(waitingRackLabels_.end(), import_.newRackIds.begin(), import_.newRackIds.end());
  waitingLabels_.insert(waitingLabels_.end(), parts.begin(), parts.end());
}

void App::printNewRackLabels() {
  if (!printerService_.hasConfiguredPrinter()) {
    openPrinterSetup();
    return;
  }
  waitingRackLabels_ = import_.newRackIds;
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
      existing->lastUpdated = time(nullptr);
      // A part that has a location stays there, whatever the list says. One without takes the list's.
      const bool placed = !storageLocation(*existing, store.racks()).empty();
      const auto location = existing->location;
      mergeImportedMetadata(*existing, row.item);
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
    finishCsvImport(false);
    return;
  }
  // It shows where everything goes, also when there is nothing to ask DigiKey.
  import_.syncPrompt = true;
  page_ = Page::Import;
  inputMode_ = InputMode::None;
  dirty_ = true;
}

void App::beginImportSync(bool retryFailed) {
  if (importSyncRunning_) {
    setMessage("DigiKey is still filling in the last order", 3);
    return;
  }
  const auto itemIds = retryFailed ? import_.syncFailedItemIds : import_.acceptedItemIds;
  if (itemIds.empty()) {
    setMessage(retryFailed ? "There is nothing left to ask DigiKey" : "DigiKey has nothing to fill in here", 3);
    return;
  }

  import_.syncTotal = itemIds.size();
  import_.syncCompleted = 0;
  import_.syncFailedCount = 0;
  import_.syncFailedItemIds.clear();
  importSyncCancelRequested_ = false;
  import_.syncHasRun = false;

  vector<pair<string, string>> requests;
  for (const auto& itemId : itemIds) {
    const auto* item = store_.findById(itemId);
    if (item == nullptr) {
      import_.syncFailedItemIds.push_back(itemId);
      ++import_.syncFailedCount;
      continue;
    }
    // A part that came from another vendor is never synced with DigiKey.
    const auto origin = originProvider(*item);
    if (!origin.empty() && origin != "digikey") {
      import_.syncFailedItemIds.push_back(itemId);
      ++import_.syncFailedCount;
      continue;
    }
    const auto lookup = !trim(item->digikeyPartNumber).empty() ? item->digikeyPartNumber : item->sku;
    if (trim(lookup).empty()) {
      import_.syncFailedItemIds.push_back(itemId);
      ++import_.syncFailedCount;
      continue;
    }
    requests.emplace_back(itemId, lookup);
  }

  if (requests.empty()) {
    import_.syncCompleted = import_.syncTotal;
    import_.syncHasRun = true;
    import_.syncPrompt = true;
    setMessage("None of these parts has a DigiKey number", 5);
    return;
  }

  const auto context = currentWorkspaceContext();
  if (context == nullptr) {
    setMessage("Your inventory is just being opened. Try again in a moment", 5);
    return;
  }
  importSyncGeneration_ = context->generation;
  importSyncCancelFlag_ = make_shared<atomic<bool>>(false);
  const auto cancelFlag = importSyncCancelFlag_;
  const auto generation = importSyncGeneration_;
  importSyncFuture_ = async(launch::async, [requests = move(requests), cancelFlag, generation] {
    ImportSyncBatchResult batch;
    batch.workspaceGeneration = generation;
    // Credential reads can block on a locked keyring, so they run off the UI thread.
    const auto config = loadDigiKeyConfig();
    if (!config.valid()) {
      batch.unavailableReason = "it isn't connected yet";
      for (const auto& request : requests) batch.failedItemIds.push_back(request.first);
      return batch;
    }
    DigiKeyApiClient client(config);
    for (size_t index = 0; index < requests.size(); ++index) {
      if (cancelFlag->load()) {
        for (size_t remaining = index; remaining < requests.size(); ++remaining) {
          batch.failedItemIds.push_back(requests[remaining].first);
        }
        break;
      }
      string error;
      auto details = client.fetchProductDetails(requests[index].second, &error);
      if (details) {
        batch.results.emplace_back(requests[index].first, move(details));
      } else {
        batch.failedItemIds.push_back(requests[index].first);
      }
    }
    return batch;
  });
  importSyncRunning_ = true;
  import_.syncPrompt = false;
  setMessage("DigiKey is filling in the details. Press Esc if you don't want to wait", 5);
  dirty_ = true;
}

void App::processImportSync() {
  if (!importSyncFuture_.valid() || importSyncFuture_.wait_for(chrono::seconds(0)) != future_status::ready) return;

  const auto batch = importSyncFuture_.get();
  if (!workspaceIsCurrent(batch.workspaceGeneration)) {
    importSyncRunning_ = false;
    import_.syncHasRun = false;
    importSyncCancelFlag_.reset();
    import_.syncPrompt = false;
    import_.syncFailedItemIds.clear();
    setMessage("You opened another inventory, so DigiKey's answer was dropped", 5);
    dirty_ = true;
    return;
  }
  const bool cancelled = importSyncCancelRequested_;
  import_.syncCompleted = min(import_.syncTotal,
                              batch.results.size() + batch.failedItemIds.size() + import_.syncFailedItemIds.size());
  if (cancelled) {
    for (const auto& result : batch.results) import_.syncFailedItemIds.push_back(result.first);
    import_.syncFailedItemIds.insert(import_.syncFailedItemIds.end(), batch.failedItemIds.begin(),
                                     batch.failedItemIds.end());
    import_.syncFailedCount += static_cast<int>(batch.results.size() + batch.failedItemIds.size());
  } else {
    for (const auto& result : batch.results) {
      if (auto* item = store_.findById(result.first); item != nullptr && result.second.has_value()) {
        mergeDigiKeyMetadata(*item, *result.second);
        reconcileRackAssignment(store_, *item);
        ++import_.syncedCount;
      } else {
        import_.syncFailedItemIds.push_back(result.first);
        ++import_.syncFailedCount;
      }
    }
    import_.syncFailedItemIds.insert(import_.syncFailedItemIds.end(), batch.failedItemIds.begin(),
                                     batch.failedItemIds.end());
    import_.syncFailedCount += static_cast<int>(batch.failedItemIds.size());
  }

  importSyncRunning_ = false;
  import_.syncHasRun = true;
  importSyncCancelFlag_.reset();
  if (!cancelled && !batch.results.empty() && !saveState("digikey", "import sync", "DigiKey enrichment batch")) {
    setMessage("The details from DigiKey aren't saved yet. Press R to try again", 6, UiMessageSeverity::Error);
  } else if (!batch.unavailableReason.empty()) {
    setMessage("Couldn't ask DigiKey: " + batch.unavailableReason, 6, UiMessageSeverity::Warning);
  } else {
    const auto message = import_.syncFailedItemIds.empty()
                             ? "DigiKey filled in " + voiceCount(import_.syncedCount, "part", "parts")
                         : cancelled ? string("Stopped. Press R to ask DigiKey about the rest")
                                     : string("DigiKey didn't answer for some parts. Press R to ask again");
    setMessage(message, 6,
               cancelled || !import_.syncFailedItemIds.empty() ? UiMessageSeverity::Warning
                                                               : UiMessageSeverity::Success);
  }
  import_.syncPrompt = true;
  dirty_ = true;
}

void App::retryImportSync() {
  if (import_.syncFailedItemIds.empty()) {
    setMessage("There is nothing left to ask DigiKey", 3, UiMessageSeverity::Warning);
    return;
  }
  beginImportSync(true);
}

void App::finishCsvImport(bool syncWithDigiKey) {
  if (syncWithDigiKey) {
    beginImportSync();
    return;
  }
  if (importSyncRunning_) {
    setMessage("DigiKey is still filling in the details. Wait for it or stop it first", 4);
    return;
  }

  const auto summary = importCompletionMessage();
  logActivity("import", summary);
  const bool syncFailed = import_.syncFailedCount > 0 || !import_.onBackorder.empty();
  import_ = {};
  importSyncCancelRequested_ = false;
  changePage(Page::Stock);
  setMessage(summary, 8, syncFailed ? UiMessageSeverity::Warning : UiMessageSeverity::Success);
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
  if (!import_.onBackorder.empty()) text += ". " + backorderText();
  if (import_.skippedCount > 0) text += ". " + to_string(import_.skippedCount) + " skipped";
  if (import_.syncedCount > 0) text += ". " + to_string(import_.syncedCount) + " filled in from DigiKey";
  if (import_.syncFailedCount > 0) text += ". " + to_string(import_.syncFailedCount) + " not filled in";
  return text;
}

}  // namespace inventatory
