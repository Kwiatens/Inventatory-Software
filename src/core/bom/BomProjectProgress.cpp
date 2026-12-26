// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/bom/BomProjectProgress.h"

#include "core/bom/BomProjectStore.h"
#include "core/text/Voice.h"

#include <algorithm>

namespace inventatory {

using namespace std;

namespace {

constexpr char kOrderSeparator = '\x1f';
constexpr char kReceiptSeparator = '\x1d';  // between fields that hold the other separators

vector<string> splitFields(const string& value, char separator = kOrderSeparator) {
  vector<string> fields;
  size_t start = 0;
  while (true) {
    const auto end = value.find(separator, start);
    fields.push_back(value.substr(start, end == string::npos ? string::npos : end - start));
    if (end == string::npos) break;
    start = end + 1;
  }
  return fields;
}

constexpr const char* kReceived = "@received:";
string receiptPrefix(const string& commitBefore) { return kReceived + commitBefore + ":"; }

struct Receipt {
  string lineKey;
  string order;               // as it was stored
  string confirmationBefore;  // empty for none
  string confirmation;
};

vector<Receipt> receiptsAfter(const BomProject& project, const string& commitBefore) {
  vector<Receipt> receipts;
  if (commitBefore.empty()) return receipts;
  const auto prefix = receiptPrefix(commitBefore);
  for (auto entry = project.enrichment.lower_bound(prefix);
       entry != project.enrichment.end() && entry->first.compare(0, prefix.size(), prefix) == 0; ++entry) {
    const auto fields = splitFields(entry->second, kReceiptSeparator);
    if (fields.size() == 3) receipts.push_back({entry->first.substr(prefix.size()), fields[0], fields[1], fields[2]});
  }
  return receipts;
}

bool stockHolds(const BomProject& project, const Receipt& receipt, const unordered_set<string>& counting) {
  const string received = kReceived;
  for (auto entry = project.enrichment.lower_bound(received);
       entry != project.enrichment.end() && entry->first.compare(0, received.size(), received) == 0; ++entry) {
    const auto colon = entry->first.find(':', received.size());
    if (colon == string::npos || entry->first.compare(colon + 1, string::npos, receipt.lineKey) != 0) continue;
    if (counting.count(entry->first.substr(received.size(), colon - received.size())) == 0) continue;
    if (splitFields(entry->second, kReceiptSeparator).front() == receipt.order) return true;
  }
  return false;
}

string valueOf(const map<string, string>& values, const string& key) {
  const auto found = values.find(key);
  return found == values.end() ? string() : found->second;
}

void setValue(map<string, string>& values, const string& key, const string& value) {
  if (value.empty()) values.erase(key);
  else values[key] = value;
}

// "1 part", "3 parts": every count on the project page counts BOM lines.
string parts(int count) { return voiceCount(count, "part", "parts"); }

}  // namespace

string bomOrderKey(const string& lineKey) { return "@order:" + lineKey; }

string encodeBomOrder(const BomOrder& order) {
  return order.provider + kOrderSeparator + order.part + kOrderSeparator + to_string(order.quantity) + kOrderSeparator +
         to_string(static_cast<long long>(order.orderedAt));
}

optional<BomOrder> decodeBomOrder(const string& value) {
  const auto fields = splitFields(value);
  if (fields.size() != 4 || fields[0].empty() || fields[1].empty()) return nullopt;
  BomOrder order;
  order.provider = fields[0];
  order.part = fields[1];
  try {
    size_t used = 0;
    order.quantity = stoull(fields[2], &used);
    if (used != fields[2].size()) return nullopt;
    order.orderedAt = static_cast<time_t>(stoll(fields[3], &used));
    if (used != fields[3].size()) return nullopt;
  } catch (...) {
    return nullopt;
  }
  return order;
}

optional<BomOrder> bomLineOrder(const map<string, string>& enrichment, const string& lineKey) {
  const auto found = enrichment.find(bomOrderKey(lineKey));
  if (found == enrichment.end()) return nullopt;
  return decodeBomOrder(found->second);
}

void closeBomOrder(BomProject& project, const string& lineKey, const string& confirmation, const string& commitBefore) {
  const auto order = valueOf(project.enrichment, bomOrderKey(lineKey));
  if (!order.empty() && !commitBefore.empty()) {
    project.enrichment[receiptPrefix(commitBefore) + lineKey] =
        order + kReceiptSeparator + valueOf(project.overrides, lineKey) + kReceiptSeparator + confirmation;
  }
  project.enrichment.erase(bomOrderKey(lineKey));
  setValue(project.overrides, lineKey, confirmation);
}

ReopenedOrders reopenBomOrders(BomProject& project, const string& commitBefore, const unordered_set<string>& counting) {
  ReopenedOrders result;
  for (const auto& receipt : receiptsAfter(project, commitBefore)) {
    if (stockHolds(project, receipt, counting)) continue;
    if (const auto open = valueOf(project.enrichment, bomOrderKey(receipt.lineKey)); !open.empty()) {
      if (open != receipt.order) ++result.noRoom;
      continue;
    }
    project.enrichment[bomOrderKey(receipt.lineKey)] = receipt.order;
    if (valueOf(project.overrides, receipt.lineKey) == receipt.confirmation) {
      setValue(project.overrides, receipt.lineKey, receipt.confirmationBefore);
    }
    ++result.opened;
  }
  return result;
}

int closeBomOrdersAgain(BomProject& project, const string& commitBefore) {
  int closed = 0;
  for (const auto& receipt : receiptsAfter(project, commitBefore)) {
    if (valueOf(project.enrichment, bomOrderKey(receipt.lineKey)) != receipt.order) continue;
    project.enrichment.erase(bomOrderKey(receipt.lineKey));
    setValue(project.overrides, receipt.lineKey, receipt.confirmation);
    ++closed;
  }
  return closed;
}

uint64_t bomQuantityToBuy(const BomMatch& match) {
  const int covered = match.confirmed ? match.available : 0;
  return static_cast<uint64_t>(max(0, match.needed - covered));
}

string bomItemPlace(const InventoryItem& item, const vector<InventatoryRack>& racks) {
  if (rackLocation(item, racks).empty()) return trim(item.location);
  const auto rack = find_if(racks.begin(), racks.end(), [&](const InventatoryRack& candidate) { return candidate.id == item.rackId; });
  return rackTitle(*rack) + "  " + item.rackSlot;
}

BomLineState bomLineState(const BomMatch& match, const string& lineKey, const map<string, string>& enrichment) {
  if (match.sufficient) return BomLineState::InStock;
  // An order is on its way and has to be received, whatever else turns up in the stock.
  if (bomLineOrder(enrichment, lineKey).has_value()) return BomLineState::Ordered;
  // A part whose number is only similar is a hint. What the user has chosen is not undone by it.
  const bool hint = match.check == BomCheckReason::SimilarNumber;
  if (match.needsConfirmation() && !hint) return BomLineState::ToConfirm;
  const auto found = enrichment.find(lineKey);
  if (found != enrichment.end() && bomEnrichmentChosen(found->second) && !bomEnrichmentPart(found->second).empty()) {
    return BomLineState::Chosen;
  }
  return match.needsConfirmation() ? BomLineState::ToConfirm : BomLineState::ToChoose;
}

BomProjectProgress bomProjectProgress(const BomAnalysis& analysis, const map<string, string>& enrichment,
                                      const InventoryStore& store) {
  BomProjectProgress progress;
  progress.lines = static_cast<int>(analysis.matches.size());
  for (const auto& match : analysis.matches) {
    const auto& line = analysis.lines[match.lineIndex];
    switch (bomLineState(match, bomLineKey(line), enrichment)) {
      case BomLineState::InStock: {
        ++progress.inStock;
        const auto* item = store.findById(match.chosenItemId());
        if (item != nullptr && !rackLocation(*item, store.racks()).empty()) {
          ++progress.inRacks;
        } else if (item != nullptr && !trim(item->location).empty()) {
          ++progress.otherPlaces;
          const auto place = trim(item->location);
          if (find(progress.places.begin(), progress.places.end(), place) == progress.places.end()) {
            progress.places.push_back(place);
          }
        } else {
          ++progress.noLocation;
          progress.noLocationParts.push_back(trim(line.designation + " " + packageFromFootprint(line.footprint)));
        }
        break;
      }
      case BomLineState::ToConfirm: ++progress.toConfirm; break;
      case BomLineState::ToChoose: ++progress.toChoose; break;
      case BomLineState::Chosen: ++progress.chosen; break;
      case BomLineState::Ordered: ++progress.ordered; break;
    }
  }
  return progress;
}

vector<BomStepRow> bomProjectSteps(const BomProjectProgress& progress, const string& orderCost, const string& orderStores) {
  vector<BomStepRow> rows;
  const auto todo = [](int count) { return to_string(count) + " to do"; };

  BomStepRow confirm{"Confirm matches", "Nothing to confirm.", "Done", false};
  if (progress.toConfirm > 0) {
    confirm.sentence = parts(progress.toConfirm) + " may already be in stock.";
    confirm.count = todo(progress.toConfirm);
    confirm.open = true;
  }
  rows.push_back(confirm);

  BomStepRow choose{"Choose parts to buy", "Nothing to buy.", "Done", false};
  const int buying = progress.toChoose + progress.chosen;
  if (buying > 0) {
    choose.sentence = parts(buying) + (buying == 1 ? " is not in stock." : " are not in stock.");
    if (progress.chosen > 0) {
      choose.sentence += " " + to_string(progress.chosen) + " chosen" + (orderStores.empty() ? string() : " at " + orderStores) + ".";
    }
    choose.count = progress.toChoose > 0 ? todo(progress.toChoose) : "Done";
    choose.open = progress.toChoose > 0;
  } else if (progress.ordered > 0) {
    choose.sentence = "Every part to buy is ordered.";
  }
  rows.push_back(choose);

  BomStepRow order{"Order", "Nothing chosen to order.", "-", false};
  if (progress.chosen > 0) {
    order.sentence = parts(progress.chosen) + " chosen";
    if (!orderCost.empty()) order.sentence += ", about " + orderCost;
    if (!orderStores.empty()) order.sentence += " at " + orderStores;
    order.sentence += ".";
    order.count = todo(progress.chosen);
    order.open = true;
  }
  rows.push_back(order);

  BomStepRow receive{"Receive", "Nothing ordered yet.", "-", false};
  if (progress.ordered > 0) {
    receive.sentence = parts(progress.ordered) + " ordered, not received yet.";
    receive.count = todo(progress.ordered);
    receive.open = true;
  }
  rows.push_back(receive);
  return rows;
}

}  // namespace inventatory
