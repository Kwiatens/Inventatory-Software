// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

// What the Projects page shows and where the user is on it.
//
// Only the main loop reads or writes it; a part search hands its answer over through a future in App.
// It is made from the open inventory: the analysis, the waiting orders and the parts to pick name its
// items and projects. So it starts over when another inventory is loaded, in App::startPagesOver().
// Opening a project or a step resets only what that view uses.
// The projects themselves are saved data, not page state, and stay in App beside the inventory.

#include "core/bom/BomMatch.h"
#include "core/bom/BomPickPlan.h"
#include "core/bom/BomProjectProgress.h"
#include "core/bom/BomVendorMatch.h"
#include "core/vendor/VendorOffer.h"
#include "import/kicad/KicadBom.h"

#include <ftxui/screen/box.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace inventatory {

// Projects page views. A project opens on its Overview: Find in racks, what is in stock, and the steps
// that get the rest. Each step is its own view; Lines is the full table.
enum class BomView { List, Overview, Lines, StartNotice, Confirm, Choose, Order, Receive, Build, Browse };

// One BOM line that stock does not cover: what is chosen or ordered for it, and what it costs now.
struct BomPurchase {
  std::size_t matchIndex = 0;
  std::string lineKey;
  BomLineState state = BomLineState::ToChoose;
  std::string provider;  // the chosen or ordered part's store
  std::string part;
  std::uint64_t toBuy = 0;
  std::optional<VendorOffer> offer;  // the chosen part's offer that can be bought now
  std::optional<OfferCost> cost;
  std::optional<BomOrder> order;
  std::string stockPart;  // Receive: "adds to <name>" or "new: <name>"
  std::string goesTo;     // Receive: where the part will be put
  bool buyable() const { return offer.has_value() && cost.has_value(); }
};

// The steps a manual search has made of the steps it expects. The worker writes them; the page reads them.
struct BomPickerProgress {
  std::atomic<std::size_t> done{0};
  std::atomic<std::size_t> total{0};
};

// The Choose step's part search for one BOM line.
struct BomPartPicker {
  bool open = false;
  std::string projectId;
  std::string lineKey;
  std::string designation;
  std::string query;    // the words searched: the typed words, or the line's first search
  std::string reading;  // what the typed words name, "0.28 ohm"; empty when they name no value
  std::string store;    // the vendor key the picker searches: DigiKey, TME or Mouser
  std::uint64_t quantity = 1;
  std::vector<BomPickerEntry> entries;
  std::size_t selection = 0;
  std::string status;        // an error, a summary of the answer, or empty
  bool statusWarns = false;  // the status says something went wrong or nothing was found
  std::shared_ptr<BomPickerProgress> progress;
  std::chrono::steady_clock::time_point searchStarted{};
  std::optional<std::string> pendingSearch;  // words to search once the search still running ends
};

struct ProjectsPage {
  // The project list
  std::size_t projectSelection = 0;
  std::string deleteConfirmationProjectId;
  std::time_t deleteConfirmationUntil = 0;

  // The open project, compared with stock
  std::string activeProjectId;
  BomView view = BomView::List;
  KicadBomFile file;
  bool analysisValid = false;
  BomAnalysis analysis;
  // Unconfirmed "next match" picks (bomLineKey -> item id); they never confirm on their own.
  std::map<std::string, std::string> suggestions;
  BomProjectProgress progress;
  std::vector<BomPurchase> purchases;
  std::string orderCost;    // the chosen parts' total, "14.20 EUR"
  std::string orderStores;  // their stores, "TME"
  std::size_t overviewSelection = 0;

  // All lines
  std::size_t splitSelection = 0;
  // The comparison table owns wheel/key navigation.
  mutable ftxui::Box tableBounds;

  // Confirm matches and Choose parts to buy
  // The lines a Confirm or Choose step walks, fixed when it opens so answers do not reorder it.
  std::vector<std::string> stepKeys;
  std::size_t stepPosition = 0;
  std::size_t stepDone = 0;
  std::size_t stepSkipped = 0;
  std::size_t confirmSelection = 0;
  BomPartPicker picker;
  // The all-parts list opened from a Confirm or Choose step: the step it returns to and the row under the cursor.
  BomView browseReturn = BomView::Confirm;
  std::size_t browseSelection = 0;
  bool stepFromBrowse = false;  // the step was entered from the all-parts list, so Esc goes back to it

  // Order
  std::size_t orderSelection = 0;
  std::set<std::string> orderOpened;  // line keys whose store page was opened this session
  bool orderConfirm = false;

  // Receive
  std::size_t receiveSelection = 0;
  std::string receiveLineKey;

  // Find in racks
  std::size_t buildStep = 0;
  // Rows the map is scrolled past the picks it centres on. Reset at each stop.
  mutable int mapScroll = 0;
  bool deductPrompt = false;
  // Picks frozen when the walkthrough began; finish deducts only if stock still matches.
  // Taken amounts are indexed by commit, so re-sorting the analysis cannot move them.
  std::vector<BomPickCommit> commits;
  std::vector<int> commitTaken;
  std::size_t finishSelection = 0;
};

}  // namespace inventatory
