// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "core/bom/BomRatings.h"
#include "core/inventory/Inventory.h"
#include "import/kicad/KicadBom.h"

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace inventatory {

using std::map;
using std::optional;
using std::string;
using std::vector;

enum class ValueKind {
  None,
  Capacitance,
  Resistance,
  Inductance,
  Frequency,
};

// The footprint's own name without the KiCad library in front of it:
// "Capacitor_SMD:C_0603_1608Metric" -> "C_0603_1608Metric". A name with no library is returned as it is.
string footprintName(const string& footprint);

// Reduces a footprint to the package token used by distributor data:
// "C_0603_1608Metric" -> "0603", "SOIC-8_3.9x4.9mm_P1.27mm" -> "SOIC-8",
// "R0402" -> "0402", "CAPC1608X90N" -> "0603".
string packageFromFootprint(const string& footprint);

// True when two package names describe the same package. Chip packages must be the same chip.
bool packageMatches(const string& lhs, const string& rhs);

// Parses values such as "4.7uH", "10K" or "R280" (RKM: 0.28 ohm, unlike "280R") into SI base units.
optional<double> parseElectricalValue(const string& text, ValueKind& kind);

// True when a designation reads as a part number rather than a component value.
bool looksLikePartNumber(const string& designation);

// Key that identifies a BOM line across re-analysis, and the same line in another project.
string bomLineKey(const BomLine& line);
// The key as earlier versions built it, to bring the saved answers along. It dropped the decimal point and the
// rating columns, so "4.7k" and "47k" shared one.
string earlierBomLineKey(const BomLine& line);

struct BomMatchCandidate {
  string itemId;
  int score = 0;
  // The line's part number matches an identifier field, or is a word of the name.
  // Only identity matches are accepted on their own.
  bool identity = false;
  // How far the item's value is from the line's, as a fraction: 0.0083 for 12.1k on a 12k line. Zero for
  // the same value and for identity matches. Anything else is never accepted on its own.
  double valueDifference = 0.0;
  // False for a part only the user's own confirmation puts here. Its value was not compared.
  bool matched = true;
  // The two part numbers differ only in their endings, like 1N4148W and 1N4148W-7-F.
  bool similarNumber = false;
  // For a value match only: what is left to check about its ratings. Never VoltageTooLow, as that part isn't listed.
  RatingFit ratings = RatingFit::Fits;
};

// Why a line with candidates needs the user to confirm it.
enum class BomCheckReason {
  None,                // matched automatically, or nothing in stock to choose from
  Ambiguous,           // several stock items fit the line and nothing identifies one of them
  IdentityNotInStock,  // the BOM names a part number that no stock item carries
  SimilarNumber,       // as above, but one in stock has the same number with another ending
  QuantityConflict,    // the Quantity column disagrees with the designators on the row
  NearValue,           // the closest value in stock is not the one the BOM asks for
  Unverified,          // only part with the right value, but package or a rating could not be checked
  OverrideLost,        // a saved confirmation no longer applies: the item changed or is gone
  OtherRefused,        // the user said no to another part of this line
};

struct BomMatch {
  size_t lineIndex = 0;
  vector<BomMatchCandidate> candidates;  // ranked, best first; empty means no stock
  size_t chosen = 0;
  int needed = 0;     // quantityPerBoard * boards
  int available = 0;  // what the chosen part has for this line, after the confirmed lines before it
  // Authorised by the user or an automatic match. Only these are picked or deducted.
  bool confirmed = false;
  bool sufficient = false;  // confirmed, and enough available
  BomCheckReason check = BomCheckReason::None;  // why the line needs the user, when it does

  const BomMatchCandidate* chosenCandidate() const {
    return chosen < candidates.size() ? &candidates[chosen] : nullptr;
  }
  string chosenItemId() const {
    const auto* candidate = chosenCandidate();
    return candidate == nullptr ? string() : candidate->itemId;
  }
  bool needsConfirmation() const { return !confirmed && !candidates.empty(); }
};

struct BomAnalysis {
  int boards = 1;
  vector<BomLine> lines;
  vector<BomMatch> matches;  // parallel to lines
  int readyCount = 0;        // confirmed and on hand
  int shortCount = 0;        // nothing in stock, or confirmed but short
  int confirmCount = 0;      // stock candidates exist and the user has not confirmed one
  int totalPieces = 0;
};

// The stock item the user accepted for a line. Honoured only while its fingerprint still matches.
struct BomConfirmation {
  string itemId;
  string fingerprint;
};

// Saved by versions that took one no for every part of a line. The line is bought.
inline constexpr const char* kBomNotInStock = "@not-in-stock";
// The value kept in the confirmation map once the user said no to `itemId`: the parts refused so far, with this
// one. Other parts are still offered, also ones bought later.
string refuseBomItem(const string& saved, const string& itemId);

// Fingerprint of the item fields the matcher reads. 16 lowercase hex digits, stable across builds.
string bomItemFingerprint(const InventoryItem& item);
// Stored form, kept in a project's confirmation map: "<itemId>\x1e<fingerprint>".
string encodeBomConfirmation(const BomConfirmation& confirmation);
// Nullopt for incomplete values, including the bare item ids that older versions stored.
optional<BomConfirmation> decodeBomConfirmation(const string& value);

// Browsable while short, but completable only when every line has enough confirmed stock.
bool bomBuildReady(const BomAnalysis& analysis);

// Minimum score for a candidate to be listed. Listing never selects a part.
constexpr int kBomMatchThreshold = 60;

// `confirmations` maps a line key to an encoded BomConfirmation. A stale or undecodable value
// leaves the line unconfirmed and never picks another part. `suggestions` moves the chosen
// candidate for "next match" but never confirms it.
BomAnalysis analyzeBom(const KicadBomFile& bom, const vector<InventoryItem>& items, int boards,
                       const map<string, string>& confirmations, const map<string, string>& suggestions = {});

// Recomputes needed/available/sufficient and the status counts after a confirmation or a board
// count change, without rescoring every candidate.
void recomputeBomTotals(BomAnalysis& analysis, const vector<InventoryItem>& items);

}  // namespace inventatory
