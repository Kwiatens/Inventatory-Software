// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Backup, restore, another data folder, a damaged folder, and quitting.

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

#include "app/common/AppActionSupport.h"
#include "app/settings/AppSettings.h"
#include "core/transfer/InventoryTransfer.h"
#include "platform/security/CredentialStore.h"

#include <fstream>
#ifndef _WIN32
#include <unistd.h>
#endif

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

void writeFile(const filesystem::path& path, const string& text) { ofstream(path, ios::binary) << text; }

// The folder whose name starts like this, such as "Inventatory Backup 2026-12-24 ...".
filesystem::path findFolder(const filesystem::path& parent, const string& start) {
  for (const auto& entry : filesystem::directory_iterator(parent)) {
    if (entry.path().filename().u8string().rfind(start, 0) == 0) return entry.path();
  }
  return {};
}

// The folder that the app will open when it starts the next time.
filesystem::path savedDataFolder() {
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  return settings.dataDirectory;
}

// Another inventory in a folder of its own: 100 fuses.
filesystem::path makeOtherInventory(const AppFolder& folder) {
  const auto other = folder.root() / "other";
  filesystem::create_directories(other);
  InventoryStore store;
  store.items() = {mergeTestItem("fuse", "Fuse", 100)};
  ensureInventoryIdentifiers(store.items());
  reconcileRackAssignments(store);
  assert(store.save(other / "inventory.db"));
  assert(ensureInventoryCommitHistory(other / "inventory.db", store));
  return other;
}

int countIn(const filesystem::path& folder, const string& itemId) {
  const auto store = AppFolder::loadFrom(folder);
  const auto* item = store.findById(itemId);
  return item == nullptr ? -1 : item->quantity;
}

filesystem::path makeBackup(AppDriver& app, const AppFolder& folder) {
  filesystem::create_directories(folder.root() / "backups");
  desktop().pick = folder.root() / "backups";
  app.press("6k");
  const auto backup = findFolder(folder.root() / "backups", "Inventatory Backup");
  assert(!backup.empty());
  return backup;
}

void switchFolder(AppDriver& app, const filesystem::path& folder) {
  desktop().pick = folder;
  app.press("6b");
  app.press("s");
}

// Restore

void testRestoreBringsBackTheBackup() {
  AppFolder folder("restore");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  const auto backup = makeBackup(app, folder);
  app.press("1");
  app.press("++++");
  assert(folder.count("led") == 9);

  desktop().pick = backup;
  app.press("6r");
  assert(folder.count("led") == 9);  // It asks for a second press.
  assert(app.shows("This backup has 1 part."));
  app.press("r");
  assert(folder.count("led") == 5);
  // Messages have one line, so it names nothing that was never set up.
  assert(app.shows("Backup restored: 1 part."));
  assert(!app.shows("TME"));
  assert(!app.shows("Pair the scanner"));
  // The nine are not lost: they were backed up first.
  assert(countIn(findFolder(folder.root(), "Inventatory Pre-Restore"), "led") == 9);
  // And the app goes on with the restored inventory.
  app.press("1+");
  assert(folder.count("led") == 6);
  databaseSummary(folder.database());
}

// The second press counts only for the restore, not for something else that was asked in between.
void testRestoreAsksAgainAfterAnotherQuestion() {
  AppFolder folder("restore-asks");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  const auto backup = makeBackup(app, folder);
  app.press("1+");
  desktop().pick = backup;
  app.press("6r");
  app.press(KeyType::Right, 5);  // Scan R1
  app.press("x");                // discard its failed scans?
  app.press(KeyType::Left, 5);
  app.press("r");
  assert(folder.count("led") == 6);
}

// The app stops in the middle of a restore into its folder. `at` is what the restore was about to write into
// its journal.
void cutARestoreOff(const AppFolder& folder, const filesystem::path& backup, const string& at) {
  InventoryTransferTestHooks hooks;
  hooks.replaceFile = [&](const filesystem::path& from, const filesystem::path& to, string&) {
    if (to.filename().u8string().find("restore-journal") != string::npos &&
        readTextFile(from).find(at) != string::npos) {
      throw runtime_error("the app stops");
    }
    filesystem::rename(from, to);
    return true;
  };
  string error;
  assert(!restoreInventatoryBackup(backup, folder.data(), appSettingsPath(), error, &hooks));
}

// The restore is taken back at the next start, and with it the settings that came with the backup.
void testATakenBackRestoreLeavesNoSettingsBehind() {
  AppFolder folder("restore-settings-back");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.lowStockThreshold = 41;
  assert(saveAppSettings(appSettingsPath(), settings));
  filesystem::path backup;
  {
    AppDriver app(folder);
    backup = makeBackup(app, folder);
    assert(app.quit());
  }
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.lowStockThreshold = 7;
  assert(saveAppSettings(appSettingsPath(), settings));
  cutARestoreOff(folder, backup, "settings_activated");
  assert(loadAppSettings(appSettingsPath(), settings));
  assert(settings.lowStockThreshold == 41);

  const auto other = makeOtherInventory(folder);
  AppDriver app(folder);
  assert(app.shows("was rolled back"));
  switchFolder(app, other);  // Saves all settings.
  assert(savedDataFolder() == other);
  assert(loadAppSettings(appSettingsPath(), settings));
  assert(settings.lowStockThreshold == 7);
}

// The restore is cut off while the data folder is moved aside. The user opens another inventory, works there,
// and comes back.
void testAnUnfinishedRestoreIsFinishedWhenItsFolderOpens() {
  AppFolder folder("restore-comes-back");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const auto other = makeOtherInventory(folder);
  filesystem::path backup;
  {
    AppDriver app(folder);
    backup = makeBackup(app, folder);
    app.press("1+");
    assert(app.quit());
  }
  cutARestoreOff(folder, backup, "activating");
  assert(!filesystem::exists(folder.data()));
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.dataDirectory = other;
  settings.lowStockThreshold = 41;
  assert(saveAppSettings(appSettingsPath(), settings));

  AppDriver app(folder);
  assert(app.shows("Fuse"));
  app.press("+");
  assert(countIn(other, "fuse") == 101);
  switchFolder(app, folder.data());
  assert(app.shows("was rolled back"));
  assert(savedDataFolder() == folder.data());
  assert(folder.count("led") == 6);
  app.press("1");
  assert(app.shows("Red LED"));
  assert(loadAppSettings(appSettingsPath(), settings));
  assert(settings.lowStockThreshold == 41);
}

// The folder with the unfinished restore cannot be opened after all, so the app stays where it is. The next
// start must not follow the settings that came back with the restore.
void testAFolderThatStaysClosedChangesNoSettings() {
  AppFolder folder("restore-stays-closed");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const auto other = makeOtherInventory(folder);
  filesystem::path backup;
  {
    AppDriver app(folder);
    backup = makeBackup(app, folder);
    assert(app.quit());
  }
  writeFile(folder.data() / "quick_labels.conf", "no labels");
  cutARestoreOff(folder, backup, "activating");
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.dataDirectory = other;
  assert(saveAppSettings(appSettingsPath(), settings));

  AppDriver app(folder);
  switchFolder(app, folder.data());
  assert(folder.count("led") == 5);
  assert(savedDataFolder() == other);
}

// The app is locked because of another folder, and the one that the user picks waits for its restore.
void testALockedAppOpensAFolderWithAnUnfinishedRestore() {
  AppFolder folder("restore-from-locked");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const auto other = makeOtherInventory(folder);
  filesystem::path backup;
  {
    AppDriver app(folder);
    backup = makeBackup(app, folder);
    app.press("1+");
    assert(app.quit());
  }
  cutARestoreOff(folder, backup, "activating");
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.dataDirectory = other;
  assert(saveAppSettings(appSettingsPath(), settings));
  writeFile(other / "inventory.db", "damaged");

  AppDriver app(folder);
  assert(app.shows("Your inventory cannot be opened"));
  desktop().pick = folder.data();
  app.press("d");
  assert(app.shows("was rolled back"));
  assert(folder.count("led") == 6);
  assert(app.shows("Red LED"));
  assert(savedDataFolder() == folder.data());
}

void testRestoreNeedsABackupOfTheCurrentData() {
  AppFolder folder("restore-no-safety");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  const auto backup = makeBackup(app, folder);
  app.press("1+");
  desktop().pick = backup;
  app.press("6r");
  {
    // The first thing that a restore writes is the backup of what is there now.
    const DiskFaults faults(DiskFaults::Kind::DiskFull, 1, DiskFaults::Then::Works);
    app.press("r");
    assert(faults.happened());
  }
  assert(folder.count("led") == 6);
}

void testARestoreEndsThePairingOfTheScanner() {
  AppFolder folder("restore-token");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  const auto backup = makeBackup(app, folder);
  assert(keyring().secrets.size() == 1);
  desktop().pick = backup;
  app.press("6rr");
  assert(keyring().secrets.empty());
}

// The settings page still holds a draft from before the restore. Saving it keeps the restored labels.
void testSettingsSavedAfterARestoreKeepTheRestoredLabels() {
  AppFolder folder("restore-labels");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  assert(saveQuickLabels(quickLabelsPath(folder.data()), {"GND"}, 1));
  AppDriver app(folder);
  const auto backup = makeBackup(app, folder);
  assert(saveQuickLabels(backup / "quick_labels.conf", {"GND"}, 1));
  app.press(KeyType::Right, 4);  // Quick labels: remove the only one.
  app.press("xs");
  vector<string> labels;
  uint32_t revision = 0;
  assert(loadQuickLabels(quickLabelsPath(folder.data()), labels, revision));
  assert(labels.empty());

  app.press(KeyType::Left, 4);
  desktop().pick = backup;
  app.press("rr");
  app.press("e");  // Change another setting and save.
  app.press("7");
  app.press(KeyType::Enter);
  app.press("s");
  assert(loadQuickLabels(quickLabelsPath(folder.data()), labels, revision));
  assert(labels == vector<string>{"GND"});
}

// Another data folder

void testChangingTheFolderOpensTheOtherInventory() {
  AppFolder folder("switch");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const auto other = makeOtherInventory(folder);
  AppDriver app(folder);
  switchFolder(app, other);
  assert(savedDataFolder() == other);
  app.press("1+");
  assert(countIn(other, "fuse") == 101);
  assert(folder.count("led") == 5);
}

void testAnUnsavedChangeStopsAFolderChange() {
  AppFolder folder("switch-unsaved");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const auto other = makeOtherInventory(folder);
  AppDriver app(folder);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press("+");
    switchFolder(app, other);
  }
  assert(savedDataFolder() == folder.data());
  app.press("R");
  assert(folder.count("led") == 6);
}

// The scan would stay behind in the old folder, so the first press only says so.
void testAWaitingScanWarnsBeforeAFolderChange() {
  AppFolder folder("switch-scan");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const auto other = makeOtherInventory(folder);
  AppDriver app(folder);
  folder.scan("led", 1);
  switchFolder(app, other);
  assert(savedDataFolder() == folder.data());
  app.press("s");
  assert(savedDataFolder() == other);
}

// Both inventories have the project "psu". In the second one its parts list is an older one, with a single
// resistor, and it must not be built with the three of the first.
void testAnotherInventoryForgetsTheOpenProject() {
  AppFolder folder("switch-project");
  folder.save({stockPart("res", "Resistor 10k", 20, "RES-10K")});
  Project older;
  older.saved.bomText = "\"Id\";\"Designator\";\"Footprint\";\"Quantity\";\"Designation\";\"Supplier and ref\";\n"
                        "1;\"R1\";\"R_0603_1608Metric\";1;\"10K\";;;\n";
  older.confirm(folder, "10K", "res");
  older.save(folder);
  const auto other = folder.root() / "other";
  filesystem::create_directories(other);
  filesystem::copy_file(folder.database(), other / "inventory.db");
  Project newer;
  newer.confirm(folder, "10K", "res");
  newer.save(folder);

  AppDriver app(folder);
  openStep(app, Step::Confirm);
  switchFolder(app, other);
  assert(savedDataFolder() == other);
  app.press("4");
  assert(app.shows("psu"));
  assert(!app.shows("100nF"));
  app.press("f");  // builds the project that is open, if one still is
  app.press(KeyType::Enter, 6);
  app.press("y");
  assert(countIn(other, "res") != 17);
}

// The files of a backup have checksums. Working in it would spoil it.
void testABackupIsNotOpenedAsTheDataFolder() {
  AppFolder folder("switch-backup");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  const auto backup = makeBackup(app, folder);
  switchFolder(app, backup);
  app.press("1+");
  string error;
  assert(validateInventatoryBackup(backup, error));
  assert(savedDataFolder() == folder.data());
}

// Damaged files

void testADamagedDatabaseIsLeftAlone() {
  AppFolder folder("damaged-database");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const string damaged = "this was a database " + string(5000, 'x');
  writeFile(folder.database(), damaged);
  AppDriver app(folder);
  app.press("n+R");
  app.quit();
  assert(readTextFile(folder.database()) == damaged);
}

void testDamagedSettingsAreLeftAlone() {
  AppFolder folder("damaged-settings");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  writeFile(appSettingsPath(), "not settings");
  AppDriver app(folder);
  app.press("n+");
  app.quit();
  assert(readTextFile(appSettingsPath()) == "not settings");
  // No empty inventory in the usual folder either, that would look like a lost one.
  for (const auto& entry : filesystem::recursive_directory_iterator(folder.root())) {
    if (entry.path().filename() == "inventory.db") assert(entry.path() == folder.database());
  }
}

// The inventory can be read, but the settings of the scanner next to it cannot.
void testNothingIsWrittenWhileTheFolderNeedsHelp() {
  AppFolder folder("needs-help");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  writeFile(folder.data() / "inventatory_scanner.conf", "not settings");
  const auto before = readTextFile(folder.database());
  AppDriver app(folder);
  app.press("+");
  assert(!app.quit());
  assert(readTextFile(folder.database()) == before);
  assert(readTextFile(folder.data() / "inventatory_scanner.conf") == "not settings");
}

// The damaged file stays, in case somebody can still save something from it.
void testABackupComesBackNextToADamagedFolder() {
  AppFolder folder("damaged-backup");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  filesystem::path backup;
  {
    AppDriver app(folder);
    backup = makeBackup(app, folder);
  }
  writeFile(folder.database(), "damaged");
  AppDriver app(folder);
  desktop().pick = backup;
  app.press("d");
  assert(app.shows("backup"));
  assert(savedDataFolder() == folder.data());  // It asks first.
  app.press(KeyType::Escape);
  assert(!app.closing());
  assert(savedDataFolder() == folder.data());

  desktop().pick = backup;
  app.press("dy");
  setTestNote(app.screen());
  assert(app.shows("Red LED"));
  setTestNote("");
  const auto restored = savedDataFolder();
  assert(restored != folder.data());
  assert(restored.parent_path() == folder.data().parent_path());
  assert(countIn(restored, "led") == 5);
  assert(readTextFile(folder.database()) == "damaged");
  string error;
  assert(validateInventatoryBackup(backup, error));
  app.press("1+");
  assert(countIn(restored, "led") == 6);
}

// A folder that is not there

void testAMissingFolderIsNotReplacedByAnEmptyInventory() {
  AppFolder folder("missing-folder");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const auto unplugged = folder.root() / "unplugged";
  filesystem::rename(folder.data(), unplugged);
  {
    AppDriver app(folder);
    app.press("n+R1");
    app.tick();
    app.press("q");
    assert(app.quit());
  }
  assert(!filesystem::exists(folder.data()));
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.printerQueue = kTestPrinterName;
  assert(saveAppSettings(appSettingsPath(), settings));
  AppDriver app(folder);
  assert(app.shows(folder.data().u8string()));  // It names the folder,
  assert(!app.shows("printer"));                // and talks about nothing else.
  filesystem::rename(unplugged, folder.data());  // The drive is plugged in.
  assert(app.waitUntil([&] { return app.shows("Red LED"); }));
  app.press("+");
  assert(folder.count("led") == 6);
}

// The folder where a drive appears is often still there without the drive, and empty.
void testAnEmptyFolderIsNotTakenForTheInventory() {
  AppFolder folder("empty-mount");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const auto unplugged = folder.root() / "unplugged";
  filesystem::rename(folder.data(), unplugged);
  filesystem::create_directories(folder.data());
  {
    AppDriver app(folder);
    app.press("n+");
    app.quit();
  }
  assert(filesystem::is_empty(folder.data()));
  AppDriver app(folder);
  desktop().pick = folder.data();
  app.press("d");
  assert(filesystem::is_empty(folder.data()));  // It asks before it starts a new inventory.
  app.press("y");
  assert(app.shows("Stock"));
  assert(filesystem::exists(folder.database()));
}

#ifndef _WIN32
// The folder belongs to another user of this computer.
void testAFolderWithoutAccessSaysSo() {
  if (geteuid() == 0) return;  // Root may read everything.
  AppFolder folder("no-access");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  for (const auto& closed : {folder.data(), folder.database()}) {
    const auto before = filesystem::status(closed).permissions();
    filesystem::permissions(closed, filesystem::perms::none);
    {
      AppDriver app(folder);
      setTestNote(app.screen());
      assert(app.shows("not allowed to open"));
    }
    filesystem::permissions(closed, before);
  }
  setTestNote("");
}

// The drive is not there, and the folder that the user picks instead cannot be used. Going back to the old one must not
// make an empty inventory in its place.
void testAFolderThatFailsLeavesTheMissingOneAlone() {
  if (geteuid() == 0) return;
  AppFolder folder("fails-while-missing");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const auto unplugged = folder.root() / "unplugged";
  filesystem::rename(folder.data(), unplugged);
  const auto closed = folder.root() / "closed";
  filesystem::create_directories(closed);
  filesystem::permissions(closed, filesystem::perms::owner_write, filesystem::perm_options::remove);
  {
    AppDriver app(folder);
    desktop().pick = closed;
    app.press("dy");
    const auto shown = app.screen();
    filesystem::permissions(closed, filesystem::perms::owner_write, filesystem::perm_options::add);
    setTestNote(shown);
    assert(shown.find("read-only") != string::npos);
    assert(!filesystem::exists(folder.data()));
    assert(shown.find("folder is not there") != string::npos);
    setTestNote("");
    filesystem::rename(unplugged, folder.data());
    assert(app.waitUntil([&] { return app.shows("Red LED"); }));
    app.press("+");
  }
  assert(folder.count("led") == 6);
}

// The app is locked because it cannot read its settings. A folder that cannot be used changes nothing about that.
void testAFolderThatFailsKeepsTheAppLocked() {
  if (geteuid() == 0) return;
  AppFolder folder("fails-while-locked");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  writeFile(appSettingsPath(), "not settings");
  const auto closed = folder.root() / "closed";
  filesystem::create_directories(closed);
  filesystem::permissions(closed, filesystem::perms::owner_write, filesystem::perm_options::remove);
  AppDriver app(folder);
  desktop().pick = closed;
  app.press("dy");
  const auto shown = app.screen();
  filesystem::permissions(closed, filesystem::perms::owner_write, filesystem::perm_options::add);
  setTestNote(shown);
  assert(shown.find("read-only") != string::npos);
  assert(readTextFile(appSettingsPath()) == "not settings");
  app.press("n+");
  for (const auto& entry : filesystem::recursive_directory_iterator(folder.root())) {
    if (entry.path().filename() == "inventory.db") assert(entry.path() == folder.database());
  }
  setTestNote("");
  // The right folder still works, and then the settings are written.
  desktop().pick = folder.data();
  app.press("d");
  assert(app.shows("Red LED"));
  assert(savedDataFolder() == folder.data());
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  assert(settings.completedOnboardingVersion > 0);  // Not a new user who may get an empty inventory.
}

// The user said no to the keyring earlier. The other folder has a scanner of its own, and its key is worth one question.
void testAnotherFolderMayAskTheKeyringAgain() {
  AppFolder folder("folder-keyring");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  folder.setUpStores(true);
  const auto other = makeOtherInventory(folder);
  InventatoryScanConfig config;
  config.setupComplete = true;
  config.deviceId = "device-a";
  assert(saveInventatoryScanConfig(folder.data() / "inventatory_scanner.conf", config));
  assert(saveInventatoryScanConfig(other / "inventatory_scanner.conf", config));
  for (const auto& paired : {folder.data(), other}) {
    assert(CredentialStore::writeForWorkspace(paired, app_actions::kInventatoryScanTokenCredential, string(64, 'a')));
  }
  keyring().locked = true;
  AppDriver app(folder);
  assert(keyring().questions == 1);
  switchFolder(app, other);
  assert(savedDataFolder() == other);
  setTestNote(to_string(keyring().questions) + " questions");
  assert(keyring().questions == 2);
  setTestNote("");
}

// Nobody can guess from "could not save" that the drive is write-protected.
void testAReadOnlyFolderIsNamedAsTheReason() {
  if (geteuid() == 0) return;
  AppFolder folder("read-only");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  const auto files = {folder.database(), folder.data()};
  for (const auto& path : files) {
    filesystem::permissions(path, filesystem::perms::owner_write, filesystem::perm_options::remove);
  }
  app.press("+");
  const auto shown = app.screen();
  app.press("q");
  const auto question = app.screen();
  for (const auto& path : files) {
    filesystem::permissions(path, filesystem::perms::owner_write, filesystem::perm_options::add);
  }
  setTestNote(shown);
  assert(shown.find("read-only") != string::npos);
  setTestNote(question);
  assert(question.find("Unsaved settings") == string::npos);
  setTestNote("");
}
#endif

void testAnotherFolderSaysWhatIsInIt() {
  AppFolder folder("say-what-is-in-it");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const auto other = makeOtherInventory(folder);
  const auto empty = folder.root() / "empty";
  filesystem::create_directories(empty);
  AppSettings settings;
  assert(loadAppSettings(appSettingsPath(), settings));
  settings.printerQueue = kTestPrinterName;
  assert(saveAppSettings(appSettingsPath(), settings));
  AppDriver app(folder);
  desktop().pick = empty;
  app.press("6b");
  assert(app.shows("No inventory in that folder"));
  app.press("s");
  for (int tick = 0; tick < 100; ++tick) {  // The state of the printer comes in, and it is not what matters now.
    app.tick();
    this_thread::sleep_for(chrono::milliseconds(1));
  }
  assert(app.shows("new and empty"));
  switchFolder(app, other);
  assert(app.shows("Opened 1 part"));
}

// Quitting

void testQuittingAsksAboutAnUnsavedChange() {
  AppFolder folder("quit-unsaved");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press("+q");
    assert(!app.closing());
  }
  app.press("s");
  assert(app.closing());
  assert(app.quit());
  assert(folder.count("led") == 6);
}

// The app can also be closed from outside, with no time for a question.
void testClosingTheAppSavesWhatIsLeft() {
  AppFolder folder("quit-saves");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press("+");
  }
  assert(app.quit());
  assert(folder.count("led") == 6);
}

// Reloading the stock clears the message about the project, but the project is still unsaved.
void testQuittingAsksAboutAnUnsavedProject() {
  AppFolder folder("quit-project");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project().save(folder);
  AppDriver app(folder);
  app.press("4");
  app.press(KeyType::Enter);
  {
    const DiskFaults faults(DiskFaults::Kind::DiskFull);
    app.press("+");
  }
  app.press("1rq");
  assert(!app.closing());
}

// The restored data is damaged on the way, and the old data cannot be put back either. Whatever the app
// wrote now could go into the wrong inventory, so it writes nothing until it has started again.
void testARestoreThatCannotBeTakenBackLocksTheApp() {
  bool locked = false;
  for (int operation = 1; !locked; operation += 5) {
    AppFolder folder("restore-locked-" + to_string(operation));
    folder.save({mergeTestItem("led", "Red LED", 5)});
    AppDriver app(folder);
    const auto backup = makeBackup(app, folder);
    app.press("1++");
    desktop().pick = backup;
    app.press("6r");
    {
      const DiskFaults faults(DiskFaults::Kind::Broken, operation);
      faults.alsoWhenItFails([] {
        // The copy of the old settings is what the app would put back.
        const auto copy = findFolder(appSettingsPath().parent_path(), appSettingsPath().filename().string() + ".restore-old");
        if (copy.empty()) return;
        filesystem::remove(copy);
        filesystem::create_directory(copy);
      });
      app.press("r");
      assert(faults.happened());  // otherwise the restore worked, and no operation was the right one
    }
    locked = app.shows("could not finish safely");
    if (!locked) continue;
    const auto files = [&] { return readTextFile(folder.database()) + readTextFile(folder.data() / "activity.tsv"); };
    const auto before = files();
    app.press("1+");
    app.press("R");
    assert(files() == before);
    assert(app.shows("Your inventory cannot be opened"));
  }
}

// A part from an older version has no code yet, so the app gives it one when it opens the inventory. The
// code cannot be saved. The next change is still written into the history.
void testAChangeAfterAFailedRepairIsInTheHistory() {
  AppFolder folder("repair-failed");
  folder.save({mergeTestItem("led", "A LED", 5), mergeTestItem("fuse", "B fuse", 7)});
  {
    SqliteConnection connection;
    assert(openDatabase(folder.database(), connection));
    assert(execSql(connection, "UPDATE inventatory_items SET machine_code='' WHERE id='fuse'"));
  }
  optional<FailingStatement> refused(in_place, "INTO inventatory_items");
  AppDriver app(folder);
  assert(refused->happened());
  refused.reset();
  app.press("+");
  assert(folder.count("led") == 6);
  databaseSummary(folder.database());
  app.press(KeyType::CtrlZ);
  assert(folder.count("led") == 5);
}

// In the next three tests something in the inventory keeps refusing every change, while the disk is fine.
constexpr const char* kEveryChange = "INTO inventatory_inventory_commits";

// Going to the other inventory, which works, would leave the change behind.
void testAChangeThatCannotBeSavedKeepsTheFolder() {
  AppFolder folder("switch-refused");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const auto other = makeOtherInventory(folder);
  AppDriver app(folder);
  const FailingStatement refused(kEveryChange, FailingStatement::kEvery);
  app.press("+");
  switchFolder(app, other);
  assert(refused.happened());
  assert(savedDataFolder() == folder.data());
}

// The backup would not have it, and the user would trust it.
void testAChangeThatCannotBeSavedStopsABackup() {
  AppFolder folder("backup-refused");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  filesystem::create_directories(folder.root() / "backups");
  desktop().pick = folder.root() / "backups";
  const FailingStatement refused(kEveryChange, FailingStatement::kEvery);
  app.press("+6k");
  assert(refused.happened());
  assert(filesystem::is_empty(folder.root() / "backups"));
}

// It would be neither in the restored inventory nor in the backup that is made before a restore.
void testAChangeThatCannotBeSavedStopsARestore() {
  AppFolder folder("restore-refused");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  AppDriver app(folder);
  const auto backup = makeBackup(app, folder);
  app.press("1++");
  {
    const FailingStatement refused(kEveryChange, FailingStatement::kEvery);
    app.press("+");
    desktop().pick = backup;
    app.press("6rr");
    assert(refused.happened());
  }
  assert(folder.count("led") == 7);
  app.press("1R");
  assert(folder.count("led") == 8);
}

// The parts can be read, but a project cannot. An empty Projects page would look as if nothing was ordered.
void testDamagedProjectsAreLeftAlone() {
  AppFolder folder("damaged-projects");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  Project().save(folder);
  {
    SqliteConnection connection;
    assert(openDatabase(folder.database(), connection));
    assert(execSql(connection, "UPDATE inventatory_bom_projects SET enrichment='v1:malformed'"));
  }
  const auto before = readTextFile(folder.database());
  AppDriver app(folder);
  app.press("+");
  assert(!app.quit());
  assert(readTextFile(folder.database()) == before);
}

// The list of what happened is not worth stopping for, but what is in the file stays there.
void testADamagedActivityListIsLeftAlone() {
  AppFolder folder("damaged-activity");
  folder.save({mergeTestItem("led", "Red LED", 5)});
  const string damaged = "\x01 not a list";
  writeFile(folder.data() / "activity.tsv", damaged);
  AppDriver app(folder);
  app.press("+");
  app.quit();
  assert(folder.count("led") == 6);
  assert(readTextFile(folder.data() / "activity.tsv") == damaged);
}

}  // namespace

void inventatory_test::registerAppFolderTests(TestList& tests) {
  tests.add("app", "RestoreBringsBackTheBackup", testRestoreBringsBackTheBackup);
  tests.add("app", "RestoreAsksAgainAfterAnotherQuestion", testRestoreAsksAgainAfterAnotherQuestion);
  tests.add("app", "RestoreNeedsABackupOfTheCurrentData", testRestoreNeedsABackupOfTheCurrentData);
  tests.add("app", "ATakenBackRestoreLeavesNoSettingsBehind", testATakenBackRestoreLeavesNoSettingsBehind);
  tests.add("app", "AnUnfinishedRestoreIsFinishedWhenItsFolderOpens", testAnUnfinishedRestoreIsFinishedWhenItsFolderOpens);
  tests.add("app", "AFolderThatStaysClosedChangesNoSettings", testAFolderThatStaysClosedChangesNoSettings);
  tests.add("app", "ALockedAppOpensAFolderWithAnUnfinishedRestore", testALockedAppOpensAFolderWithAnUnfinishedRestore);
  tests.add("app", "ARestoreEndsThePairingOfTheScanner", testARestoreEndsThePairingOfTheScanner);
  tests.add("app", "SettingsSavedAfterARestoreKeepTheRestoredLabels", testSettingsSavedAfterARestoreKeepTheRestoredLabels);
  tests.add("app", "ChangingTheFolderOpensTheOtherInventory", testChangingTheFolderOpensTheOtherInventory);
  tests.add("app", "AnUnsavedChangeStopsAFolderChange", testAnUnsavedChangeStopsAFolderChange);
  tests.add("app", "AWaitingScanWarnsBeforeAFolderChange", testAWaitingScanWarnsBeforeAFolderChange);
  tests.add("app", "AnotherInventoryForgetsTheOpenProject", testAnotherInventoryForgetsTheOpenProject);
  tests.add("app", "ABackupIsNotOpenedAsTheDataFolder", testABackupIsNotOpenedAsTheDataFolder);
  tests.add("app", "ADamagedDatabaseIsLeftAlone", testADamagedDatabaseIsLeftAlone);
  tests.add("app", "DamagedSettingsAreLeftAlone", testDamagedSettingsAreLeftAlone);
  tests.add("app", "NothingIsWrittenWhileTheFolderNeedsHelp", testNothingIsWrittenWhileTheFolderNeedsHelp);
  tests.add("app", "ABackupComesBackNextToADamagedFolder", testABackupComesBackNextToADamagedFolder);
  tests.add("app", "AMissingFolderIsNotReplacedByAnEmptyInventory", testAMissingFolderIsNotReplacedByAnEmptyInventory);
  tests.add("app", "AnEmptyFolderIsNotTakenForTheInventory", testAnEmptyFolderIsNotTakenForTheInventory);
#ifndef _WIN32
  tests.add("app", "AFolderWithoutAccessSaysSo", testAFolderWithoutAccessSaysSo);
  tests.add("app", "AFolderThatFailsLeavesTheMissingOneAlone", testAFolderThatFailsLeavesTheMissingOneAlone);
  tests.add("app", "AFolderThatFailsKeepsTheAppLocked", testAFolderThatFailsKeepsTheAppLocked);
  tests.add("app", "AReadOnlyFolderIsNamedAsTheReason", testAReadOnlyFolderIsNamedAsTheReason);
#endif
  tests.add("app", "AnotherFolderMayAskTheKeyringAgain", testAnotherFolderMayAskTheKeyringAgain);
  tests.add("app", "AnotherFolderSaysWhatIsInIt", testAnotherFolderSaysWhatIsInIt);
  tests.add("app", "QuittingAsksAboutAnUnsavedChange", testQuittingAsksAboutAnUnsavedChange);
  tests.add("app", "ClosingTheAppSavesWhatIsLeft", testClosingTheAppSavesWhatIsLeft);
  tests.add("app", "QuittingAsksAboutAnUnsavedProject", testQuittingAsksAboutAnUnsavedProject);
  tests.add("app", "ARestoreThatCannotBeTakenBackLocksTheApp", testARestoreThatCannotBeTakenBackLocksTheApp);
  tests.add("app", "AChangeAfterAFailedRepairIsInTheHistory", testAChangeAfterAFailedRepairIsInTheHistory);
  tests.add("app", "AChangeThatCannotBeSavedKeepsTheFolder", testAChangeThatCannotBeSavedKeepsTheFolder);
  tests.add("app", "ADamagedActivityListIsLeftAlone", testADamagedActivityListIsLeftAlone);
  tests.add("app", "DamagedProjectsAreLeftAlone", testDamagedProjectsAreLeftAlone);
  tests.add("app", "AChangeThatCannotBeSavedStopsARestore", testAChangeThatCannotBeSavedStopsARestore);
  tests.add("app", "AChangeThatCannotBeSavedStopsABackup", testAChangeThatCannotBeSavedStopsABackup);
}
