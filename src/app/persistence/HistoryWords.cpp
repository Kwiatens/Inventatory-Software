// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "app/persistence/HistoryWords.h"

#include "core/history/InventoryChangeText.h"

#include <sstream>

namespace inventatory {

using namespace std;

namespace {

bool isGeneratedImpactSuffix(const string& value) {
  istringstream stream(value);
  size_t parts = 0;
  size_t racks = 0;
  string partLabel;
  string rackLabel;
  if (!(stream >> parts >> partLabel >> racks >> rackLabel)) return false;
  stream >> ws;
  if (!stream.eof() || partLabel.empty() || partLabel.back() != ',') return false;
  partLabel.pop_back();
  const bool validPartLabel = partLabel == "part" || partLabel == "parts";
  const bool validRackLabel = rackLabel == "rack" || rackLabel == "racks";
  return validPartLabel && validRackLabel;
}

// Older versions wrote " · 1 part, 0 racks" behind every message.
string withoutCounts(const InventoryCommit& commit) {
  const auto message = commit.message.empty() ? string("(no message)") : commit.message;
  const auto separator = message.rfind(" · ");
  if (separator != string::npos && isGeneratedImpactSuffix(message.substr(separator + 3))) {
    return message.substr(0, separator);
  }
  return message;
}

}  // namespace

string historyCommitWords(const InventoryCommitDetail& detail) {
  const auto message = withoutCounts(detail.commit);
  // Only the old standard messages end in counts, and they say nothing more.
  if (!detail.commit.message.empty() && message == detail.commit.message) return message;
  const auto words = inventoryCommitText(detail.commit.source, detail.commit.reference, detail.changes);
  return words.empty() ? message : words;
}

}  // namespace inventatory
