// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventory storage benchmark. Measurement only.
//
// It drives the same functions the App calls, in the same order, on generated inventories:
// reopen, one edit, a queue of Scan R1 events, a bulk import, undo, a history restore and a
// backup restore. Nothing here changes production behavior. The App itself is not started: its
// UI-thread work around each step is mirrored from App::loadState(), App::saveInventoryState(),
// App::refreshInventoryCommits() and App::processDeviceSyncEvents(), and named at each step.
//
// Usage:
//   inventatory_bench generate <out.db> <items> <commits> <seed>
//   inventatory_bench upgrade <db>
//   inventatory_bench <scenario> <template.db> <work-dir> <repeats>
// Scenarios: open, edit, write-variants, noop-save, scan, import, undo, restore, backup, lookup, micro, search, bom.
// Output: CSV rows "scenario,stage,sample,ms" and "#meta,key,value" rows. The template database is
// never written; each repeat works on a fresh copy in <work-dir>.

#include "app/persistence/InventorySaver.h"
#include "app/scanner/ScannerEventStep.h"
#include "core/bom/BomMatch.h"
#include "core/bom/BomProjectStore.h"
#include "core/history/InventoryVersionInternal.h"
#include "core/storage/InventoryStorageInternal.h"
#include "core/inventory/Inventory.h"
#include "core/scanner/InventatoryScanProtocol.h"
#include "core/settings/AppSettings.h"
#include "core/transfer/InventoryTransfer.h"

#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <random>
#include <string>
#include <vector>

using namespace inventatory;
using std::string;
using std::vector;
namespace fs = std::filesystem;

namespace {

using Clock = std::chrono::steady_clock;

double msSince(Clock::time_point start) {
  return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void row(const string& scenario, const string& stage, size_t sample, double ms) {
  std::printf("%s,%s,%zu,%.3f\n", scenario.c_str(), stage.c_str(), sample, ms);
}

void meta(const string& label, const string& value) { std::printf("#meta,%s,%s\n", label.c_str(), value.c_str()); }

[[noreturn]] void die(const string& message) {
  std::fprintf(stderr, "inventatory_bench: %s\n", message.c_str());
  std::exit(2);
}

// Times one call and prints it.
template <typename F>
auto timed(const string& scenario, const string& stage, size_t sample, F&& call) {
  const auto start = Clock::now();
  if constexpr (std::is_void_v<decltype(call())>) {
    call();
    row(scenario, stage, sample, msSince(start));
  } else {
    auto result = call();
    row(scenario, stage, sample, msSince(start));
    return result;
  }
}

long peakRssKb() {
  rusage usage{};
  getrusage(RUSAGE_SELF, &usage);
  return usage.ru_maxrss;
}

uintmax_t fileSize(const fs::path& path) {
  std::error_code error;
  const auto size = fs::file_size(path, error);
  return error ? 0 : size;
}

// The inventory generator. The same seed always gives the same inventory.

struct CategorySpec {
  const char* category;
  const char* noun;
  int weight;
  vector<const char*> values;
  const char* valueName;
  vector<const char*> packages;
};

const vector<CategorySpec>& categorySpecs() {
  static const vector<CategorySpec> specs = {
      {"Resistors",
       "Resistor",
       34,
       {"10", "47", "100", "220", "1k", "4.7k", "10k", "47k", "100k", "1M"},
       "Resistance",
       {"0402 (1005 Metric)", "0603 (1608 Metric)", "0805 (2012 Metric)", "1206 (3216 Metric)"}},
      {"Capacitors",
       "Capacitor",
       30,
       {"10pF", "100pF", "1nF", "10nF", "100nF", "1µF", "4.7µF", "10µF", "22µF"},
       "Capacitance",
       {"0402 (1005 Metric)", "0603 (1608 Metric)", "0805 (2012 Metric)", "1206 (3216 Metric)"}},
      {"Inductors",
       "Inductor",
       5,
       {"1µH", "2.2µH", "4.7µH", "10µH", "22µH"},
       "Inductance",
       {"0805 (2012 Metric)", "1210 (3225 Metric)"}},
      {"Diodes",
       "Diode Schottky",
       6,
       {"20V 1A", "40V 1A", "60V 2A", "100V 1A"},
       "Voltage - DC Reverse",
       {"SOD-123", "SOD-323", "SMA"}},
      {"Transistors",
       "MOSFET N-Channel",
       6,
       {"20V 3A", "30V 5A", "60V 0.3A", "100V 10A"},
       "Drain to Source Voltage",
       {"SOT-23-3", "SOT-223", "TO-252"}},
      {"Integrated Circuits",
       "Integrated Circuits Microcontroller",
       10,
       {"32-bit", "8-bit", "LDO 3.3V", "Op Amp"},
       "Core Size",
       {"SOIC-8", "TSSOP-20", "QFN-32", "LQFP-48"}},
      {"Connectors",
       "Connector Header",
       6,
       {"2 pos", "4 pos", "6 pos", "10 pos"},
       "Number of Positions",
       {"Through Hole", "Surface Mount"}},
      {"Indicators",
       "LED Indicator",
       3,
       {"Red", "Green", "Blue", "White"},
       "Color",
       {"0603 (1608 Metric)", "0805 (2012 Metric)"}},
  };
  return specs;
}

const vector<const char*> kManufacturers = {"Yageo",
                                            "Samsung Electro-Mechanics",
                                            "Murata Electronics",
                                            "Vishay Dale",
                                            "Texas Instruments",
                                            "STMicroelectronics",
                                            "Nexperia",
                                            "onsemi",
                                            "Molex",
                                            "Würth Elektronik",
                                            "KEMET",
                                            "Panasonic Electronic Components"};
const vector<const char*> kProviders = {"digikey", "tme", "mouser"};

const CategorySpec& pickCategory(std::mt19937_64& random) {
  const auto& specs = categorySpecs();
  int total = 0;
  for (const auto& spec : specs) total += spec.weight;
  int pick = static_cast<int>(random() % static_cast<unsigned>(total));
  for (const auto& spec : specs) {
    if (pick < spec.weight) return spec;
    pick -= spec.weight;
  }
  return specs.front();
}

template <typename T>
const T& pickOf(std::mt19937_64& random, const vector<T>& values) {
  return values[random() % values.size()];
}

// A part with the metadata an enriched supplier import leaves: parameters, vendor record, URLs.
InventoryItem makeItem(std::mt19937_64& random, const string& id, size_t index) {
  const auto& spec = pickCategory(random);
  const string value = pickOf(random, spec.values);
  const string package = pickOf(random, spec.packages);
  const string manufacturer = pickOf(random, kManufacturers);
  const string provider = pickOf(random, kProviders);
  const string mpn = string("MPN-") + std::to_string(100000 + index) + "-" + std::to_string(random() % 1000);

  InventoryItem item;
  item.id = id;
  // About a third of names are longer than the 40-character Scan R1 display limit, as supplier
  // titles often are.
  item.partName = value + " " + package.substr(0, package.find(' ')) + " " + spec.noun;
  if (random() % 3 == 0) item.partName += " " + manufacturer + " automotive grade AEC-Q200";
  item.manufacturer = manufacturer;
  item.category = spec.category;
  item.quantity = static_cast<int>(random() % 5000);
  item.reorderThreshold = static_cast<int>(random() % 4 == 0 ? random() % 200 : 0);
  item.tags = {spec.category, package.substr(0, package.find(' '))};
  if (random() % 2 == 0) item.tags.push_back("project-" + std::to_string(random() % 40));
  item.parameters = {{spec.valueName, value},
                     {"Package / Case", package},
                     {"Mounting Type", package == "Through Hole" ? "Through Hole" : "Surface Mount"},
                     {"Tolerance", "±1%"},
                     {"Operating Temperature", "-55°C ~ 155°C"},
                     {"Series", "RC" + std::to_string(random() % 100)}};
  if (random() % 2 == 0) item.parameters.push_back({"Voltage - Rated", std::to_string(10 + random() % 90) + "V"});
  // The further fields a DigiKey or TME record carries; with them a stored part is about the
  // 1.6 kB measured in a real workspace.
  item.parameters.push_back({"Size / Dimension", "0.063\" L x 0.031\" W (1.60mm x 0.80mm)"});
  item.parameters.push_back({"Height - Seated (Max)", "0.022\" (0.55mm)"});
  item.parameters.push_back({"Number of Terminations", "2"});
  item.parameters.push_back({"Features", "Moisture Resistant"});
  item.parameters.push_back({"Ratings", "AEC-Q200"});
  item.parameters.push_back({"Composition", "Thick Film"});
  if (random() % 5 == 0)
    item.notes = "Bought for board rev " + std::to_string(random() % 9) + "; check stock before ordering.";
  item.syncStatus = "synced";
  item.sku = provider == "digikey" ? "311-" + std::to_string(index) + "-1-ND" : provider + "-" + std::to_string(index);
  if (provider == "digikey") item.digikeyPartNumber = item.sku;
  item.datasheetUrl = "https://www.example.com/datasheets/" + mpn + ".pdf";
  item.productUrl = "https://www.example.com/" + provider + "/product/" + mpn;
  item.lastUpdated = 1760000000 + static_cast<time_t>(index);
  item.createdAt = 1750000000 + static_cast<time_t>(index);
  item.vendorMetadata.provider = provider;
  item.vendorMetadata.providerProductNumber = item.sku;
  item.vendorMetadata.manufacturerPartNumber = mpn;
  item.vendorMetadata.categoryId = std::to_string(random() % 1000);
  item.vendorMetadata.categoryPath = {"Passive Components", spec.category, string(spec.noun)};
  item.vendorMetadata.title = item.partName;
  item.vendorMetadata.detailedDescription = string(spec.noun) + " " + value + " " + package + " " + manufacturer +
                                            " general purpose, RoHS compliant";
  item.vendorMetadata.parameters = item.parameters;
  item.vendorMetadata.productUrl = item.productUrl;
  item.vendorMetadata.locale = "EN/EUR";
  if (random() % 4 == 0) {
    auto other = item.vendorMetadata;
    other.provider = provider == "tme" ? "digikey" : "tme";
    other.providerProductNumber = other.provider + "-" + std::to_string(index);
    item.vendorSources.push_back(other);
  }
  return item;
}

InventoryStore makeInventory(size_t count, uint64_t seed, const string& idPrefix) {
  std::mt19937_64 random(seed);
  InventoryStore store;
  store.items().reserve(count);
  for (size_t index = 0; index < count; ++index) {
    char id[32];
    std::snprintf(id, sizeof(id), "%s%06zu", idPrefix.c_str(), index);
    store.items().push_back(makeItem(random, id, index));
  }
  return store;
}

// The App's own save path, as App::saveInventoryState() runs it for inventory.db.
InventorySaveStep appSave(const fs::path& path, InventoryStore& live, InventoryStore& saved,
                          const InventoryCommitDraft& draft) {
  auto step = saveInventoryChanges(path, live, saved, true, draft);
  if (step.inventorySaved) saved = live;
  return step;
}

int generate(const fs::path& out, size_t items, size_t commits, uint64_t seed) {
  std::error_code ignored;
  fs::remove(out, ignored);
  fs::remove(fs::path(out.string() + "-journal"), ignored);
  fs::create_directories(out.parent_path(), ignored);

  auto live = makeInventory(items, seed, "bench-");
  ensureInventoryIdentifiers(live.items());
  reconcileRackAssignments(live);
  if (!live.save(out) || !ensureInventoryCommitHistory(out, live)) die("could not create " + out.string());
  InventoryStore saved;
  if (!saved.load(out)) die("could not reload " + out.string());
  live = saved;

  // Each later commit is an ordinary edit of one to five quantities through the App's save path.
  std::mt19937_64 random(seed ^ 0x9e3779b97f4a7c15ULL);
  const auto start = Clock::now();
  for (size_t commit = 1; commit < commits; ++commit) {
    const size_t touched = 1 + random() % 5;
    for (size_t change = 0; change < touched; ++change) {
      auto& item = live.items()[random() % live.items().size()];
      item.quantity = std::max(0, item.quantity + static_cast<int>(random() % 21) - 10);
      if (item.quantity == saved.findById(item.id)->quantity) ++item.quantity;
    }
    InventoryCommitDraft draft;
    draft.source = "manual";
    if (!appSave(out, live, saved, draft).inventorySaved) die("history commit failed");
  }
  size_t serialized = 0;
  for (const auto& item : live.items()) serialized += serializeItem(item).size();
  meta("generate_ms", std::to_string(msSince(start)));
  meta("items", std::to_string(live.items().size()));
  meta("racks", std::to_string(live.racks().size()));
  meta("commits", std::to_string(commits));
  meta("avg_item_bytes", std::to_string(items == 0 ? 0 : serialized / items));
  meta("db_bytes", std::to_string(fileSize(out)));
  return 0;
}

// What the App does around each core call, repeated here without the App.

// App::refreshInventoryCommits(afterOwnSave): the commit list and the selected commit's detail
// (selection 0, the newest, as after a fresh start).
void refreshCommits(const fs::path& path, bool afterOwnSave) {
  vector<InventoryCommit> commits;
  if (!loadInventoryCommits(path, commits, !afterOwnSave)) die("refreshInventoryCommits failed");
  if (commits.empty()) return;
  InventoryCommitDetail selected;
  if (!loadInventoryCommit(path, commits.front().id, selected)) die("selected commit failed");
}

// What App::saveInventoryState() reads back after a successful inventory write. A save that
// changed nothing reads nothing back.
void afterSaveRefresh(const string& scenario, size_t sample, const fs::path& path, bool needsCommit) {
  if (!needsCommit) return;
  timed(scenario, "refresh_movements", sample, [&] { return loadInventoryMovements(path).size(); });
  timed(scenario, "refresh_commits", sample, [&] { refreshCommits(path, true); });
}

// App::loadState() for inventory.db, in order.
InventoryStore openWorkspace(const string& scenario, size_t sample, const fs::path& path) {
  const auto start = Clock::now();
  InventoryStore store;
  bool normalized = false;
  if (!timed(scenario, "load", sample, [&] { return store.load(path, &normalized); })) die("load failed");
  vector<BomProject> projects;
  timed(scenario, "bom_projects", sample, [&] { return loadBomProjects(path, projects); });
  timed(scenario, "device_records", sample, [&] { return loadDeviceSyncEventRecords(path, 64).size(); });
  timed(scenario, "movements", sample, [&] { return loadInventoryMovements(path).size(); });
  timed(scenario, "ensure_history", sample, [&] { return ensureInventoryCommitHistory(path, store); });
  timed(scenario, "commits", sample, [&] { refreshCommits(path, true); });
  if (normalized) timed(scenario, "normalize_save", sample, [&] { return store.save(path); });
  row(scenario, "total", sample, msSince(start));
  return store;
}

InventoryStore quietLoad(const fs::path& path) {
  InventoryStore store;
  if (!store.load(path)) die("load failed: " + path.string());
  return store;
}

fs::path freshCopy(const fs::path& templateDb, const fs::path& workDir, const string& name) {
  std::error_code error;
  fs::create_directories(workDir, error);
  const auto target = workDir / name;
  fs::remove(target, error);
  fs::remove(fs::path(target.string() + "-journal"), error);
  // A reflink clone on btrfs or XFS is instant and shares the template's blocks until written, so
  // multi-gigabyte long-history templates can be copied for every repeat. Other filesystems copy.
  const int source = ::open(templateDb.c_str(), O_RDONLY);
  const int destination = ::open(target.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  const bool cloned = source >= 0 && destination >= 0 && ::ioctl(destination, FICLONE, source) == 0;
  if (source >= 0) ::close(source);
  if (destination >= 0) ::close(destination);
  if (!cloned && (!fs::copy_file(templateDb, target, fs::copy_options::overwrite_existing, error) || error)) {
    die("copy failed: " + error.message());
  }
  return target;
}

void changeOneQuantity(InventoryStore& live, std::mt19937_64& random) {
  auto& item = live.items()[random() % live.items().size()];
  item.quantity += 1 + static_cast<int>(random() % 5);
}

int scenarioOpen(const fs::path& templateDb, const fs::path& workDir, size_t repeats) {
  for (size_t sample = 0; sample < repeats; ++sample) {
    const auto path = freshCopy(templateDb, workDir, "open.db");
    openWorkspace("open", sample, path);
  }
  return 0;
}

// One quantity edit saved by the App, repeated: the commit grows the history each time.
int scenarioEdit(const fs::path& templateDb, const fs::path& workDir, size_t repeats) {
  std::mt19937_64 random(11);
  size_t sample = 0;
  for (size_t round = 0; round < repeats; ++round) {
    const auto path = freshCopy(templateDb, workDir, "edit.db");
    auto saved = quietLoad(path);
    auto live = saved;
    for (size_t edit = 0; edit < 20; ++edit, ++sample) {
      changeOneQuantity(live, random);
      const auto start = Clock::now();
      InventoryCommitDraft draft;
      draft.source = "manual";
      const auto step = timed("edit", "save_step", sample, [&] { return appSave(path, live, saved, draft); });
      if (!step.inventorySaved || !step.needsCommit) die("edit save failed");
      // App::saveInventoryState(): InventorySaver::save() (appSave does the same), then the refresh.
      afterSaveRefresh("edit", sample, path, step.needsCommit);
      row("edit", "total", sample, msSince(start));
    }
  }
  return 0;
}

// The same one-part change written with and without movements and history.
int scenarioWriteVariants(const fs::path& templateDb, const fs::path& workDir, size_t repeats) {
  std::mt19937_64 random(13);
  for (size_t sample = 0; sample < repeats * 5; ++sample) {
    auto path = freshCopy(templateDb, workDir, "variants.db");
    const auto saved = quietLoad(path);
    auto live = saved;
    changeOneQuantity(live, random);
    const auto movements = inventoryMovementDiff(saved, live, "manual");
    timed("write-variants", "live_rows_only", sample, [&] { return live.save(path); });
    path = freshCopy(templateDb, workDir, "variants.db");
    InventoryCommitDraft draft;
    draft.source = "manual";
    timed("write-variants", "live_movement_and_history", sample,
          [&] { return live.saveWithCommit(path, saved, draft, movements); });
    // The pieces of saveWithCommit() that are not SQLite writes, on the same data.
    timed("write-variants", "cpu_identifier_pass_x2", sample, [&] {
      auto a = live.items();
      auto b = saved.items();
      ensureInventoryIdentifiers(a);
      ensureInventoryIdentifiers(b);
      return validateInventoryIdentifiers(a, live.racks()) && validateInventoryIdentifiers(b, saved.racks());
    });
    timed("write-variants", "cpu_commit_diff", sample, [&] { return inventoryCommitDiff(saved, live).size(); });
    timed("write-variants", "cpu_snapshot_validation", sample,
          [&] { return validateSnapshotSemantics(live, nullptr); });
    {
      SqliteConnection connection;
      if (!openDatabase(path, connection)) die("open failed");
      vector<InventoryCommit> commits;
      loadInventoryCommits(path, commits, false);
      InventoryStore parent;
      timed("write-variants", "read_parent_snapshot", sample,
            [&] { return readInventoryCommitSnapshot(connection, commits.front().id, parent); });
    }
  }
  return 0;
}

// A save with no inventory change, as saveState() runs after a settings or printer change.
// It must leave inventory.db untouched.
int scenarioNoopSave(const fs::path& templateDb, const fs::path& workDir, size_t repeats) {
  for (size_t sample = 0; sample < repeats; ++sample) {
    const auto path = freshCopy(templateDb, workDir, "noop.db");
    auto saved = quietLoad(path);
    auto live = saved;
    const auto written = fs::last_write_time(path);
    const auto start = Clock::now();
    InventoryCommitDraft draft;
    const auto step = timed("noop-save", "save_step", sample, [&] { return appSave(path, live, saved, draft); });
    if (!step.inventorySaved || step.needsCommit) die("no-op save unexpected result");
    afterSaveRefresh("noop-save", sample, path, step.needsCommit);
    row("noop-save", "total", sample, msSince(start));
    if (fs::last_write_time(path) != written) die("a save with no change wrote inventory.db");
  }
  return 0;
}

// 100 Scan R1 events in the inbox, drained one per UI tick as App::processDeviceSyncEvents() does.
int scenarioScan(const fs::path& templateDb, const fs::path& workDir, size_t repeats) {
  constexpr size_t kEvents = 100;
  std::mt19937_64 random(17);
  size_t sample = 0;
  for (size_t round = 0; round < repeats; ++round) {
    const auto path = freshCopy(templateDb, workDir, "scan.db");
    auto live = quietLoad(path);
    auto saved = live;

    DeviceSyncRequest request;
    request.protocolVersion = 1;
    request.requestId = "bench-sync-" + std::to_string(round);
    request.deviceId = "bench-device";
    for (size_t index = 0; index < kEvents; ++index) {
      const auto& item = live.items()[random() % live.items().size()];
      DeviceSyncEvent event;
      event.eventId = "bench-" + std::to_string(round) + "-" + std::to_string(index);
      // Four in five are +/-1 counts, one in five a received bag of ten.
      event.type = index % 5 == 4 ? "inventory.receive" : "inventory.adjust";
      event.code = item.machineCode;
      event.value = event.type == "inventory.receive" ? 10 : (random() % 2 == 0 ? 1 : -1);
      request.events.push_back(event);
    }
    DeviceSyncResponse response;
    string error;
    // The scanner sends events in batches; the inbox write is on the server thread.
    if (!timed("scan", "accept_100_events", round,
               [&] { return acceptDeviceSyncEvents(path, request, response, error); })) {
      die("accept failed: " + error);
    }

    ScannerRetryState retry;
    const auto drainStart = Clock::now();
    for (size_t index = 0; index < kEvents; ++index, ++sample) {
      const auto start = Clock::now();
      auto step = timed("scan", "event_step", sample,
                        [&] { return runScannerEventStep(path, live, &saved, retry, Clock::now(), 1); });
      if (step.outcome != ScannerEventOutcome::Committed) die("scan event not committed");
      // App::processDeviceSyncEvents() after a commit, on the UI thread.
      timed("scan", "publish_copy", sample, [&] {
        live = std::move(step.committed);
        saved = live;
      });
      timed("scan", "refresh_movements", sample, [&] { return loadInventoryMovements(path).size(); });
      timed("scan", "refresh_commits", sample, [&] { refreshCommits(path, true); });
      timed("scan", "refresh_device_records", sample, [&] { return loadDeviceSyncEventRecords(path, 64).size(); });
      row("scan", "ui_thread_per_event", sample, msSince(start));
    }
    row("scan", "drain_100_events", round, msSince(drainStart));
  }
  return 0;
}

// 500 new supplier parts added at once, saved by the App with source "import".
int scenarioImport(const fs::path& templateDb, const fs::path& workDir, size_t repeats) {
  for (size_t sample = 0; sample < repeats; ++sample) {
    const auto path = freshCopy(templateDb, workDir, "import.db");
    auto saved = quietLoad(path);
    auto live = saved;
    auto imported = makeInventory(500, 1000 + sample, "import-");
    for (auto& item : imported.items()) live.items().push_back(std::move(item));
    const auto start = Clock::now();
    InventoryCommitDraft draft;
    draft.source = "import";
    const auto step = timed("import", "save_step", sample, [&] { return appSave(path, live, saved, draft); });
    if (!step.inventorySaved) die("import save failed");
    afterSaveRefresh("import", sample, path, step.needsCommit);
    row("import", "total", sample, msSince(start));
  }
  return 0;
}

// Ctrl+Z after one edit, as App::undoLastInventoryChange() runs it.
int scenarioUndo(const fs::path& templateDb, const fs::path& workDir, size_t repeats) {
  std::mt19937_64 random(19);
  for (size_t sample = 0; sample < repeats * 3; ++sample) {
    const auto path = freshCopy(templateDb, workDir, "undo.db");
    auto saved = quietLoad(path);
    auto live = saved;
    changeOneQuantity(live, random);
    InventoryCommitDraft editDraft;
    if (!appSave(path, live, saved, editDraft).inventorySaved) die("edit before undo failed");
    vector<InventoryCommit> commits;
    loadInventoryCommits(path, commits, false);  // the App holds this list already

    const auto start = Clock::now();
    timed("undo", "unsaved_check", sample, [&] { return inventoryCommitDiff(saved, live).size(); });
    const auto* latest = latestUndoableInventoryCommit(commits);
    if (latest == nullptr) die("nothing to undo");
    InventoryCommitDetail detail;
    if (!timed("undo", "load_commit_detail", sample, [&] { return loadInventoryCommit(path, latest->id, detail); })) {
      die("undo detail failed");
    }
    live = detail.parentSnapshot;
    InventoryCommitDraft draft;
    draft.source = "undo";
    draft.reference = latest->id;
    draft.corrective = true;
    draft.revertedCommitId = latest->id;
    draft.message = "Undid commit #" + std::to_string(latest->sequence);
    const auto step = timed("undo", "save_step", sample, [&] { return appSave(path, live, saved, draft); });
    if (!step.inventorySaved) die("undo save failed");
    afterSaveRefresh("undo", sample, path, step.needsCommit);
    row("undo", "total", sample, msSince(start));
  }
  return 0;
}

// History page: select an older commit, then restore its snapshot (App::applyHistoryRevert).
int scenarioRestore(const fs::path& templateDb, const fs::path& workDir, size_t repeats) {
  for (size_t sample = 0; sample < repeats * 3; ++sample) {
    const auto path = freshCopy(templateDb, workDir, "restore.db");
    auto saved = quietLoad(path);
    auto live = saved;
    vector<InventoryCommit> commits;
    loadInventoryCommits(path, commits, false);
    if (commits.size() < 2) die("restore needs at least two commits");
    // Newest first: pick the commit halfway back.
    const auto target = commits[commits.size() / 2];

    InventoryCommitDetail detail;
    // Moving the History selection reloads the detail (App::refreshHistoryDetail).
    if (!timed("restore", "select_commit", sample, [&] { return loadInventoryCommit(path, target.id, detail); })) {
      die("restore detail failed");
    }
    const auto start = Clock::now();
    timed("restore", "checks", sample,
          [&] { return inventoryCommitDiff(saved, live).size() + inventoryCommitDiff(live, detail.snapshot).size(); });
    live = detail.snapshot;
    InventoryCommitDraft draft;
    draft.source = "revert";
    draft.reference = target.id;
    draft.corrective = true;
    draft.revertedCommitId = target.id;
    draft.message = "Restored snapshot from commit #" + std::to_string(target.sequence);
    const auto step = timed("restore", "save_step", sample, [&] { return appSave(path, live, saved, draft); });
    if (!step.inventorySaved) die("restore save failed");
    afterSaveRefresh("restore", sample, path, step.needsCommit);
    row("restore", "total", sample, msSince(start));
  }
  return 0;
}

// Backup, then the restore App::restoreData() runs: validate, pre-restore backup, restore, reopen.
int scenarioBackup(const fs::path& templateDb, const fs::path& workDir, size_t repeats) {
  for (size_t sample = 0; sample < repeats; ++sample) {
    const auto root = workDir / ("backup-" + std::to_string(sample));
    std::error_code error;
    fs::remove_all(root, error);
    const auto data = root / "data";
    fs::create_directories(data, error);
    freshCopy(templateDb, data, "inventory.db");
    AppSettings settings;
    settings.dataDirectory = data;
    settings.completedOnboardingVersion = 1;
    if (!saveAppSettings(root / "settings.conf", settings)) die("settings save failed");
    string message;
    if (!timed("backup", "create_backup", sample, [&] {
          return createInventatoryBackup(data, root / "settings.conf", root / "bundle", "bench", message);
        })) {
      die("backup failed: " + message);
    }
    const auto start = Clock::now();
    if (!timed("backup", "validate_bundle", sample,
               [&] { return validateInventatoryBackup(root / "bundle", message); })) {
      die("validate failed: " + message);
    }
    if (!timed("backup", "pre_restore_backup", sample, [&] {
          return createInventatoryBackup(data, root / "settings.conf", root / "pre-restore", "bench", message);
        })) {
      die("pre-restore backup failed: " + message);
    }
    if (!timed("backup", "restore", sample,
               [&] { return restoreInventatoryBackup(root / "bundle", data, root / "settings.conf", message); })) {
      die("restore failed: " + message);
    }
    openWorkspace("backup-reopen", sample, data / "inventory.db");
    row("backup", "restore_total", sample, msSince(start));
    fs::remove_all(root, error);
  }
  return 0;
}

// A Scan R1 lookup request on the server thread (lookupDeviceItem), for short and long names.
int scenarioLookup(const fs::path& templateDb, const fs::path& workDir, size_t repeats) {
  const auto path = freshCopy(templateDb, workDir, "lookup.db");
  const auto store = quietLoad(path);
  const InventoryItem* shortName = nullptr;
  const InventoryItem* longName = nullptr;
  for (const auto& item : store.items()) {
    if (item.partName.size() <= kDeviceItemNameLimit && shortName == nullptr) shortName = &item;
    if (item.partName.size() > kDeviceItemNameLimit && longName == nullptr) longName = &item;
  }
  if (shortName == nullptr || longName == nullptr) die("lookup needs short and long names");
  for (size_t sample = 0; sample < repeats; ++sample) {
    timed("lookup", "name_within_40", sample,
          [&] { return lookupDeviceItem(path, {"l", shortName->machineCode}).status; });
    timed("lookup", "name_over_40", sample,
          [&] { return lookupDeviceItem(path, {"l", longName->machineCode}).status; });
  }
  return 0;
}

// Typing in the Stock search box: every key filters and ranks the whole inventory once per frame.
int scenarioSearch(const fs::path& templateDb, const fs::path& workDir, size_t repeats) {
  const auto store = quietLoad(freshCopy(templateDb, workDir, "search.db"));
  const std::pair<const char*, const char*> queries[] = {
      {"empty", ""}, {"word", "resistor"}, {"value", "10k"}, {"two_words", "100nF 0603"}, {"no_match", "zzzz"}};
  for (size_t sample = 0; sample < repeats * 5; ++sample) {
    for (const auto& [name, query] : queries) {
      timed("search", name, sample, [&] { return rankedFilterItems(store.items(), query, store.racks(), 10).size(); });
    }
    timed("search", "closest_value", sample, [&] { return findClosestPhysicalValues(store.items(), "12k").size(); });
  }
  return 0;
}

// Opening a project, or any change to it: a 100-line parts list matched against the inventory.
int scenarioBom(const fs::path& templateDb, const fs::path& workDir, size_t repeats) {
  const auto store = quietLoad(freshCopy(templateDb, workDir, "bom.db"));
  KicadBomFile bom;
  bom.ok = true;
  const std::pair<const char*, const char*> kinds[] = {{"10k", "R_0603_1608Metric"},
                                                       {"100nF", "C_0603_1608Metric"},
                                                       {"4.7k", "R_0805_2012Metric"},
                                                       {"10uF", "C_0805_2012Metric"},
                                                       {"STM32F103C8T6", "LQFP-48_7x7mm_P0.5mm"}};
  for (size_t index = 0; index < 100; ++index) {
    BomLine line;
    line.sourceRow = index + 2;
    line.designation = kinds[index % 5].first;
    line.footprint = kinds[index % 5].second;
    line.designators = {"X" + std::to_string(index)};
    line.quantityPerBoard = 1;
    bom.lines.push_back(line);
  }
  for (size_t sample = 0; sample < repeats * 5; ++sample) {
    timed("bom", "analyze_100_lines", sample, [&] { return analyzeBom(bom, store.items(), 1, {}, {}).matches.size(); });
  }
  return 0;
}

// The in-memory and read-side pieces, one at a time, to name where time goes.
int scenarioMicro(const fs::path& templateDb, const fs::path& workDir, size_t repeats) {
  const auto path = freshCopy(templateDb, workDir, "micro.db");
  const auto store = quietLoad(path);
  auto changed = store;
  changed.items().front().quantity += 1;
  vector<InventoryCommit> commits;
  loadInventoryCommits(path, commits, false);
  for (size_t sample = 0; sample < repeats; ++sample) {
    timed("micro", "store_copy", sample, [&] { return InventoryStore(store).items().size(); });
    timed("micro", "ensure_identifiers", sample, [&] {
      auto items = store.items();
      ensureInventoryIdentifiers(items);
      return items.size();
    });
    timed("micro", "validate_identifiers", sample,
          [&] { return validateInventoryIdentifiers(store.items(), store.racks()); });
    timed("micro", "reconcile_racks", sample, [&] {
      auto copy = store;
      return reconcileRackAssignments(copy);
    });
    timed("micro", "has_changes_full_diff", sample, [&] { return inventoryHasChanges(store, changed); });
    timed("micro", "movement_diff", sample, [&] { return inventoryMovementDiff(store, changed, "manual").size(); });
    timed("micro", "serialize_all_items", sample, [&] {
      size_t bytes = 0;
      for (const auto& item : store.items()) bytes += serializeItem(item).size();
      return bytes;
    });
    timed("micro", "snapshot_semantics", sample, [&] { return validateSnapshotSemantics(store, nullptr); });
    timed("micro", "plan_scan_event", sample, [&] {
      DeviceSyncEvent event{"e", "inventory.adjust", store.items().front().machineCode, 1, "d"};
      return planScannerEvent(event, store).result.status.size();
    });
    {
      SqliteConnection connection;
      if (!openDatabase(path, connection)) die("open failed");
      InventoryStore snapshot;
      timed("micro", "read_one_snapshot", sample,
            [&] { return readInventoryCommitSnapshot(connection, commits.front().id, snapshot); });
      timed("micro", "validate_full_history", sample, [&] { return validateInventoryCommitHistory(connection); });
      timed("micro", "integrity_and_full_validation", sample, [&] { return validateInventoryDatabase(connection); });
    }
    timed("micro", "load_commit_list", sample, [&] {
      vector<InventoryCommit> list;
      return loadInventoryCommits(path, list, false);
    });
    timed("micro", "load_commit_detail", sample, [&] {
      InventoryCommitDetail detail;
      return loadInventoryCommit(path, commits.front().id, detail);
    });
    timed("micro", "load_live_rows_only", sample, [&] {
      SqliteConnection connection;
      vector<InventoryItem> items;
      return openDatabase(path, connection) && loadItemsFromInventatoryTable(connection, items);
    });
  }
  return 0;
}

// Opens a database of an older version the way the App does, which upgrades the file itself.
int upgradeInPlace(const fs::path& path) {
  meta("bytes_before", std::to_string(fileSize(path)));
  {
    SqliteConnection connection;
    string error;
    if (!openDatabase(path, connection)) die("open failed");
    if (!timed("upgrade", "schema", 0, [&] { return ensureInventoryDatabaseSchema(connection, &error); })) {
      die("upgrade failed: " + error);
    }
  }
  InventoryStore store;
  if (!timed("upgrade", "load_and_shrink", 0, [&] { return store.load(path); })) die("load failed");
  meta("bytes_after", std::to_string(fileSize(path)));
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) die("usage: see the comment at the top of tools/bench/InventoryBench.cpp");
  const string command = argv[1];
  int status = 0;
  if (command == "generate") {
    if (argc != 6) die("generate <out.db> <items> <commits> <seed>");
    status = generate(argv[2], std::stoul(argv[3]), std::stoul(argv[4]), std::stoull(argv[5]));
  } else if (command == "upgrade") {
    if (argc != 3) die("upgrade <db>");
    status = upgradeInPlace(argv[2]);
  } else {
    if (argc != 5) die("<scenario> <template.db> <work-dir> <repeats>");
    const fs::path templateDb = argv[2];
    const fs::path workDir = argv[3];
    const size_t repeats = std::stoul(argv[4]);
    const std::vector<std::pair<string, std::function<int(const fs::path&, const fs::path&, size_t)>>> scenarios = {
        {"open", scenarioOpen},
        {"edit", scenarioEdit},
        {"write-variants", scenarioWriteVariants},
        {"noop-save", scenarioNoopSave},
        {"scan", scenarioScan},
        {"import", scenarioImport},
        {"undo", scenarioUndo},
        {"restore", scenarioRestore},
        {"backup", scenarioBackup},
        {"lookup", scenarioLookup},
        {"micro", scenarioMicro},
        {"search", scenarioSearch},
        {"bom", scenarioBom},
    };
    const auto found = std::find_if(scenarios.begin(), scenarios.end(),
                                    [&](const auto& entry) { return entry.first == command; });
    if (found == scenarios.end()) die("unknown scenario " + command);
    status = found->second(templateDb, workDir, repeats);
    for (const char* name : {"open.db", "edit.db", "scan.db", "import.db", "undo.db", "restore.db", "noop.db"}) {
      if (fs::exists(workDir / name)) meta(string("final_bytes_") + name, std::to_string(fileSize(workDir / name)));
    }
  }
  meta("peak_rss_kb", std::to_string(peakRssKb()));
  return status;
}
