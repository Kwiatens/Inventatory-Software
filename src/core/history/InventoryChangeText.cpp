// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/history/InventoryChangeText.h"

#include "core/text/Voice.h"

#include <algorithm>
#include <map>
#include <utility>

namespace inventatory {

using namespace std;

namespace {

// Several of these on one part count as Other.
enum class ChangeKind { Added, Deleted, Counted, Moved, Other };

struct ChangedPart {
  string name;
  bool added = false;
  bool deleted = false;
  bool moved = false;
  bool other = false;
  string before;  // the count, when it changed
  string after;

  ChangeKind kind() const {
    if (added) return ChangeKind::Added;
    if (deleted) return ChangeKind::Deleted;
    // A part that runs empty or is refilled may change its slot by itself, so the count says more.
    if (!after.empty() && !other) return ChangeKind::Counted;
    return moved && !other ? ChangeKind::Moved : ChangeKind::Other;
  }
};

string partText(const ChangedPart& part) {
  const auto name = part.name.empty() ? string("a part") : part.name;
  switch (part.kind()) {
    case ChangeKind::Added: return "Added " + name;
    case ChangeKind::Deleted: return "Deleted " + name;
    case ChangeKind::Counted: return name + " from " + part.before + " to " + part.after;
    case ChangeKind::Moved: return "Moved " + name;
    case ChangeKind::Other: break;
  }
  return "Changed " + name;
}

string partsText(const vector<ChangedPart>& parts) {
  const auto kind = parts.front().kind();
  const bool same = all_of(parts.begin(), parts.end(), [&](const ChangedPart& part) { return part.kind() == kind; });
  const auto count = voiceCount(static_cast<int>(parts.size()), "part", "parts");
  if (!same || kind == ChangeKind::Other) return "Changed " + count;
  if (kind == ChangeKind::Added) return "Added " + count;
  if (kind == ChangeKind::Deleted) return "Deleted " + count;
  if (kind == ChangeKind::Moved) return "Moved " + count;
  return "Changed the count of " + count;
}

}  // namespace

string inventoryChangeText(const vector<InventoryFieldChange>& changes) {
  map<string, ChangedPart> parts;
  map<string, pair<string, string>> racks;  // name and what happened to it
  for (const auto& change : changes) {
    if (change.entityType == "rack") {
      auto& rack = racks[change.entityId];
      rack.first = change.label;
      if (change.field == "record") rack.second = change.after;
      continue;
    }
    if (change.entityType != "item") continue;
    if (change.field == "last updated") continue;
    auto& part = parts[change.entityId];
    part.name = change.label;
    if (change.field == "record") {
      part.added = change.after == "added";
      part.deleted = change.after == "deleted";
    } else if (change.field == "quantity") {
      part.before = change.before;
      part.after = change.after;
    } else if (change.field == "rack ID" || change.field == "rack slot" || change.field == "rack assignment" ||
               change.field == "location") {
      part.moved = true;
    } else if (change.field != "on the way" && change.field != "more slots") {  // With a new count, the count says it.
      part.other = true;
    }
  }
  if (parts.size() == 1) return partText(parts.begin()->second);
  if (!parts.empty()) {
    vector<ChangedPart> list;
    for (auto& entry : parts) list.push_back(move(entry.second));
    return partsText(list);
  }
  if (racks.size() == 1) {
    const auto& [name, happened] = racks.begin()->second;
    return (happened == "added"     ? "New storage "
            : happened == "deleted" ? "Deleted storage "
                                    : "Changed storage ") +
           name;
  }
  return racks.empty() ? string() : "Changed " + voiceCount(static_cast<int>(racks.size()), "rack", "racks");
}

string inventoryCommitText(const string& source, const string& reference, const vector<InventoryFieldChange>& changes) {
  const auto what = inventoryChangeText(changes);
  // The history shows the source of a change next to its text.
  return source == "import" && !what.empty() ? what + ", " + importFileName(reference) : what;
}

}  // namespace inventatory
