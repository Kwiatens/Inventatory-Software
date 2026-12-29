// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// A disk that fails at any step of a save, a scan, a restore or the upgrade of an old database. After
// every failure the database must be healthy and hold the old state or the new one, and nothing may
// claim to be saved that is not. Receiving an order and importing need App: app/DiskFaultTests.cpp.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/DatabaseCheck.h"
#include "support/DiskFaults.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include "app/persistence/InventorySaver.h"
#include "app/scanner/ScannerEventStep.h"
#include "app/settings/AppSettings.h"
#include "core/scanner/InventatoryScanProtocol.h"
#include "core/storage/InventorySqlite.h"
#include "core/transfer/InventoryTransfer.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

filesystem::path emptyFolder(const string& name) {
  const auto folder = testTempRoot() / ("disk-fault-" + name);
  filesystem::remove_all(folder);
  filesystem::create_directories(folder);
  return folder;
}

// Two parts with one movement in the history.
InventoryStore writeInventory(const filesystem::path& path, int count) {
  InventoryStore store;
  store.items() = {mergeTestItem("part-a", "Part A", count), mergeTestItem("part-b", "Part B", 5)};
  ensureInventoryIdentifiers(store.items());
  reconcileRackAssignments(store);
  assert(store.save(path));
  assert(ensureInventoryCommitHistory(path, store));
  InventorySaver saver;
  saver.markSaved(store);
  store.findById("part-b")->quantity = 7;
  assert(saver.save(path, store, {}, chrono::steady_clock::now()).inventorySaved);
  return store;
}

void replaceFile(const filesystem::path& from, const filesystem::path& to) {
  // A failed action can leave a journal behind. It belongs to the old file.
  filesystem::remove(filesystem::path(to) += "-journal");
  filesystem::copy_file(from, to, filesystem::copy_options::overwrite_existing);
}

void testDiskFaultDuringASave() {
  const auto folder = emptyFolder("save");
  const auto original = folder / "original.db";
  const auto path = folder / "inventory.db";
  const auto saved = writeInventory(original, 5);

  const auto edit = [&](InventorySaver& saver, InventoryStore& live) {
    live = saved;
    saver.markSaved(saved);
    live.findById("part-a")->quantity = 9;
    return saver.save(path, live, {}, chrono::steady_clock::now()).inventorySaved;
  };
  InventorySaver saver;
  InventoryStore live;
  replaceFile(original, path);
  const auto before = databaseSummary(path);
  assert(edit(saver, live));
  const auto after = databaseSummary(path);
  assert(before != after);

  const int tried = forEveryDiskFault([&] { replaceFile(original, path); }, [&] { return edit(saver, live); },
                                      [&](bool claimed) {
                                        const auto now = databaseSummary(path);
                                        assert(now == after || (!claimed && now == before));
                                        assert(saver.waiting() == !claimed);
                                        assert(live.findById("part-a")->quantity == 9);
                                      });
  cout << tried << " failures tried\n";
}

void testDiskFaultDuringAScan() {
  const auto folder = emptyFolder("scan");
  const auto original = folder / "original.db";
  const auto path = folder / "inventory.db";
  const auto saved = writeInventory(original, 5);
  replaceFile(original, path);

  DeviceSyncRequest request;
  request.protocolVersion = 1;
  request.requestId = "sync-1";
  request.deviceId = "device-a";
  request.events = {{"scan-1", "inventory.adjust", saved.findById("part-a")->machineCode, 1, ""}};
  const auto accept = [&] {
    DeviceSyncResponse response;
    string error;
    return acceptDeviceSyncEvents(path, request, response, error) && response.acceptedEventIds.size() == 1;
  };
  const auto apply = [&] {
    ScannerRetryState retry;
    return runScannerEventStep(path, saved, &saved, retry, chrono::steady_clock::now(), 1).outcome ==
           ScannerEventOutcome::Committed;
  };

  // The scanner forgets a scan as soon as the reply accepts it, so it must be in the inbox by then.
  const auto before = databaseSummary(path);
  assert(accept());
  const auto stored = databaseSummary(path);
  assert(before != stored);
  const auto withScan = folder / "with-scan.db";
  filesystem::copy_file(path, withScan);
  forEveryDiskFault([&] { replaceFile(original, path); }, accept,
                    [&](bool claimed) {
                      const auto now = databaseSummary(path);
                      assert(now == stored || (!claimed && now == before));
                    });

  // Then it changes the count, once.
  assert(apply());
  const auto applied = databaseSummary(path);
  assert(applied != stored);
  forEveryDiskFault([&] { replaceFile(withScan, path); }, apply,
                    [&](bool claimed) {
                      const auto now = databaseSummary(path);
                      assert(now == applied || (!claimed && now == stored));
                    });
}

void testDiskFaultDuringTheUpgrade() {
  const auto folder = emptyFolder("upgrade");
  const auto original = folder / "original.db";
  const auto path = folder / "inventory.db";
  writeInventory(original, 5);
  const auto upgraded = databaseSummary(original);
  storeAsFullSnapshots(original);

  const auto load = [&] {
    InventoryStore store;
    return store.load(path);
  };
  // databaseSummary() opens the file again, which finishes an upgrade that has failed before.
  forEveryDiskFault([&] { replaceFile(original, path); }, load,
                    [&](bool) { assert(databaseSummary(path) == upgraded); });
}

void testDiskFaultDuringARestore() {
  const auto folder = emptyFolder("restore");
  AppSettings settings;
  settings.completedOnboardingVersion = 1;
  settings.dataDirectory = folder / "source";
  filesystem::create_directories(folder / "source");
  writeInventory(folder / "source" / "inventory.db", 50);
  assert(saveAppSettings(folder / "source.conf", settings));
  string error;
  assert(createInventatoryBackup(folder / "source", folder / "source.conf", folder / "bundle", "1.0.0", error));

  const auto data = folder / "home" / "data";
  const auto settingsFile = folder / "home" / "settings.conf";
  settings.dataDirectory = data;
  writeInventory(folder / "original.db", 5);
  const auto prepare = [&] {
    filesystem::remove_all(folder / "home");
    filesystem::create_directories(data);
    filesystem::copy_file(folder / "original.db", data / "inventory.db");
    assert(saveAppSettings(settingsFile, settings));
  };
  prepare();
  const auto before = databaseSummary(data / "inventory.db");
  const auto after = databaseSummary(folder / "bundle" / "inventory.db");
  assert(before != after);

  forEveryDiskFault(
      prepare,
      [&] {
        string problem;
        return restoreInventatoryBackup(folder / "bundle", data, settingsFile, problem);
      },
      [&](bool claimed) {
        // What the app does first when it starts again.
        string notice;
        assert(recoverInventatoryRestore(data, settingsFile, notice));
        const auto now = databaseSummary(data / "inventory.db");
        assert(now == after || (!claimed && now == before));
      });
}

}  // namespace

void inventatory_test::registerDiskFaultTests(TestList& tests) {
  tests.add("storage", "DiskFaultDuringASave", testDiskFaultDuringASave);
  tests.add("storage", "DiskFaultDuringAScan", testDiskFaultDuringAScan);
  tests.add("storage", "DiskFaultDuringTheUpgrade", testDiskFaultDuringTheUpgrade);
  tests.add("storage", "DiskFaultDuringARestore", testDiskFaultDuringARestore);
}
