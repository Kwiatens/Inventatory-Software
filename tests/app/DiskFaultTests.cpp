// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// A disk that fails at any step of receiving an order, finishing an import or changing the data folder.
// storage/DiskFaultTests.cpp does the same for a save, a scan, a restore and the upgrade of an old
// database.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "app/AppDriver.h"
#include "app/ProjectFixtures.h"
#include "app/StandIns.h"
#include "support/DatabaseCheck.h"
#include "support/DiskFaults.h"
#include "support/FileFixtures.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include "app/settings/AppSettings.h"
#include "core/transfer/InventoryTransfer.h"

#include <fstream>

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// Runs one step of the app with every possible disk failure in it. `open` brings the app to the
// moment before the step, `step` presses the key, and `saved` tells whether the screen says that it
// is done.
void failEveryStepOf(AppFolder& folder, const function<void(AppDriver&)>& open, const function<void(AppDriver&)>& step,
                     const function<bool(const AppDriver&)>& saved) {
  const auto original = folder.root() / "original";
  filesystem::copy(folder.data(), original, filesystem::copy_options::recursive);
  unique_ptr<AppDriver> app;
  const auto start = [&] {
    app.reset();
    filesystem::remove_all(folder.data());
    filesystem::copy(original, folder.data(), filesystem::copy_options::recursive);
    app = make_unique<AppDriver>(folder);
    open(*app);
  };
  start();
  const auto before = databaseSummary(folder.database());
  step(*app);
  assert(saved(*app));
  const auto after = databaseSummary(folder.database());
  assert(before != after);

  forEveryDiskFault(start,
                    [&] {
                      step(*app);
                      return saved(*app);
                    },
                    [&](bool claimed) {
                      const auto now = databaseSummary(folder.database());
                      assert(now == after || (!claimed && now == before));
                      // Trying again finishes it, and does not do it twice. A disk that cannot be read
                      // back locks the app until it is started again.
                      if (app->shows("Your inventory can't be opened")) return;
                      app->press("R");
                      assert(databaseSummary(folder.database()) == after);
                    });
}

void testDiskFaultWhileReceivingAnOrder() {
  AppFolder folder("disk-fault-receive");
  folder.save({stockPart("res", "Resistor 10k", 2, "RES-10K")});
  Project project;
  project.order("10K", "RES-10K", 100);
  project.confirm(folder, "10K", "res");
  project.save(folder);
  // Parts in stock while their order is still open would be received again after a crash.
  failEveryStepOf(folder, [](AppDriver& app) { openStep(app, Step::Receive); }, [](AppDriver& app) { app.press("fy"); },
                  [](const AppDriver& app) { return app.shows("Received 1 part"); });
}

void testDiskFaultWhileImporting() {
  AppFolder folder("disk-fault-import");
  auto capacitor = mergeTestItem("cap", "Capacitor 1uF", 7);
  capacitor.sku = capacitor.digikeyPartNumber = "399-CAP-ND";
  folder.save({capacitor});
  const auto file = folder.root() / "order.csv";
  ofstream(file, ios::binary) << "Index,Digi-Key Part Number,Manufacturer Part Number,Manufacturer,Description,"
                                 "Quantity,Unit Price,Extended Price\n"
                                 "1,399-CAP-ND,C0603C105K4RACTU,KEMET,CAP CER 1UF 16V X7R 0603,50,0.10,5.00\n";
  failEveryStepOf(folder,
                  [&](AppDriver& app) { app.openFile(file); },
                  [](AppDriver& app) { app.press(KeyType::Enter); },
                  [](const AppDriver& app) { return app.shows("Where they go"); });
}

// Whatever fails, the app works in the folder that it will open the next time, and in no other.
void testDiskFaultWhileChangingTheFolder() {
  AppFolder folder("disk-fault-folder");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const auto other = folder.root() / "other";
  filesystem::copy(folder.data(), other);
  const auto count = [](const filesystem::path& data) { return AppFolder::loadFrom(data).findById("led")->quantity; };
  const auto original = folder.root() / "original.db";
  filesystem::copy_file(folder.database(), original);
  const auto settingsFile = readTextFile(appSettingsPath());
  unique_ptr<AppDriver> app;
  forEveryDiskFault(
      [&] {
        app.reset();
        for (const auto& data : {folder.data(), other}) {
          filesystem::remove(data / "inventory.db-journal");
          filesystem::copy_file(original, data / "inventory.db", filesystem::copy_options::overwrite_existing);
        }
        ofstream(appSettingsPath(), ios::binary) << settingsFile;
        app = make_unique<AppDriver>(folder);
      },
      [&] {
        desktop().pick = other;
        app->openSetting("folder");
        app->press("y");
        AppSettings settings;
        return loadAppSettings(appSettingsPath(), settings) && settings.dataDirectory == other;
      },
      [&](bool changed) {
        if (app->shows("Your inventory can't be opened")) return;
        app->press(KeyType::Escape, 2);  // Drops the new folder if it is still waiting to be saved.
        app->press("1");
        app->setCount(6);
        assert(count(folder.data()) == (changed ? 5 : 6));
        assert(count(other) == (changed ? 6 : 5));
      });
}

// The backup has 5, and since then the user has counted 6. Those must be somewhere, whatever fails.
void testDiskFaultWhileRestoring() {
  AppFolder folder("disk-fault-restore");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const auto backup = folder.root() / "backup";
  string error;
  assert(createInventatoryBackup(folder.data(), appSettingsPath(), backup, "test", error));
  auto store = folder.load();
  store.items().front().quantity = 6;
  assert(store.save(folder.database()));
  const auto original = folder.root() / "original";
  filesystem::copy(folder.data(), original, filesystem::copy_options::recursive);
  const auto settingsFile = readTextFile(appSettingsPath());
  const auto countIn = [](const filesystem::path& data) {
    InventoryStore found;
    const auto* led = found.load(data / "inventory.db") ? found.findById("led") : nullptr;
    return led == nullptr ? -1 : led->quantity;
  };
  unique_ptr<AppDriver> app;
  int round = 0;
  forEveryDiskFault(
      [&] {
        app.reset();
        // Everything that the restore before this one has left behind goes out of the way.
        const auto old = folder.root() / ("round-" + to_string(++round));
        filesystem::create_directories(old);
        for (const auto& entry : filesystem::directory_iterator(folder.root())) {
          const auto name = entry.path().filename().u8string();
          if (name.rfind("data", 0) == 0 || name.rfind("Inventatory", 0) == 0) {
            filesystem::rename(entry.path(), old / entry.path().filename());
          }
        }
        filesystem::copy(original, folder.data(), filesystem::copy_options::recursive);
        ofstream(appSettingsPath(), ios::binary) << settingsFile;
        app = make_unique<AppDriver>(folder);
        desktop().pick = backup;
        app->openSetting("restore a backup");
      },
      [&] {
        app->press("y");
        return app->shows("Backup restored");
      },
      [&](bool claimed) {
        if (claimed) assert(countIn(folder.data()) == 5);
        bool found = countIn(folder.data()) == 6;
        for (const auto& entry : filesystem::directory_iterator(folder.root())) {
          if (entry.path().filename().u8string().rfind("Inventatory Pre-Restore", 0) == 0) found = found || countIn(entry.path()) == 6;
        }
        assert(found);
      });
}

}  // namespace

void inventatory_test::registerAppDiskFaultTests(TestList& tests) {
  tests.add("app", "DiskFaultWhileReceivingAnOrder", testDiskFaultWhileReceivingAnOrder);
  tests.add("app", "DiskFaultWhileImporting", testDiskFaultWhileImporting);
  tests.add("app", "DiskFaultWhileChangingTheFolder", testDiskFaultWhileChangingTheFolder);
  tests.add("app", "DiskFaultWhileRestoring", testDiskFaultWhileRestoring);
}
