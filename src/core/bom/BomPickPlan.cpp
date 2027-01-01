// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/bom/BomPickPlan.h"

#include <algorithm>
#include <map>
#include <set>

namespace inventatory {

using namespace std;

namespace {}  // namespace

int BomPickStop::pieces() const {
  int total = 0;
  for (const auto& pick : picks) total += pick.quantity;
  return total;
}

BomPickPlan planBomPicks(const BomAnalysis& analysis, const InventoryStore& store) {
  BomPickPlan plan;
  map<string, BomPickStop> rackStops;
  BomPickStop loose;
  loose.title = "Outside racks";
  // One stock item can serve several BOM lines, so later lines only get what earlier lines left.
  map<string, int> remaining;

  for (size_t index = 0; index < analysis.matches.size(); ++index) {
    const auto& match = analysis.matches[index];
    // Nothing in stock is a shortage. Unconfirmed matches wait and are never picked.
    if (match.candidates.empty()) {
      plan.shortMatches.push_back(index);
      continue;
    }
    if (!match.confirmed) {
      plan.unconfirmedMatches.push_back(index);
      continue;
    }
    if (!match.sufficient) plan.shortMatches.push_back(index);
    if (match.lineIndex >= analysis.lines.size()) continue;

    const auto* item = store.findById(match.chosenItemId());
    if (item != nullptr && remaining.count(item->id) == 0) remaining[item->id] = max(0, item->quantity);
    const int quantity = item == nullptr ? 0 : min(match.needed, remaining[item->id]);
    if (item != nullptr) remaining[item->id] -= max(0, quantity);
    // A line with nothing on hand is a shopping-list entry, never a stop on the route.
    if (quantity <= 0) continue;

    const auto& line = analysis.lines[match.lineIndex];
    BomPick pick;
    pick.matchIndex = index;
    pick.itemId = item->id;
    pick.designation = line.designation;
    pick.package = packageFromFootprint(line.footprint);
    pick.designators = line.designators;
    pick.needed = match.needed;
    pick.quantity = quantity;
    plan.pieces += quantity;
    ++plan.pickLines;

    const bool racked = !item->rackId.empty() && !item->rackSlot.empty() &&
                        any_of(store.racks().begin(), store.racks().end(),
                               [&](const InventatoryRack& rack) { return rack.id == item->rackId; });
    if (!racked) {
      pick.slot = isPlaceholderLocation(item->location) ? string("No location") : trim(item->location);
      loose.picks.push_back(move(pick));
      continue;
    }
    // Pieces are taken from the last slot, so that one is empty first.
    const auto hand = heldSlots(*item).back();
    pick.slot = hand.slot;
    auto& stop = rackStops[hand.rackId];
    stop.rackId = hand.rackId;
    stop.picks.push_back(move(pick));
  }

  vector<const InventatoryRack*> racks;
  for (const auto& rack : store.racks()) {
    if (rackStops.count(rack.id) != 0) racks.push_back(&rack);
  }
  sort(racks.begin(), racks.end(), [](const InventatoryRack* lhs, const InventatoryRack* rhs) {
    const auto left = rackNumberFromCode(lhs->code);
    const auto right = rackNumberFromCode(rhs->code);
    return left != right ? left < right : lhs->code < rhs->code;
  });

  const auto bySlot = [](const BomPick& lhs, const BomPick& rhs) {
    return lhs.slot != rhs.slot ? lhs.slot < rhs.slot : lhs.designation < rhs.designation;
  };
  for (const auto* rack : racks) {
    auto stop = move(rackStops[rack->id]);
    stop.title = rackTitle(*rack);
    stop.componentType = rack->componentType;
    sort(stop.picks.begin(), stop.picks.end(), bySlot);
    plan.stops.push_back(move(stop));
  }
  if (!loose.picks.empty()) {
    sort(loose.picks.begin(), loose.picks.end(), bySlot);
    plan.stops.push_back(move(loose));
  }

  // Commit indexes follow route order, so a deduction can refer to each pick by position.
  size_t commitIndex = 0;
  for (auto& stop : plan.stops) {
    for (auto& pick : stop.picks) pick.commitIndex = commitIndex++;
  }
  return plan;
}

vector<BomPickCommit> bomPickCommits(const BomPickPlan& plan, const BomAnalysis& analysis,
                                     const InventoryStore& store) {
  vector<BomPickCommit> commits;
  for (const auto& stop : plan.stops) {
    for (const auto& pick : stop.picks) {
      const auto& line = analysis.lines[analysis.matches[pick.matchIndex].lineIndex];
      const auto* item = store.findById(pick.itemId);
      BomPickCommit commit;
      commit.lineKey = bomLineKey(line);
      commit.designation = pick.designation;
      commit.itemId = pick.itemId;
      commit.quantity = pick.quantity;
      commit.fingerprint = item == nullptr ? string() : bomItemFingerprint(*item);
      commits.push_back(move(commit));
    }
  }
  return commits;
}

bool sameBomPickCommits(const vector<BomPickCommit>& lhs, const vector<BomPickCommit>& rhs) {
  if (lhs.size() != rhs.size()) return false;
  for (size_t index = 0; index < lhs.size(); ++index) {
    const auto& left = lhs[index];
    const auto& right = rhs[index];
    if (left.lineKey != right.lineKey || left.itemId != right.itemId || left.quantity != right.quantity ||
        left.fingerprint != right.fingerprint) {
      return false;
    }
  }
  return true;
}

vector<string> bomPickProblems(const vector<BomPickCommit>& commits, const vector<int>& taken,
                               const InventoryStore& store) {
  vector<string> problems;
  // Picks may share one item, so sum the units drawn before comparing with stock.
  map<string, long long> drawn;
  for (size_t index = 0; index < commits.size(); ++index) {
    const int units = index < taken.size() ? taken[index] : commits[index].quantity;
    if (units > 0) drawn[commits[index].itemId] += units;
  }

  set<string> reportedItems;
  for (size_t index = 0; index < commits.size(); ++index) {
    const auto& commit = commits[index];
    const int units = index < taken.size() ? taken[index] : commit.quantity;
    if (units <= 0) continue;
    const auto* item = store.findById(commit.itemId);
    if (item == nullptr) {
      problems.push_back(commit.designation + " isn't in your stock any more.");
    } else if (bomItemFingerprint(*item) != commit.fingerprint) {
      problems.push_back(commit.designation + " has changed since you started.");
    } else if (drawn[commit.itemId] > item->quantity && reportedItems.insert(commit.itemId).second) {
      problems.push_back(item->partName + " has only " + to_string(item->quantity) + " left, and you took " +
                         to_string(drawn[commit.itemId]) + ".");
    }
  }
  return problems;
}

namespace {}  // namespace

}  // namespace inventatory
