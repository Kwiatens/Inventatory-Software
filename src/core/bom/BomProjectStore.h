// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "core/vendor/VendorPurchase.h"

#include <functional>
#include <optional>

#include "core/bom/BomMatch.h"
#include "core/inventory/Inventory.h"

#include <ctime>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace inventatory {

namespace filesystem = std::filesystem;
using std::map;
using std::optional;
using std::string;
using std::time_t;
using std::vector;

struct SqliteConnection;

// Keeps the BOM text, not a file reference, so the analysis can be rebuilt from current stock.
struct BomProject {
  string id;
  string name;
  string sourcePath;
  int boards = 1;
  time_t createdAt = 0;
  time_t lastOpened = 0;
  time_t lastBuilt = 0;
  string bomText;
  map<string, string> overrides;   // bomLineKey -> chosen item id
  map<string, string> enrichment;  // bomLineKey -> the part to buy, see kBomEnrichmentVerified
};

bool loadBomProjects(const filesystem::path& databasePath, vector<BomProject>& projects);
// Writes the projects named in `changedIds` and deletes those of them that `projects` no longer has. Every
// other row stays as it is: another program may have added it since the projects were loaded. False when the
// database is gone. A new one is never made here, since it would hold these projects and nothing else.
bool saveBomProjects(const filesystem::path& databasePath, const vector<BomProject>& projects,
                     const std::set<string>& changedIds);
// Only the time. Another program may have changed the rest of the project since it was loaded.
bool saveBomProjectOpened(const filesystem::path& databasePath, const string& id, time_t openedAt);

// The same projects, for a save that belongs to a stock change. A received order is taken off its project
// and its parts are added to the stock in one transaction, so no crash can leave it to be received again.
struct BomProjectChanges {
  const vector<BomProject>& projects;
  const std::set<string>& changedIds;
};
// Inside the caller's transaction, which it leaves open. After false the caller rolls back.
bool writeBomProjectChanges(SqliteConnection& connection, const BomProjectChanges& changes);
// Read-only check of persisted BOM rows, used to validate a backup before activation.
bool validateBomProjects(SqliteConnection& connection, string* error = nullptr);

// What is stored for a line in BomProject::enrichment: the marks below in this order, then the part number.
// The app writes only parts the user picked (encodeBomChoice). Older versions also looked parts up by
// themselves; the marks they left (check, note, "no match", "pick a part") are still read.
inline constexpr const char* kBomEnrichmentVerified = "verified\x1e";  // the vendor's record fits the line
inline constexpr const char* kBomEnrichmentChosen = "chosen\x1e";      // picked by the user
inline constexpr const char* kBomEnrichmentCheck = "check\x1e";        // look at it before ordering
inline constexpr const char* kBomEnrichmentNote = "note\x1f";          // "note\x1f<text>\x1e": why it is flagged or missing
inline constexpr const char* kBomEnrichmentTme = "tme\x1e";            // no TME or Mouser mark means DigiKey
inline constexpr const char* kBomEnrichmentMouser = "mouser\x1e";
// Instead of a part number: the vendors had nothing, or many parts fit and the user has to pick.
inline constexpr const char* kBomEnrichmentNoMatch = "(no match)";
inline constexpr const char* kBomEnrichmentNeedsChoice = "(pick a part)";

struct BomEnrichmentFlags {
  bool verified = false;
  bool check = false;
  bool chosen = false;
  bool needsChoice = false;
  string note;
};

// The stored form of a part the user picked. provider is a kVendorProvider* key.
string encodeBomChoice(const string& part, bool fits, const string& provider);
BomEnrichmentFlags bomEnrichmentFlags(const string& stored);
// Part number of a stored suggestion, without prefixes. Empty for markers.
string bomEnrichmentPart(const string& stored);
bool bomEnrichmentChosen(const string& stored);
// The part another project's user picked for a line with this key, as stored there; empty when none.
string bomChosenElsewhere(const vector<BomProject>& projects, const string& exceptProjectId, const string& lineKey);
// Vendor provider key ("digikey", "tme" or "mouser") of a stored suggestion. Empty for markers and failures.
string bomEnrichmentProvider(const string& stored);
// Supplier of a stored suggestion: "DigiKey", "TME" or "Mouser". Empty for markers and failures.
string bomEnrichmentSupplier(const string& stored);

// Per-project vendor choice, kept in the enrichment map under keys no BOM line can have.
// "digikey", "tme" or "mouser" prefers that vendor, "any" means the user chose no preference,
// and empty means the project has not been asked yet.
inline constexpr const char* kBomPreferredVendorKey = "@vendor";
string bomPreferredVendor(const map<string, string>& enrichment);
// The vendor to prefer in lookups and purchases: empty for "any" or not asked.
string bomPreferredProvider(const map<string, string>& enrichment);

// How far a stored suggestion can be trusted, in words: "verified", "check: variants: N4, N8",
// "chosen by you", "pick a part", or the note of a line with no part. Empty when nothing is known.
string bomSuggestionCheckText(const string& stored);

// Shortage list as CSV (CRLF rows, formula-safe cells). Markers and failures export as empty cells.
struct BomShortageExport {
  string text;
  size_t rows = 0;
  size_t pricedRows = 0;           // Rows that got a vendor offer
  std::int64_t totalMicros = 0;    // The offers' order totals added up; one currency, see purchaseCurrency
  string purchaseCurrency;
};
// The offer to buy `toBuy` pieces of a line from, or nothing when none is known.
using BomPurchaseFinder = std::function<std::optional<PurchaseChoice>(const BomLine&, const BomMatch&, uint64_t toBuy)>;
// With a finder, each row also gets the vendor, its part number, the order quantity, the unit price, the order
// total, the currency, the product link and a note when another vendor is cheaper. Without one the columns
// are left out.
BomShortageExport buildBomShortageCsv(const BomAnalysis& analysis, const map<string, string>& enrichment,
                                      const BomPurchaseFinder& purchase = nullptr);

}  // namespace inventatory
