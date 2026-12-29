// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Backup and restore.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/FileFixtures.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include "App.h"
#include "core/bom/BomProjectStore.h"
#include "core/inventory/Inventory.h"
#include "core/scanner/InventatoryScanProtocol.h"
#include "core/storage/InventorySqlite.h"
#include "core/transfer/CsvExport.h"
#include "core/transfer/InventoryTransfer.h"
#include "core/transfer/InventoryTransferPrivate.h"

#ifndef _WIN32
#include <unistd.h>
#endif

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// A workspace with one stocked item and its commit history.
void createTransferTestWorkspace(const filesystem::path& folder) {
  filesystem::create_directories(folder);
  InventoryStore store;
  InventoryItem item;
  item.id = "link-item";
  item.partName = "Link resistor";
  item.category = "Resistors";
  item.quantity = 7;
  item.lastUpdated = 1710000000;
  store.items().push_back(item);
  ensureInventoryIdentifiers(store.items());
  reconcileRackAssignments(store);
  assert(store.save(folder / "inventory.db"));
  assert(ensureInventoryCommitHistory(folder / "inventory.db", store));
}

#ifndef _WIN32
void testBackupAndRestoreThroughDataFolderLinks() {
  const auto root = testTempRoot() / ("inventatory-transfer-link-test-" + to_string(getpid()));
  error_code ignored;
  filesystem::remove_all(root, ignored);
  const auto source = root / "source";
  createTransferTestWorkspace(source);
  AppSettings sourceSettings;
  sourceSettings.dataDirectory = source;
  sourceSettings.completedOnboardingVersion = 1;
  assert(saveAppSettings(root / "source-settings.conf", sourceSettings));

  // A data folder that is a link can be backed up.
  const auto linkedSource = root / "linked-source";
  filesystem::create_directory_symlink(source, linkedSource);
  string error;
  assert(createInventatoryBackup(linkedSource, root / "source-settings.conf", root / "bundle", "1.0.0", error));
  assert(validateInventatoryBackup(root / "bundle", error));
  assert(!createInventatoryBackup(root / "no-such-folder", root / "source-settings.conf", root / "bundle-2", "1.0.0",
                                  error));
  filesystem::create_directory_symlink(root / "missing-folder", root / "dangling");
  assert(!createInventatoryBackup(root / "dangling", root / "source-settings.conf", root / "bundle-3", "1.0.0", error));
  assert(error.find("link") != string::npos);

  // Restore through a linked data folder activates the real folder and keeps the link.
  const auto realTarget = root / "real-target";
  filesystem::create_directories(realTarget);
  InventoryStore oldStore;
  InventoryItem oldItem;
  oldItem.id = "old-item";
  oldItem.partName = "Old stock";
  oldStore.items().push_back(oldItem);
  assert(oldStore.save(realTarget / "inventory.db"));
  writeTextFile(realTarget / "notes.txt", "user file");
  const auto linkedTarget = root / "linked-target";
  filesystem::create_directory_symlink(realTarget, linkedTarget);
  AppSettings targetSettings;
  targetSettings.dataDirectory = linkedTarget;
  targetSettings.completedOnboardingVersion = 1;
  assert(saveAppSettings(root / "target-settings.conf", targetSettings));
  assert(restoreInventatoryBackup(root / "bundle", linkedTarget, root / "target-settings.conf", error));
  assert(filesystem::is_symlink(linkedTarget));
  InventoryStore restored;
  assert(restored.load(linkedTarget / "inventory.db"));
  assert(restored.items().size() == 1);
  assert(restored.items().front().id == "link-item");
  assert(readTextFile(realTarget / "notes.txt") == "user file");
  // Settings keep naming the link, so retargeting it later still works.
  {
    AppSettings afterRestore;
    assert(loadAppSettings(root / "target-settings.conf", afterRestore));
    assert(afterRestore.dataDirectory == linkedTarget);
  }

  // A link that leads nowhere is refused with a message that names the link.
  assert(!restoreInventatoryBackup(root / "bundle", root / "dangling", root / "target-settings.conf", error));
  assert(error.find("link") != string::npos);
  filesystem::remove_all(root, ignored);
}
#endif

// A scan that waited when the backup was made is held in the restored copy, before any App code runs.
void testRestoreHoldsWaitingScans() {
  const auto root = testTempRoot() / "inventatory-restore-held-scans";
  error_code ignored;
  filesystem::remove_all(root, ignored);
  createTransferTestWorkspace(root / "source");
  AppSettings settings;
  settings.dataDirectory = root / "source";
  assert(saveAppSettings(root / "source-settings.conf", settings));
  DeviceSyncRequest request;
  request.protocolVersion = 1;
  request.requestId = "restore-held";
  request.deviceId = "device-a";
  request.queueDepth = 1;
  request.events = {{"scan-1", "inventory.adjust", "0001", 2, ""}};
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(root / "source" / "inventory.db", request, response, error));
  assert(createInventatoryBackup(root / "source", root / "source-settings.conf", root / "bundle", "1.0.0", error));
  assert(restoreInventatoryBackup(root / "bundle", root / "target", root / "settings.conf", error));
  const auto restored = root / "target" / "inventory.db";
  assert(loadPendingDeviceSyncEvents(restored).empty());
  const auto records = loadDeviceSyncEventRecords(restored);
  assert(records.size() == 1);
  assert(deviceSyncEventHeld(records.front()));
  // Scans the R1 sends next are held too.
  request.events = {{"scan-2", "inventory.adjust", "0001", 1, ""}};
  assert(acceptDeviceSyncEvents(restored, request, response, error));
  assert(loadPendingDeviceSyncEvents(restored).empty());
  // The source and its bundle are not changed.
  assert(loadPendingDeviceSyncEvents(root / "source" / "inventory.db").size() == 1);
  filesystem::remove_all(root, ignored);
}

#ifndef _WIN32
void testRestoreKeepsMachineSpecificSettings() {
  const auto root = testTempRoot() / ("inventatory-transfer-local-test-" + to_string(getpid()));
  error_code ignored;
  filesystem::remove_all(root, ignored);
  const auto source = root / "source";
  createTransferTestWorkspace(source);

  // The bundle comes from a computer with the background service on another port.
  AppSettings bundleSettings;
  bundleSettings.dataDirectory = source;
  bundleSettings.completedOnboardingVersion = 1;
  bundleSettings.backgroundServiceEnabled = true;
  bundleSettings.backgroundConsentAsked = true;
  bundleSettings.deviceServicePort = 7070;
  assert(saveAppSettings(root / "source-settings.conf", bundleSettings));
  string error;
  assert(createInventatoryBackup(source, root / "source-settings.conf", root / "bundle", "1.0.0", error));

  const auto target = root / "target";
  filesystem::create_directories(target);
  AppSettings localSettings;
  localSettings.dataDirectory = target;
  localSettings.completedOnboardingVersion = 1;
  localSettings.backgroundServiceEnabled = false;
  localSettings.backgroundConsentAsked = false;
  localSettings.deviceServicePort = 9191;
  assert(saveAppSettings(root / "local-settings.conf", localSettings));
  assert(restoreInventatoryBackup(root / "bundle", target, root / "local-settings.conf", error));
  AppSettings afterRestore;
  assert(loadAppSettings(root / "local-settings.conf", afterRestore));
  // Machine-specific state is not taken from the bundle; workspace state still is.
  assert(!afterRestore.backgroundServiceEnabled);
  assert(!afterRestore.backgroundConsentAsked);
  assert(afterRestore.deviceServicePort == 9191);
  assert(afterRestore.completedOnboardingVersion == 1);
  assert(afterRestore.dataDirectory == target);

  // Without settings, a computer starts from defaults, not the bundle's machine state.
  const auto freshTarget = root / "fresh-target";
  assert(restoreInventatoryBackup(root / "bundle", freshTarget, root / "fresh-settings.conf", error));
  AppSettings fresh;
  assert(loadAppSettings(root / "fresh-settings.conf", fresh));
  assert(!fresh.backgroundServiceEnabled);
  assert(!fresh.backgroundConsentAsked);
  assert(fresh.deviceServicePort == AppSettings{}.deviceServicePort);
  filesystem::remove_all(root, ignored);
}
#endif

void testPathComparisonHelpers() {
  namespace transferDetail = inventatory::inventory_transfer_detail;
  const auto compareBase = testTempRoot() / "inventatory-path-compare-test";
  assert(transferDetail::equivalentPath(compareBase / "same", compareBase / "." / "same"));
  assert(!transferDetail::equivalentPath(compareBase / "one", compareBase / "two"));
  bool pathsOverlapResult = false;
  string pathsOverlapError;
  assert(transferDetail::pathsOverlap(compareBase / "parent", compareBase / "parent" / "child", pathsOverlapResult,
                                      pathsOverlapError));
  assert(pathsOverlapResult);
  assert(
      transferDetail::pathsOverlap(compareBase / "left", compareBase / "right", pathsOverlapResult, pathsOverlapError));
  assert(!pathsOverlapResult);
#ifdef _WIN32
  // Windows folds non-ASCII letters as well: U+0141 U+00D3 U+0179 equals its lower-case form.
  const auto upperName = filesystem::path(L"\u0141\u00d3D\u0179-compare");
  const auto lowerName = filesystem::path(L"\u0142\u00f3d\u017a-compare");
  assert(transferDetail::equivalentPath(compareBase / upperName, compareBase / lowerName));
  assert(transferDetail::pathsOverlap(compareBase / upperName, compareBase / lowerName / "child", pathsOverlapResult,
                                      pathsOverlapError));
  assert(pathsOverlapResult);
#endif
}

void testBackupExportAndRestoreWorkflow() {
  const auto source = testTempRoot() / "inventatory-transfer-source";
  const auto bundle = testTempRoot() / "inventatory-transfer-bundle";
  const auto restoreTarget = testTempRoot() / "inventatory-transfer-restore-target";
  const auto invalidOptionalBundle = testTempRoot() / "inventatory-transfer-invalid-optional-bundle";
  const auto invalidBomBundle = testTempRoot() / "inventatory-transfer-invalid-bom-bundle";
  const auto settingsPath = testTempRoot() / "inventatory-transfer-settings.conf";
  const auto targetSettingsPath = testTempRoot() / "inventatory-transfer-target-settings.conf";
  const auto csv = testTempRoot() / "inventatory-transfer-export.csv";
  error_code cleanupError;
  filesystem::remove_all(source, cleanupError);
  filesystem::remove_all(bundle, cleanupError);
  filesystem::remove_all(invalidOptionalBundle, cleanupError);
  filesystem::remove_all(invalidBomBundle, cleanupError);
  filesystem::remove_all(restoreTarget, cleanupError);
  filesystem::remove(settingsPath, cleanupError);
  filesystem::remove(targetSettingsPath, cleanupError);
  filesystem::remove(csv, cleanupError);
  filesystem::create_directories(source);

  InventoryStore store;
  InventoryItem item;
  item.id = "transfer-item";
  item.partName = "Transfer resistor";
  item.manufacturer = "Inventatory Test";
  item.category = "Resistors";
  item.quantity = 12;
  item.location = "Drawer 1";
  item.lastUpdated = 1710000000;
  item.tags = {"test", "release"};
  item.parameters = {{"Resistance", "10k"}};
  item.notes = " =HYPERLINK(\"https://example.invalid\")";
  store.items().push_back(item);
  ensureInventoryIdentifiers(store.items());
  reconcileRackAssignments(store);
  assert(store.save(source / "inventory.db"));
  assert(ensureInventoryCommitHistory(source / "inventory.db", store));
  InventoryStore changedStore = store;
  changedStore.items().front().quantity = 13;
  InventoryCommitDraft changedDraft;
  changedDraft.source = "manual";
  changedDraft.message = "Backup history fixture";
  assert(changedStore.saveWithCommit(source / "inventory.db", store, changedDraft));
  {
    ofstream(source / "activity.tsv") << "1710000000 \"test\" \"test activity\"\n";
    ofstream(source / "quick_labels.conf") << "quick_label_revision=1\n";
  }

  string error;
  assert(exportInventoryCsv(store, csv, error));
  ifstream exported(csv);
  const string exportedText((istreambuf_iterator<char>(exported)), istreambuf_iterator<char>());
  assert(exportedText.find("Transfer resistor") != string::npos);
  assert(exportedText.find("Quantity") != string::npos);
  assert(exportedText.find(",TME part,Mouser part") != string::npos);
  assert(exportedText.find("\"\t =HYPERLINK(\"\"https://example.invalid\"\")\"") != string::npos);
  // An export replaces the file whole, leaves no temp file, and reports a failed write.
  {
    error_code ignoredExportError;
    exported.close();  // Windows cannot replace a file that is still open
    {
      ofstream previousExport(csv, ios::binary | ios::trunc);
      previousExport << string("previous export that is longer than the new one ").append(4096, 'x');
    }
    assert(exportInventoryCsv(store, csv, error));
    {
      ifstream replacedExport(csv);  // same text mode as the baseline read
      assert(string((istreambuf_iterator<char>(replacedExport)), istreambuf_iterator<char>()) == exportedText);
    }
    size_t siblings = 0;
    for (const auto& entry : filesystem::directory_iterator(csv.parent_path())) {
      if (entry.path().filename().string().find(csv.filename().string()) == 0) ++siblings;
    }
    assert(siblings == 1);
    const auto blocked = testTempRoot() / "inventatory-transfer-export-blocked";
    filesystem::remove_all(blocked, ignoredExportError);
    filesystem::create_directories(blocked / "keep");
    assert(!exportInventoryCsv(store, blocked, error));
    assert(!error.empty());
    assert(filesystem::is_directory(blocked / "keep"));
    filesystem::remove_all(blocked, ignoredExportError);
  }
  assert(csvTextCell("=1+1") == "\"\t=1+1\"");
  assert(csvTextCell("+SUM(A1:A2)") == "\"\t+SUM(A1:A2)\"");
  assert(csvTextCell(" -1+1") == "\"\t -1+1\"");
  assert(csvTextCell("@SUM(A1:A2)") == "\"\t@SUM(A1:A2)\"");
  assert(csvTextCell("\n=1+1") == "\"\t\n=1+1\"");
  assert(csvTextCell("\xEF\xBC\x9D"
                     "1+1") ==
         "\"\t\xEF\xBC\x9D"
         "1+1\"");
  assert(csvTextCell("ordinary text") == "\"ordinary text\"");
  assert(csvTextCell("a,\"b\"") == "\"a,\"\"b\"\"\"");
  AppSettings backupSettings;
  backupSettings.dataDirectory = source;
  backupSettings.completedOnboardingVersion = 1;
  assert(saveAppSettings(settingsPath, backupSettings));
  const bool bundleCreated = createInventatoryBackup(source, settingsPath, bundle, "1.0.0", error);
  if (!bundleCreated) cerr << "Backup creation failed: " << error << '\n';
  assert(bundleCreated);
  assert(filesystem::exists(bundle / "manifest.tsv"));
  assert(filesystem::exists(bundle / "inventory.db"));
  assert(!filesystem::exists(bundle / "inventatory_scanner.conf"));
  assert(validateInventatoryBackup(bundle, error));
  {
    SqliteConnection bundleConnection;
    assert(openDatabaseReadOnly(bundle / "inventory.db", bundleConnection));
    SqliteStatement countStatement;
    assert(sqliteApi().prepare_v2(bundleConnection.db, "SELECT COUNT(*) FROM inventatory_inventory_commits", -1,
                                  &countStatement.stmt, nullptr) == SQLITE_OK);
    assert(sqliteApi().step(countStatement.stmt) == SQLITE_ROW);
    assert(sqliteApi().column_int64(countStatement.stmt, 0) == 2);
  }
  {
    ifstream snapshotInput(bundle / "inventory.db", ios::binary);
    const string snapshotBytes((istreambuf_iterator<char>(snapshotInput)), istreambuf_iterator<char>());
    assert(validateInventatoryBackup(bundle, error));
    ifstream snapshotInputAgain(bundle / "inventory.db", ios::binary);
    const string snapshotBytesAgain((istreambuf_iterator<char>(snapshotInputAgain)), istreambuf_iterator<char>());
    assert(snapshotBytes == snapshotBytesAgain);
  }
  {
    ofstream extra(bundle / "unexpected.txt", ios::binary);
    extra << "must not be silently included";
    extra.close();
    assert(!validateInventatoryBackup(bundle, error));
    filesystem::remove(bundle / "unexpected.txt", cleanupError);
    assert(validateInventatoryBackup(bundle, error));
  }
  {
    ifstream manifestInput(bundle / "manifest.tsv", ios::binary);
    const string manifest((istreambuf_iterator<char>(manifestInput)), istreambuf_iterator<char>());
    ofstream malformed(bundle / "manifest.tsv", ios::binary | ios::trunc);
    malformed << manifest << "unknown\trow\n";
    malformed.close();
    assert(!validateInventatoryBackup(bundle, error));
    ofstream restoredManifest(bundle / "manifest.tsv", ios::binary | ios::trunc);
    restoredManifest << manifest;
    restoredManifest.close();
    assert(validateInventatoryBackup(bundle, error));
  }
  filesystem::create_directories(restoreTarget);
  InventoryStore protectedStore;
  InventoryItem protectedItem;
  protectedItem.id = "protected-restore-item";
  protectedItem.partName = "Protected current item";
  protectedStore.items().push_back(protectedItem);
  assert(protectedStore.save(restoreTarget / "inventory.db"));
  AppSettings targetSettings;
  targetSettings.dataDirectory = restoreTarget;
  assert(saveAppSettings(targetSettingsPath, targetSettings));
  {
    ofstream corrupt(bundle / "activity.tsv", ios::app);
    corrupt << "corrupt\n";
  }
  assert(!validateInventatoryBackup(bundle, error));
  assert(!restoreInventatoryBackup(bundle, restoreTarget, targetSettingsPath, error));
  InventoryStore unchangedStore;
  assert(unchangedStore.load(restoreTarget / "inventory.db"));
  assert(unchangedStore.items().front().id == "protected-restore-item");
  filesystem::remove_all(bundle, cleanupError);
  assert(createInventatoryBackup(source, settingsPath, bundle, "1.0.0", error));
  assert(validateInventatoryBackup(bundle, error));
  {
    ofstream malformedQuickLabels(source / "quick_labels.conf", ios::trunc);
    malformedQuickLabels << "quick_label_revision=1\nunknown=value\n";
    malformedQuickLabels.close();
    assert(!createInventatoryBackup(source, settingsPath, invalidOptionalBundle, "1.0.0", error));
    assert(!filesystem::exists(invalidOptionalBundle));
    ofstream validQuickLabels(source / "quick_labels.conf", ios::trunc);
    validQuickLabels << "quick_label_revision=1\n";
    validQuickLabels.close();
  }
  {
    SqliteConnection malformedBomConnection;
    assert(openDatabase(source / "inventory.db", malformedBomConnection));
    assert(execSql(malformedBomConnection,
                   "INSERT INTO inventatory_bom_projects "
                   "(id,name,source_path,boards,created_at,last_opened,last_built,bom_text,overrides,enrichment) "
                   "VALUES ('malformed-bom','Malformed BOM','',1,1710000000,1710000000,0,'R1','v1:malformed','')"));
  }
  assert(!createInventatoryBackup(source, settingsPath, invalidBomBundle, "1.0.0", error));
  assert(!filesystem::exists(invalidBomBundle));
  {
    SqliteConnection cleanupBomConnection;
    assert(openDatabase(source / "inventory.db", cleanupBomConnection));
    assert(execSql(cleanupBomConnection, "DELETE FROM inventatory_bom_projects WHERE id='malformed-bom'"));
  }
  {
    InventoryTransferTestHooks hooks;
    hooks.renamePath = [](const filesystem::path& sourcePath, const filesystem::path& targetPath,
                          string& injectedError) {
      if (sourcePath.filename().u8string().find(".restore-staging-") != string::npos) {
        injectedError = "injected activation failure";
        return false;
      }
      error_code injectedFilesystemError;
      filesystem::rename(sourcePath, targetPath, injectedFilesystemError);
      if (injectedFilesystemError) {
        injectedError = injectedFilesystemError.message();
        return false;
      }
      return true;
    };
    assert(!restoreInventatoryBackup(bundle, restoreTarget, targetSettingsPath, error, &hooks));
    InventoryStore stillProtected;
    assert(stillProtected.load(restoreTarget / "inventory.db"));
    assert(stillProtected.items().front().id == "protected-restore-item");
  }
  {
    InventoryTransferTestHooks hooks;
    hooks.saveSettings = [](const filesystem::path&, const AppSettings&, string& injectedError) {
      injectedError = "injected settings activation failure";
      return false;
    };
    assert(!restoreInventatoryBackup(bundle, restoreTarget, targetSettingsPath, error, &hooks));
    InventoryStore stillProtected;
    assert(stillProtected.load(restoreTarget / "inventory.db"));
    assert(stillProtected.items().front().id == "protected-restore-item");
  }
  {
    InventoryTransferTestHooks hooks;
    bool replacementWorkspaceActive = false;
    hooks.removeAll = [](const filesystem::path& path, string& injectedError) {
      if (path.filename().u8string().find(".restore-old-data-") != string::npos) {
        injectedError = "injected cleanup failure";
        return false;
      }
      error_code injectedFilesystemError;
      filesystem::remove_all(path, injectedFilesystemError);
      if (injectedFilesystemError) {
        injectedError = injectedFilesystemError.message();
        return false;
      }
      return true;
    };
    assert(!restoreInventatoryBackup(bundle, restoreTarget, targetSettingsPath, error, &hooks,
                                     &replacementWorkspaceActive));
    assert(replacementWorkspaceActive);
    assert(recoverInventatoryRestore(restoreTarget, targetSettingsPath, error));
  }
  {
    // cleanup_pending is the commit point; recovery must survive a crash after old data is gone.
    InventoryStore cleanupOldStore;
    InventoryItem cleanupOldItem;
    cleanupOldItem.id = "cleanup-old-item";
    cleanupOldItem.partName = "Cleanup old item";
    cleanupOldStore.items().push_back(cleanupOldItem);
    assert(cleanupOldStore.save(restoreTarget / "inventory.db"));
    InventoryTransferTestHooks hooks;
    hooks.removeAll = [](const filesystem::path& path, string& injectedError) {
      if (path.filename().u8string().find(".restore-old-") != string::npos &&
          path.filename().u8string().find(".restore-old-data-") == string::npos) {
        injectedError = "injected interruption after old-data cleanup";
        return false;
      }
      error_code removeError;
      filesystem::remove_all(path, removeError);
      if (removeError) {
        injectedError = removeError.message();
        return false;
      }
      return true;
    };
    bool replacementWorkspaceActive = false;
    assert(!restoreInventatoryBackup(bundle, restoreTarget, targetSettingsPath, error, &hooks,
                                     &replacementWorkspaceActive));
    assert(replacementWorkspaceActive);
    assert(recoverInventatoryRestore(restoreTarget, targetSettingsPath, error));
    InventoryStore recoveredStore;
    assert(recoveredStore.load(restoreTarget / "inventory.db"));
    assert(recoveredStore.items().front().id == "transfer-item");
  }
  {
    // A crash after rollback artifacts are gone, but before journal removal, must stay recoverable.
    InventoryStore cleanupOldStore;
    InventoryItem cleanupOldItem;
    cleanupOldItem.id = "journal-cleanup-old-item";
    cleanupOldItem.partName = "Journal cleanup old item";
    cleanupOldStore.items().push_back(cleanupOldItem);
    assert(cleanupOldStore.save(restoreTarget / "inventory.db"));
    const auto targetJournal = targetSettingsPath.parent_path() /
                               filesystem::u8path(targetSettingsPath.filename().u8string() + ".restore-journal");
    InventoryTransferTestHooks hooks;
    hooks.removeAll = [&targetJournal](const filesystem::path& path, string& injectedError) {
      if (path == targetJournal) {
        injectedError = "injected journal cleanup interruption";
        return false;
      }
      error_code removeError;
      filesystem::remove_all(path, removeError);
      if (removeError) {
        injectedError = removeError.message();
        return false;
      }
      return true;
    };
    bool replacementWorkspaceActive = false;
    assert(!restoreInventatoryBackup(bundle, restoreTarget, targetSettingsPath, error, &hooks,
                                     &replacementWorkspaceActive));
    assert(replacementWorkspaceActive);
    assert(filesystem::exists(targetJournal));
    assert(recoverInventatoryRestore(restoreTarget, targetSettingsPath, error));
    assert(!filesystem::exists(targetJournal));
    InventoryStore recoveredStore;
    assert(recoveredStore.load(restoreTarget / "inventory.db"));
    assert(recoveredStore.items().front().id == "transfer-item");
  }
  {
    // A failure after the settings backup is created must clean that artifact, not the active data.
    InventoryTransferTestHooks hooks;
    bool settingsBackupCreated = false;
    hooks.copyFile = [&targetSettingsPath, &settingsBackupCreated](const filesystem::path& sourcePath,
                                                                   const filesystem::path& targetPath,
                                                                   string& injectedError) {
      error_code injectedFilesystemError;
      filesystem::copy_file(sourcePath, targetPath, filesystem::copy_options::overwrite_existing,
                            injectedFilesystemError);
      if (injectedFilesystemError) {
        injectedError = injectedFilesystemError.message();
        return false;
      }
      if (sourcePath == targetSettingsPath) {
        settingsBackupCreated = true;
        injectedError = "injected settings-backup staging failure";
        return false;
      }
      return true;
    };
    assert(!restoreInventatoryBackup(bundle, restoreTarget, targetSettingsPath, error, &hooks));
    assert(settingsBackupCreated);
    const auto targetJournal = targetSettingsPath.parent_path() /
                               filesystem::u8path(targetSettingsPath.filename().u8string() + ".restore-journal");
    assert(!filesystem::exists(targetJournal));
    for (const auto& entry : filesystem::directory_iterator(targetSettingsPath.parent_path())) {
      assert(entry.path().filename().u8string().find(targetSettingsPath.filename().u8string() + ".restore-old-") != 0);
    }
    InventoryStore stillProtected;
    assert(stillProtected.load(restoreTarget / "inventory.db"));
    assert(stillProtected.items().front().id == "transfer-item");
  }
  assert(restoreInventatoryBackup(bundle, restoreTarget, targetSettingsPath, error));
  InventoryStore restoredStore;
  assert(restoredStore.load(restoreTarget / "inventory.db"));
  assert(restoredStore.items().size() == 1);
  vector<InventoryCommit> restoredCommits;
  assert(loadInventoryCommits(restoreTarget / "inventory.db", restoredCommits));
  assert(restoredCommits.size() == 2);
  AppSettings restoredSettings;
  assert(loadAppSettings(targetSettingsPath, restoredSettings));
  assert(restoredSettings.dataDirectory == restoreTarget);
  assert(!filesystem::exists(restoreTarget / "manifest.tsv"));
  assert(!filesystem::exists(restoreTarget / "settings.conf"));

  {
    // Restore replaces only managed files; other data-folder entries must survive every outcome:
    // success, refusal, a failed move, and a crash followed by recovery.
    const auto& tempRoot = testTempRoot();
    const auto keepTarget = tempRoot / "inventatory-transfer-preserve-target";
    const auto keepSettings = tempRoot / "inventatory-transfer-preserve-settings.conf";
    const auto keepJournal = tempRoot / "inventatory-transfer-preserve-settings.conf.restore-journal";
    const auto keepOutsideFile = tempRoot / "inventatory-transfer-preserve-outside.txt";
    const auto keepOutsideDir = tempRoot / "inventatory-transfer-preserve-outside-dir";
    const string targetName = keepTarget.filename().u8string();
    const string settingsName = keepSettings.filename().u8string();
    const auto writeBytes = [](const filesystem::path& path, const string& bytes) {
      filesystem::create_directories(path.parent_path());
      ofstream output(path, ios::binary | ios::trunc);
      output.write(bytes.data(), static_cast<streamsize>(bytes.size()));
    };
    const auto readBytes = [](const filesystem::path& path) {
      ifstream input(path, ios::binary);
      return string(istreambuf_iterator<char>(input), istreambuf_iterator<char>());
    };
    const map<string, string> unmanagedFiles = {{"notes.txt", "datasheet notes\n"},
                                                {"sub/x.bin", string("\0\1\2\xff binary", 11)},
                                                {"sub/deeper/y.txt", "nested file"},
                                                {"Datasheets/part.pdf", "%PDF-1.4 not really"},
                                                {"inventory.db.bak", "a hand-made backup that only looks managed"},
                                                {"inventory-export.csv", "id,name\n1,thing\n"}};
    // Full, non-following picture of a tree so "unchanged" means unchanged.
    const auto snapshotTree = [&readBytes](const filesystem::path& root) {
      map<string, string> tree;
      for (filesystem::recursive_directory_iterator iterator(root), end; iterator != end; ++iterator) {
        const auto relative = filesystem::relative(iterator->path(), root).generic_u8string();
        const auto status = iterator->symlink_status();
        if (status.type() == filesystem::file_type::symlink) {
          tree[relative] = "L:" + filesystem::read_symlink(iterator->path()).generic_u8string();
        } else if (status.type() == filesystem::file_type::directory) {
          tree[relative] = "D";
        } else {
          tree[relative] = "F:" + readBytes(iterator->path());
        }
      }
      return tree;
    };
    const auto restoreArtifacts = [&]() {
      vector<string> artifacts;
      for (const auto& entry : filesystem::directory_iterator(tempRoot)) {
        const string name = entry.path().filename().u8string();
        if (name.find(".tmp-") != string::npos || name.find(".restore-copy-") != string::npos) continue;
        if (name.rfind(targetName + ".restore-", 0) == 0 || name.rfind(settingsName + ".restore-", 0) == 0) {
          artifacts.push_back(name);
        }
      }
      return artifacts;
    };
    const auto resetWorkspace = [&]() {
      error_code resetError;
      filesystem::remove_all(keepTarget, resetError);
      filesystem::remove_all(keepOutsideDir, resetError);
      filesystem::remove(keepOutsideFile, resetError);
      filesystem::remove(keepSettings, resetError);
      for (const auto& name : restoreArtifacts())
        filesystem::remove_all(tempRoot / filesystem::u8path(name), resetError);
      filesystem::remove(keepJournal, resetError);
      filesystem::create_directories(keepTarget);
      InventoryStore original;
      InventoryItem originalItem;
      originalItem.id = "preserve-original";
      originalItem.partName = "Original item";
      original.items().push_back(originalItem);
      assert(original.save(keepTarget / "inventory.db"));
      writeBytes(keepTarget / "inventatory_scanner.conf", "old pairing identity");
      writeBytes(keepTarget / "inventatory-scanner-replay.state", "old replay state");
      for (const auto& file : unmanagedFiles) writeBytes(keepTarget / filesystem::u8path(file.first), file.second);
      filesystem::create_directories(keepTarget / "empty-folder");
#ifndef _WIN32
      writeBytes(keepOutsideFile, "outside the data folder");
      writeBytes(keepOutsideDir / "kept.txt", "outside folder content");
      filesystem::create_symlink(keepOutsideFile, keepTarget / "link-to-file");
      filesystem::create_directory_symlink(keepOutsideDir, keepTarget / "link-to-folder");
#endif
      AppSettings keepAppSettings;
      keepAppSettings.dataDirectory = keepTarget;
      assert(saveAppSettings(keepSettings, keepAppSettings));
    };
    const auto expectUnmanagedIntact = [&]() {
      for (const auto& file : unmanagedFiles) {
        const auto path = keepTarget / filesystem::u8path(file.first);
        assert(filesystem::is_regular_file(path));
        assert(readBytes(path) == file.second);
      }
      assert(filesystem::is_directory(keepTarget / "empty-folder"));
#ifndef _WIN32
      assert(filesystem::is_symlink(keepTarget / "link-to-file"));
      assert(filesystem::read_symlink(keepTarget / "link-to-file") == keepOutsideFile);
      assert(filesystem::is_symlink(keepTarget / "link-to-folder"));
      assert(readBytes(keepOutsideFile) == "outside the data folder");
      assert(readBytes(keepOutsideDir / "kept.txt") == "outside folder content");
#endif
    };
    const auto loadItemId = [&]() {
      InventoryStore loaded;
      assert(loaded.load(keepTarget / "inventory.db"));
      assert(loaded.items().size() == 1);
      return loaded.items().front().id;
    };
    // Real operations with injected crashes; each hook is counted so a crash can land at any step.
    struct CrashPlan {
      size_t operations = 0;
      size_t crashAt = 0;  // 1-based; 0 never crashes
      bool crashAfter = false;
      bool crashed = false;
    };
    const auto makeCrashHooks = [](CrashPlan& plan) {
      InventoryTransferTestHooks hooks;
      const auto step = [&plan](const function<bool()>& action) {
        const size_t index = ++plan.operations;
        const bool crashHere = plan.crashAt == index;
        if (crashHere && !plan.crashAfter) {
          plan.crashed = true;
          throw runtime_error("injected crash");
        }
        const bool ok = action();
        if (crashHere) {
          plan.crashed = true;
          throw runtime_error("injected crash");
        }
        return ok;
      };
      hooks.copyFile = [step](const filesystem::path& from, const filesystem::path& to, string& injected) {
        return step([&]() {
          error_code ec;
          filesystem::copy_file(from, to, filesystem::copy_options::overwrite_existing, ec);
          if (ec) injected = ec.message();
          return !ec;
        });
      };
      hooks.renamePath = [step](const filesystem::path& from, const filesystem::path& to, string& injected) {
        return step([&]() {
          error_code ec;
          filesystem::rename(from, to, ec);
          if (ec) injected = ec.message();
          return !ec;
        });
      };
      hooks.removeAll = [step](const filesystem::path& path, string& injected) {
        return step([&]() {
          error_code ec;
          filesystem::remove_all(path, ec);
          if (ec) injected = ec.message();
          return !ec;
        });
      };
      hooks.replaceFile = [step](const filesystem::path& from, const filesystem::path& to, string& injected) {
        return step([&]() {
          error_code ec;
          filesystem::rename(from, to, ec);
          if (ec) injected = ec.message();
          return !ec;
        });
      };
      return hooks;
    };

    // 1. Success: unmanaged entries are untouched, managed files are the
    //    backup's, and workspace-bound state of the old data is gone.
    resetWorkspace();
    assert(restoreInventatoryBackup(bundle, keepTarget, keepSettings, error));
    expectUnmanagedIntact();
    assert(loadItemId() == "transfer-item");
    assert(!filesystem::exists(keepTarget / "inventatory_scanner.conf"));
    assert(!filesystem::exists(keepTarget / "inventatory-scanner-replay.state"));
    assert(!filesystem::exists(keepTarget / "manifest.tsv"));
    assert(!filesystem::exists(keepTarget / "settings.conf"));
    assert(restoreArtifacts().empty());

    // 2. Names that collide with managed or bundle files are refused before
    //    anything is moved, and nothing is deleted.
    vector<pair<string, bool>> conflicts = {{"manifest.tsv", false}, {"settings.conf", false}, {"activity.tsv", true}};
#ifndef _WIN32
    // A case variant is a separate entry only on a case-sensitive filesystem; on Windows it would
    // be the managed file itself.
    conflicts.insert(conflicts.begin(), {"Inventory.DB", false});
#endif
    for (const auto& conflict : conflicts) {
      resetWorkspace();
      error_code conflictError;
      filesystem::remove(keepTarget / "inventatory-scanner-replay.state", conflictError);
      if (conflict.second) {
        filesystem::create_directories(keepTarget / filesystem::u8path(conflict.first));
        writeBytes(keepTarget / filesystem::u8path(conflict.first) / "inside.txt", "folder content");
      } else {
        writeBytes(keepTarget / filesystem::u8path(conflict.first), "user file");
      }
      const auto before = snapshotTree(keepTarget);
      bool replacementActive = true;
      assert(!restoreInventatoryBackup(bundle, keepTarget, keepSettings, error, nullptr, &replacementActive));
      assert(!replacementActive);
      assert(error.find(conflict.first) != string::npos);
      assert(snapshotTree(keepTarget) == before);
      assert(restoreArtifacts().empty());
      assert(!filesystem::exists(keepJournal));
      assert(loadItemId() == "preserve-original");
    }

    // 3. A failed move of any unmanaged entry rolls back completely.
    for (size_t failingMove = 0; failingMove < 4; ++failingMove) {
      resetWorkspace();
      const auto before = snapshotTree(keepTarget);
      size_t seenMoves = 0;
      InventoryTransferTestHooks hooks;
      hooks.renamePath = [&](const filesystem::path& from, const filesystem::path& to, string& injected) {
        if (from.parent_path().filename().u8string().find(".restore-old-data-") != string::npos &&
            seenMoves++ == failingMove) {
          injected = "injected move failure";
          return false;
        }
        error_code ec;
        filesystem::rename(from, to, ec);
        if (ec) injected = ec.message();
        return !ec;
      };
      bool replacementActive = true;
      assert(!restoreInventatoryBackup(bundle, keepTarget, keepSettings, error, &hooks, &replacementActive));
      assert(seenMoves > failingMove);
      assert(!replacementActive);
      assert(snapshotTree(keepTarget) == before);
      assert(restoreArtifacts().empty());
      assert(!filesystem::exists(keepJournal));
    }

    // 4. A crash before or after any single step leaves a state that startup
    //    recovery resolves without losing a byte of unmanaged data.
    resetWorkspace();
    CrashPlan countingPlan;
    {
      auto hooks = makeCrashHooks(countingPlan);
      assert(restoreInventatoryBackup(bundle, keepTarget, keepSettings, error, &hooks));
    }
    assert(countingPlan.operations > 20);
    size_t committedRecoveries = 0;
    size_t rolledBackRecoveries = 0;
    for (size_t crashAt = 1; crashAt <= countingPlan.operations; ++crashAt) {
      for (const bool crashAfter : {false, true}) {
        resetWorkspace();
        CrashPlan plan;
        plan.crashAt = crashAt;
        plan.crashAfter = crashAfter;
        auto hooks = makeCrashHooks(plan);
        assert(!restoreInventatoryBackup(bundle, keepTarget, keepSettings, error, &hooks));
        assert(plan.crashed);
        string recoveryError;
        const bool recovered = recoverInventatoryRestore(keepTarget, keepSettings, recoveryError);
        if (!recovered) {
          cerr << "recovery failed at step " << crashAt << (crashAfter ? " (after)" : " (before)") << ": "
               << recoveryError << '\n';
        }
        assert(recovered);
        expectUnmanagedIntact();
        if (crashAt == 1 && !crashAfter) {
          // Before the journal exists only the empty staging directory remains.
          for (const auto& name : restoreArtifacts()) {
            assert(name.find(".restore-staging-") != string::npos);
            assert(filesystem::is_empty(tempRoot / filesystem::u8path(name)));
          }
        } else {
          assert(restoreArtifacts().empty());
        }
        assert(!filesystem::exists(keepJournal));
        assert(!filesystem::exists(keepTarget / "manifest.tsv"));
        const auto itemId = loadItemId();
        assert(itemId == "preserve-original" || itemId == "transfer-item");
        if (itemId == "transfer-item") {
          ++committedRecoveries;
          assert(!filesystem::exists(keepTarget / "inventatory_scanner.conf"));
          assert(!filesystem::exists(keepTarget / "inventatory-scanner-replay.state"));
        } else {
          ++rolledBackRecoveries;
          assert(readBytes(keepTarget / "inventatory_scanner.conf") == "old pairing identity");
        }
      }
    }
    // Crashes before the commit point roll back, later ones complete; both outcomes must occur.
    assert(committedRecoveries > 0);
    assert(rolledBackRecoveries > 0);

    // 5. Cleanup moves leftover unmanaged entries into the workspace before deleting old data.
    //    On a name clash the protected data stays in place.
    const auto crashAtCleanupCommit = [&](const string& leftoverName) {
      resetWorkspace();
      InventoryTransferTestHooks hooks;
      hooks.replaceFile = [&](const filesystem::path& from, const filesystem::path& to, string& injected) {
        if (to == keepJournal && readBytes(from).find("cleanup_pending") != string::npos) {
          for (const auto& entry : filesystem::directory_iterator(tempRoot)) {
            if (entry.path().filename().u8string().rfind(targetName + ".restore-old-data-", 0) == 0) {
              writeBytes(entry.path() / filesystem::u8path(leftoverName), "left in protected data");
            }
          }
          throw runtime_error("injected crash");
        }
        error_code ec;
        filesystem::rename(from, to, ec);
        if (ec) injected = ec.message();
        return !ec;
      };
      assert(!restoreInventatoryBackup(bundle, keepTarget, keepSettings, error, &hooks));
      assert(filesystem::exists(keepJournal));
    };
    crashAtCleanupCommit("late.txt");
    assert(recoverInventatoryRestore(keepTarget, keepSettings, error));
    expectUnmanagedIntact();
    assert(readBytes(keepTarget / "late.txt") == "left in protected data");
    assert(loadItemId() == "transfer-item");
    assert(restoreArtifacts().empty());
    crashAtCleanupCommit("notes.txt");
    assert(recoverInventatoryRestore(keepTarget, keepSettings, error));  // Good data: no reason to stay closed.
    assert(error.find("notes.txt") != string::npos);
    assert(filesystem::exists(keepJournal));
    expectUnmanagedIntact();
    bool leftoverKept = false;
    for (const auto& entry : filesystem::directory_iterator(tempRoot)) {
      if (entry.path().filename().u8string().rfind(targetName + ".restore-old-data-", 0) == 0) {
        assert(readBytes(entry.path() / "notes.txt") == "left in protected data");
        leftoverKept = true;
      }
    }
    assert(leftoverKept);

    error_code keepCleanupError;
    filesystem::remove_all(keepTarget, keepCleanupError);
    filesystem::remove_all(keepOutsideDir, keepCleanupError);
    filesystem::remove(keepOutsideFile, keepCleanupError);
    filesystem::remove(keepSettings, keepCleanupError);
    filesystem::remove(keepJournal, keepCleanupError);
    for (const auto& name : restoreArtifacts())
      filesystem::remove_all(tempRoot / filesystem::u8path(name), keepCleanupError);
  }

  // If the protected old directory vanishes before rollback, the active destination stays intact.
  const auto missingOldTarget = testTempRoot() / "inventatory-transfer-missing-old-target";
  const auto missingOldSettings = testTempRoot() / "inventatory-transfer-missing-old-settings.conf";
  filesystem::remove_all(missingOldTarget, cleanupError);
  filesystem::remove(missingOldSettings, cleanupError);
  filesystem::create_directories(missingOldTarget);
  InventoryStore missingOldProtected;
  InventoryItem missingOldItem;
  missingOldItem.id = "protected-missing-old";
  missingOldItem.partName = "Protected missing-old item";
  missingOldProtected.items().push_back(missingOldItem);
  assert(missingOldProtected.save(missingOldTarget / "inventory.db"));
  AppSettings missingOldAppSettings;
  missingOldAppSettings.dataDirectory = missingOldTarget;
  assert(saveAppSettings(missingOldSettings, missingOldAppSettings));
  InventoryTransferTestHooks missingOldHooks;
  missingOldHooks.saveSettings = [missingOldTarget](const filesystem::path&, const AppSettings&,
                                                    string& injectedError) {
    error_code removeError;
    for (const auto& entry : filesystem::directory_iterator(missingOldTarget.parent_path(), removeError)) {
      if (removeError) break;
      if (entry.path().filename().u8string().find(missingOldTarget.filename().u8string() + ".restore-old-data-") == 0) {
        filesystem::remove_all(entry.path(), removeError);
        break;
      }
    }
    injectedError = "injected settings activation failure after old-data loss";
    return false;
  };
  assert(!restoreInventatoryBackup(bundle, missingOldTarget, missingOldSettings, error, &missingOldHooks));
  InventoryStore stillActiveAfterLostRollback;
  assert(stillActiveAfterLostRollback.load(missingOldTarget / "inventory.db"));
  assert(stillActiveAfterLostRollback.items().front().id == "transfer-item");
  assert(!recoverInventatoryRestore(missingOldTarget, missingOldSettings, error));
  filesystem::remove_all(missingOldTarget, cleanupError);
  filesystem::remove(missingOldSettings, cleanupError);
  filesystem::remove(missingOldSettings.parent_path() /
                         filesystem::u8path(missingOldSettings.filename().u8string() + ".restore-journal"),
                     cleanupError);

  const auto preparedTarget = testTempRoot() / "inventatory-transfer-prepared-target";
  const auto preparedSettings = testTempRoot() / "inventatory-transfer-prepared-settings.conf";
  filesystem::remove_all(preparedTarget, cleanupError);
  filesystem::remove(preparedSettings, cleanupError);
  filesystem::create_directories(preparedTarget);
  InventoryStore preparedStore;
  InventoryItem preparedItem;
  preparedItem.id = "prepared-protected";
  preparedItem.partName = "Prepared protected item";
  preparedStore.items().push_back(preparedItem);
  assert(preparedStore.save(preparedTarget / "inventory.db"));
  AppSettings preparedAppSettings;
  preparedAppSettings.dataDirectory = preparedTarget;
  assert(saveAppSettings(preparedSettings, preparedAppSettings));
  InventoryTransferTestHooks preparedHooks;
  preparedHooks.copyFile = [](const filesystem::path&, const filesystem::path&, string& injectedError) {
    injectedError = "injected staging copy failure";
    return false;
  };
  preparedHooks.removeAll = [](const filesystem::path& path, string& injectedError) {
    if (path.filename().u8string().find(".restore-staging-") != string::npos) {
      injectedError = "injected staging cleanup failure";
      return false;
    }
    error_code removeError;
    filesystem::remove_all(path, removeError);
    if (removeError) {
      injectedError = removeError.message();
      return false;
    }
    return true;
  };
  assert(!restoreInventatoryBackup(bundle, preparedTarget, preparedSettings, error, &preparedHooks));
  InventoryStore preparedStillProtected;
  assert(preparedStillProtected.load(preparedTarget / "inventory.db"));
  assert(preparedStillProtected.items().front().id == "prepared-protected");
  assert(recoverInventatoryRestore(preparedTarget, preparedSettings, error));
  filesystem::remove_all(preparedTarget, cleanupError);
  filesystem::remove(preparedSettings, cleanupError);

  // Online backup captures the last committed WAL state, not an open writer's transaction.
  const auto liveBundle = testTempRoot() / "inventatory-transfer-live-bundle";
  filesystem::remove_all(liveBundle, cleanupError);
  SqliteConnection liveConnection;
  assert(openDatabase(source / "inventory.db", liveConnection));
  assert(execSql(liveConnection, "PRAGMA journal_mode=WAL"));
  assert(execSql(liveConnection, "BEGIN IMMEDIATE"));
  assert(execSql(liveConnection, "UPDATE inventatory_items SET quantity=999 WHERE id='transfer-item'"));
  assert(createInventatoryBackup(source, settingsPath, liveBundle, "1.0.0", error));
  InventoryStore liveSnapshot;
  assert(liveSnapshot.load(liveBundle / "inventory.db"));
  assert(liveSnapshot.items().front().quantity == 13);
  assert(execSql(liveConnection, "ROLLBACK"));
  filesystem::remove_all(liveBundle, cleanupError);

  filesystem::remove_all(source, cleanupError);
  filesystem::remove_all(bundle, cleanupError);
  filesystem::remove_all(restoreTarget, cleanupError);
  filesystem::remove(settingsPath, cleanupError);
  filesystem::remove(targetSettingsPath, cleanupError);
  filesystem::remove(csv, cleanupError);
}

void testBackupEmptyWorkspaceAndInvalidSources() {
  const auto& root = testTempRoot();
  const auto emptySource = root / "inventatory-transfer-empty-source";
  const auto emptyBundle = root / "inventatory-transfer-empty-bundle";
  const auto noSchemaSource = root / "inventatory-transfer-no-schema-source";
  const auto noSchemaBundle = root / "inventatory-transfer-no-schema-bundle";
  const auto invalidBundle = root / "inventatory-transfer-invalid-bundle";
  const auto foreignBundle = root / "inventatory-transfer-foreign-bundle";
  const auto malformedBundle = root / "inventatory-transfer-malformed-bundle";
  const auto missingBundle = root / "inventatory-transfer-missing-bundle";
  const auto unicodeSource = root / filesystem::u8path("inventatory-transfer-źródło");
  const auto unicodeBundle = root / filesystem::u8path("inventatory-transfer-kopia-保存");
  const auto emptySettingsPath = root / "inventatory-transfer-empty-settings.conf";
  const auto noSchemaSettingsPath = root / "inventatory-transfer-no-schema-settings.conf";
  const auto unicodeSettingsPath = root / filesystem::u8path("inventatory-transfer-ustawienia-保存.conf");
  error_code cleanupError;
  const vector<filesystem::path> cleanupPaths = {emptySource,        emptyBundle,       noSchemaSource,
                                                 noSchemaBundle,     invalidBundle,     foreignBundle,
                                                 malformedBundle,    missingBundle,     unicodeSource,
                                                 unicodeBundle,      emptySettingsPath, noSchemaSettingsPath,
                                                 unicodeSettingsPath};
  for (const auto& path : cleanupPaths) filesystem::remove_all(path, cleanupError);
  filesystem::create_directories(emptySource);
  InventoryStore emptyStore;
  assert(emptyStore.save(emptySource / "inventory.db"));
  AppSettings emptySettings;
  emptySettings.dataDirectory = emptySource;
  emptySettings.completedOnboardingVersion = 1;
  assert(saveAppSettings(emptySettingsPath, emptySettings));
  string error;
  const auto nestedDestination = emptySource / "unsafe-backup";
  assert(!createInventatoryBackup(emptySource, emptySettingsPath, nestedDestination, "1.0.0", error));
  assert(createInventatoryBackup(emptySource, emptySettingsPath, emptyBundle, "1.0.0", error));
  assert(validateInventatoryBackup(emptyBundle, error));
  assert(!restoreInventatoryBackup(emptyBundle, emptyBundle, emptySettingsPath, error));

  // A SQLite file without the Inventatory schema is refused, and the source is not modified.
  filesystem::create_directories(noSchemaSource);
  {
    SqliteConnection noSchemaConnection;
    assert(openDatabase(noSchemaSource / "inventory.db", noSchemaConnection));
    assert(execSql(noSchemaConnection, "CREATE TABLE foreign_table(value TEXT)"));
  }
  AppSettings noSchemaSettings;
  noSchemaSettings.dataDirectory = noSchemaSource;
  noSchemaSettings.completedOnboardingVersion = 1;
  assert(saveAppSettings(noSchemaSettingsPath, noSchemaSettings));
  ifstream noSchemaBefore(noSchemaSource / "inventory.db", ios::binary);
  const string noSchemaBytesBefore((istreambuf_iterator<char>(noSchemaBefore)), istreambuf_iterator<char>());
  assert(!createInventatoryBackup(noSchemaSource, noSchemaSettingsPath, noSchemaBundle, "1.0.0", error));
  ifstream noSchemaAfter(noSchemaSource / "inventory.db", ios::binary);
  const string noSchemaBytesAfter((istreambuf_iterator<char>(noSchemaAfter)), istreambuf_iterator<char>());
  assert(noSchemaBytesBefore == noSchemaBytesAfter);
  assert(!filesystem::exists(noSchemaBundle));

  const auto rewriteInventoryManifest = [](const filesystem::path& bundle, uintmax_t size, const string& hash) {
    ifstream input(bundle / "manifest.tsv", ios::binary);
    const string original((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
    const string prefix = "file\tinventory.db\t";
    const auto start = original.find(prefix);
    if (start == string::npos) return false;
    const auto end = original.find('\n', start);
    const string replacement = prefix + to_string(size) + '\t' + hash;
    string rewritten = original.substr(0, start) + replacement;
    if (end != string::npos) rewritten += original.substr(end);
    ofstream output(bundle / "manifest.tsv", ios::binary | ios::trunc);
    output << rewritten;
    output.close();
    return static_cast<bool>(output);
  };
  const string emptyHash = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
  const string foreignHash = "656771905e1ef731f65cd0a0d9fb061238380a1a012e6abdf846ecc7d2ea36fd";
  filesystem::copy(emptyBundle, invalidBundle, filesystem::copy_options::recursive, cleanupError);
  assert(!cleanupError);
  ofstream zeroDatabase(invalidBundle / "inventory.db", ios::binary | ios::trunc);
  zeroDatabase.close();
  assert(rewriteInventoryManifest(invalidBundle, 0, emptyHash));
  ifstream zeroBefore(invalidBundle / "inventory.db", ios::binary);
  const string zeroBytesBefore((istreambuf_iterator<char>(zeroBefore)), istreambuf_iterator<char>());
  assert(!validateInventatoryBackup(invalidBundle, error));
  ifstream zeroAfter(invalidBundle / "inventory.db", ios::binary);
  const string zeroBytesAfter((istreambuf_iterator<char>(zeroAfter)), istreambuf_iterator<char>());
  assert(zeroBytesBefore == zeroBytesAfter);

  filesystem::copy(emptyBundle, foreignBundle, filesystem::copy_options::recursive, cleanupError);
  assert(!cleanupError);
  ofstream foreignDatabase(foreignBundle / "inventory.db", ios::binary | ios::trunc);
  foreignDatabase << "foreign";
  foreignDatabase.close();
  assert(rewriteInventoryManifest(foreignBundle, 7, foreignHash));
  ifstream foreignBefore(foreignBundle / "inventory.db", ios::binary);
  const string foreignBytesBefore((istreambuf_iterator<char>(foreignBefore)), istreambuf_iterator<char>());
  assert(!validateInventatoryBackup(foreignBundle, error));
  ifstream foreignAfter(foreignBundle / "inventory.db", ios::binary);
  const string foreignBytesAfter((istreambuf_iterator<char>(foreignAfter)), istreambuf_iterator<char>());
  assert(foreignBytesBefore == foreignBytesAfter);

  filesystem::copy(emptyBundle, malformedBundle, filesystem::copy_options::recursive, cleanupError);
  assert(!cleanupError);
  ifstream manifestInput(malformedBundle / "manifest.tsv", ios::binary);
  const string validManifest((istreambuf_iterator<char>(manifestInput)), istreambuf_iterator<char>());
  const vector<string> badRows = {"inventatory_backup_format\t1\n", "application_version\t1.0.0\n",
                                  "file\tactivity.tsv\tnot-a-size\t" + string(64, '0') + "\n",
                                  "file\tinventory.db\t0\tbad\n", "file\tinventory.db\t0\t" + emptyHash + "\n"};
  for (const auto& badRow : badRows) {
    ofstream output(malformedBundle / "manifest.tsv", ios::binary | ios::trunc);
    output << validManifest << badRow;
    output.close();
    assert(!validateInventatoryBackup(malformedBundle, error));
  }
  ofstream restoreManifest(malformedBundle / "manifest.tsv", ios::binary | ios::trunc);
  restoreManifest << validManifest;
  restoreManifest.close();
  string uppercaseManifest = validManifest;
  size_t lineStart = 0;
  while (lineStart < uppercaseManifest.size()) {
    const auto lineEnd = uppercaseManifest.find('\n', lineStart);
    const auto end = lineEnd == string::npos ? uppercaseManifest.size() : lineEnd;
    if (uppercaseManifest.compare(lineStart, 5, "file\t") == 0) {
      const auto hashStart = uppercaseManifest.rfind('\t', end == 0 ? 0 : end - 1);
      if (hashStart != string::npos && hashStart >= lineStart) {
        transform(uppercaseManifest.begin() + static_cast<ptrdiff_t>(hashStart + 1),
                  uppercaseManifest.begin() + static_cast<ptrdiff_t>(end),
                  uppercaseManifest.begin() + static_cast<ptrdiff_t>(hashStart + 1),
                  [](unsigned char ch) { return static_cast<char>(toupper(ch)); });
      }
    }
    if (lineEnd == string::npos) break;
    lineStart = lineEnd + 1;
  }
  ofstream uppercaseOutput(malformedBundle / "manifest.tsv", ios::binary | ios::trunc);
  uppercaseOutput << uppercaseManifest;
  uppercaseOutput.close();
  assert(validateInventatoryBackup(malformedBundle, error));
  ofstream restoreManifestAgain(malformedBundle / "manifest.tsv", ios::binary | ios::trunc);
  restoreManifestAgain << validManifest;
  restoreManifestAgain.close();
  filesystem::copy(emptyBundle, missingBundle, filesystem::copy_options::recursive, cleanupError);
  assert(!cleanupError);
  filesystem::remove(missingBundle / "settings.conf", cleanupError);
  assert(!validateInventatoryBackup(missingBundle, error));

  ofstream secret(emptySource / "inventatory_scanner.conf", ios::binary);
  secret << "token=must-not-leak";
  secret.close();
  const auto secretBundle = root / "inventatory-transfer-secret-bundle";
  filesystem::remove_all(secretBundle, cleanupError);
  assert(createInventatoryBackup(emptySource, emptySettingsPath, secretBundle, "1.0.0", error));
  assert(!filesystem::exists(secretBundle / "inventatory_scanner.conf"));
  InventoryTransferTestHooks copyFailureHooks;
  copyFailureHooks.copyFile = [](const filesystem::path&, const filesystem::path&, string& injectedError) {
    injectedError = "injected copy failure";
    return false;
  };
  const auto failedBundle = root / "inventatory-transfer-failed-bundle";
  filesystem::remove_all(failedBundle, cleanupError);
  ofstream optionalFile(emptySource / "activity.tsv", ios::binary);
  optionalFile << "activity";
  optionalFile.close();
  assert(!createInventatoryBackup(emptySource, emptySettingsPath, failedBundle, "1.0.0", error, &copyFailureHooks));
  assert(!filesystem::exists(failedBundle));

  filesystem::create_directories(unicodeSource);
  InventoryStore unicodeStore;
  assert(unicodeStore.save(unicodeSource / "inventory.db"));
  AppSettings unicodeSettings;
  unicodeSettings.dataDirectory = unicodeSource;
  unicodeSettings.completedOnboardingVersion = 1;
  assert(saveAppSettings(unicodeSettingsPath, unicodeSettings));
  assert(createInventatoryBackup(unicodeSource, unicodeSettingsPath, unicodeBundle, "1.0.0", error));
  assert(validateInventatoryBackup(unicodeBundle, error));

  for (const auto& path : cleanupPaths) filesystem::remove_all(path, cleanupError);
  filesystem::remove_all(secretBundle, cleanupError);
  filesystem::remove_all(failedBundle, cleanupError);
}

void testBackupAndRestoreCheckFreeSpace() {
  const auto root = testTempRoot() / ("inventatory-transfer-space-" + to_string(getpid()));
  error_code cleanupError;
  filesystem::remove_all(root, cleanupError);
  const auto data = root / "data";
  const auto settingsPath = root / "settings.conf";
  const auto bundle = root / "backups" / "bundle";
  filesystem::create_directories(data);
  filesystem::create_directories(bundle.parent_path());
  const auto entries = [](const filesystem::path& folder) {
    return distance(filesystem::directory_iterator(folder), filesystem::directory_iterator{});
  };
  InventoryStore store;
  store.items().push_back(mergeTestItem("space-item", "Space item", 5));
  assert(store.save(data / "inventory.db"));
  AppSettings settings;
  settings.dataDirectory = data;
  assert(saveAppSettings(settingsPath, settings));

  // One byte short is refused before anything is written. Exactly enough goes through.
  uintmax_t available = 0;
  InventoryTransferTestHooks hooks;
  hooks.availableBytes = [&](const filesystem::path&) { return available; };
  TransferSpace space;
  string error;
  assert(inventatoryBackupSpace(data, bundle, space, error, &hooks));
  assert(space.payload == filesystem::file_size(data / "inventory.db"));
  assert(space.required > space.payload);
  assert(filesystem::equivalent(space.folder, bundle.parent_path()));
  available = space.required - 1U;
  assert(!createInventatoryBackup(data, settingsPath, bundle, "1.0.0", error, &hooks));
  assert(error.find("there isn't enough space") == 0);
  assert(entries(bundle.parent_path()) == 0);
  available = space.required;
  assert(createInventatoryBackup(data, settingsPath, bundle, "1.0.0", error, &hooks));

  // A restore also makes a safety backup of the current workspace, on the same disk here.
  store.items().front().quantity = 9;
  assert(store.save(data / "inventory.db"));
  TransferSpace restore;
  assert(inventatoryRestoreSpace(bundle, data, restore, error, &hooks));
  assert(inventatoryBackupSpace(data, root, space, error, &hooks));
  assert(restore.payload > space.payload);
  assert(restore.required > space.required);
  available = restore.required - 1U;
  assert(inventatoryRestoreSpace(bundle, data, restore, error, &hooks));
  assert(!restore.enough());

  // With no room for the staged files, the current workspace is untouched and nothing is left behind.
  const auto before = entries(root);
  available = 1U;
  assert(!restoreInventatoryBackup(bundle, data, settingsPath, error, &hooks));
  assert(error.find("there isn't enough space") == 0);
  assert(entries(root) == before);
  InventoryStore current;
  assert(current.load(data / "inventory.db"));
  assert(current.items().front().quantity == 9);
  available = restore.required;
  assert(restoreInventatoryBackup(bundle, data, settingsPath, error, &hooks));
  assert(current.load(data / "inventory.db"));
  assert(current.items().front().quantity == 5);
  filesystem::remove_all(root, cleanupError);
}

void testBackupBundleEnumerationFailure() {
  namespace transferDetail = inventatory::inventory_transfer_detail;
  const auto root = testTempRoot() / ("inventatory-transfer-enumerate-test-" + to_string(getpid()));
  error_code cleanupError;
  filesystem::remove_all(root, cleanupError);
  filesystem::create_directories(root);
  const vector<transferDetail::BackupEntry> noEntries;
  string error;
  // A bundle folder that does not exist cannot be scanned, so validation must not pass.
  assert(!transferDetail::validateEntries(root / "missing-bundle", noEntries, error));
  assert(error.rfind("it can't be read", 0) == 0);
  // A regular file is not a folder and fails the same way.
  const auto notFolder = root / "not-a-folder";
  {
    ofstream output(notFolder, ios::binary);
    output << "data";
  }
  error.clear();
  assert(!transferDetail::validateEntries(notFolder, noEntries, error));
  assert(error.rfind("it can't be read", 0) == 0);
  filesystem::remove_all(root, cleanupError);
}

// Builds a small workspace and writes a backup bundle from it.
bool createSmallBackupBundle(const filesystem::path& root, const filesystem::path& bundle, string& error) {
  error_code cleanupError;
  filesystem::remove_all(root, cleanupError);
  filesystem::create_directories(root / "source");
  InventoryStore store;
  InventoryItem item;
  item.id = "bundle-item";
  item.partName = "Bundle resistor";
  item.quantity = 4;
  store.items().push_back(item);
  ensureInventoryIdentifiers(store.items());
  reconcileRackAssignments(store);
  if (!store.save(root / "source" / "inventory.db")) return false;
  if (!ensureInventoryCommitHistory(root / "source" / "inventory.db", store)) return false;
  {
    ofstream activity(root / "source" / "activity.tsv", ios::binary);
    activity << "1710000000 \"test\" \"bundle marker\"\n";
  }
  AppSettings settings;
  settings.dataDirectory = root / "source";
  settings.completedOnboardingVersion = 1;
  if (!saveAppSettings(root / "settings.conf", settings)) return false;
  return createInventatoryBackup(root / "source", root / "settings.conf", bundle, "1.0.0", error);
}

// The manifest's SHA-256 digest must catch a same-size change, so this edits one letter only.
void testBackupBundleDetectsSameSizeCorruption() {
  const auto root = testTempRoot() / "inventatory-bundle-digest";
  const auto bundle = root / "bundle";
  string error;
  assert(createSmallBackupBundle(root, bundle, error));
  assert(validateInventatoryBackup(bundle, error));

  const auto activityPath = bundle / "activity.tsv";
  string original;
  {
    ifstream input(activityPath, ios::binary);
    original.assign(istreambuf_iterator<char>(input), istreambuf_iterator<char>());
  }
  const auto marker = original.find("bundle marker");
  assert(marker != string::npos);
  string altered = original;
  altered[marker] = 'B';  // "bundle marker" becomes "Bundle marker": same length, different bytes
  assert(altered.size() == original.size());
  assert(altered != original);
  {
    ofstream output(activityPath, ios::binary | ios::trunc);
    output << altered;
  }
  error.clear();
  assert(!validateInventatoryBackup(bundle, error));
  assert(!error.empty());
  {
    ofstream output(activityPath, ios::binary | ios::trunc);
    output << original;
  }
  assert(validateInventatoryBackup(bundle, error));
  error_code cleanupError;
  filesystem::remove_all(root, cleanupError);
}

// A bundle holds only documented files: no scanner pairing data, token or secret.
void testBackupBundleHoldsOnlyDocumentedFiles() {
  const auto root = testTempRoot() / "inventatory-bundle-contents";
  const auto bundle = root / "bundle";
  string error;
  assert(createSmallBackupBundle(root, bundle, error));

  const set<string> documented = {"manifest.tsv", "inventory.db",      "activity.tsv",
                                  "printer.conf", "quick_labels.conf", "settings.conf"};
  size_t entries = 0;
  for (const auto& entry : filesystem::directory_iterator(bundle)) {
    ++entries;
    assert(documented.count(entry.path().filename().string()) == 1);
  }
  assert(entries >= 3);  // the manifest, the database and the settings are always written
  assert(!filesystem::exists(bundle / "inventatory_scanner.conf"));

  string settingsText;
  {
    ifstream input(bundle / "settings.conf", ios::binary);
    settingsText.assign(istreambuf_iterator<char>(input), istreambuf_iterator<char>());
  }
  transform(settingsText.begin(), settingsText.end(), settingsText.begin(),
            [](unsigned char character) { return static_cast<char>(tolower(character)); });
  assert(settingsText.find("token") == string::npos);
  assert(settingsText.find("secret") == string::npos);
  assert(settingsText.find("password") == string::npos);
  error_code cleanupError;
  filesystem::remove_all(root, cleanupError);
}

// An unparsable restore journal stops recovery before any file changes, and stays on disk.
void testCorruptRestoreJournalLeavesWorkspaceAlone() {
  const auto root = testTempRoot() / "inventatory-corrupt-journal";
  const auto workspace = root / "workspace";
  const auto settingsPath = root / "settings.conf";
  error_code cleanupError;
  filesystem::remove_all(root, cleanupError);
  filesystem::create_directories(workspace);
  InventoryStore store;
  InventoryItem item;
  item.id = "journal-item";
  item.partName = "Journal resistor";
  store.items().push_back(item);
  ensureInventoryIdentifiers(store.items());
  reconcileRackAssignments(store);
  assert(store.save(workspace / "inventory.db"));
  const auto journalPath = inventatory::inventory_transfer_detail::restoreJournalPath(settingsPath);
  {
    ofstream journal(journalPath, ios::binary);
    journal << "this is not a restore journal\n";
  }

  string error;
  assert(!recoverInventatoryRestore(workspace, settingsPath, error));
  assert(!error.empty());
  assert(filesystem::exists(journalPath));
  InventoryStore reloaded;
  assert(reloaded.load(workspace / "inventory.db"));
  assert(reloaded.items().size() == 1);
  assert(reloaded.items().front().id == "journal-item");
  filesystem::remove_all(root, cleanupError);
}

// A workspace with 7 pieces, a backup of another one with 3, and settings that name the workspace.
struct RestoreCase {
  explicit RestoreCase(const string& name) : root(testTempRoot() / name) {
    createTransferTestWorkspace(root / "other");
    InventoryStore store;
    assert(store.load(other()));
    store.items().front().quantity = 3;
    assert(store.save(other()));
    assert(ensureInventoryCommitHistory(other(), store));
    saveSettings(root / "other.conf", root / "other");
    string error;
    assert(createInventatoryBackup(root / "other", root / "other.conf", bundle, "1.0.0", error));
    createTransferTestWorkspace(workspace);
    saveSettings(settings, workspace);
  }
  static void saveSettings(const filesystem::path& path, const filesystem::path& dataDirectory) {
    AppSettings values;
    values.completedOnboardingVersion = 1;
    values.dataDirectory = dataDirectory;
    assert(saveAppSettings(path, values));
  }
  filesystem::path other() const { return root / "other" / "inventory.db"; }
  int pieces() const {
    InventoryStore store;
    assert(store.load(workspace / "inventory.db"));
    return store.items().front().quantity;
  }

  filesystem::path root;
  filesystem::path bundle = root / "bundle";
  filesystem::path workspace = root / "workspace";
  filesystem::path settings = root / "home" / "settings.conf";
};

// The note of the interrupted restore says where the old data is. A second restore would replace it.
void testARestoreDoesNotStartWhileAnotherOneIsUnfinished() {
  RestoreCase restore("restore-pending");
  const auto journal = inventory_transfer_detail::restoreJournalPath(restore.settings);
  ofstream(journal, ios::binary) << "the note of the first restore";
  string error;
  assert(!restoreInventatoryBackup(restore.bundle, restore.workspace, restore.settings, error));
  assert(restore.pieces() == 7);
  assert(readTextFile(journal) == "the note of the first restore");
}

// The settings that were written name another folder: the app would open that one at the next start.
void testARestoreThatEndsWithWrongSettingsIsTakenBack() {
  RestoreCase restore("restore-wrong-settings");
  InventoryTransferTestHooks hooks;
  hooks.saveSettings = [&](const filesystem::path& path, const AppSettings&, string&) {
    RestoreCase::saveSettings(path, restore.root / "elsewhere");
    return true;
  };
  string error;
  assert(!restoreInventatoryBackup(restore.bundle, restore.workspace, restore.settings, error, &hooks));
  assert(restore.pieces() == 7);
  AppSettings after;
  assert(loadAppSettings(restore.settings, after));
  assert(after.dataDirectory == restore.workspace);
}

// The folder next to the workspace whose name has this in it. Empty if there is none.
filesystem::path folderBeside(const RestoreCase& restore, const string& marker) {
  for (const auto& entry : filesystem::directory_iterator(restore.root)) {
    if (entry.path().filename().u8string().find(marker) != string::npos) return entry.path();
  }
  return {};
}

enum class OldData { Whole, HalfDeleted, Deleted };

// The restore is finished, and the computer stops while the old data is being deleted.
void stopWhileDeletingTheOldData(const RestoreCase& restore, OldData left) {
  InventoryTransferTestHooks hooks;
  hooks.removeAll = [&](const filesystem::path& path, string& error) {
    error_code ignored;
    if (path.filename().u8string().find(".restore-old-data") == string::npos) {
      filesystem::remove_all(path, ignored);
      return true;
    }
    if (left == OldData::HalfDeleted) filesystem::remove(path / "inventory.db", ignored);
    if (left == OldData::Deleted) filesystem::remove_all(path, ignored);
    error = "stopped here";
    return false;
  };
  string error;
  assert(!restoreInventatoryBackup(restore.bundle, restore.workspace, restore.settings, error, &hooks));
  assert(restore.pieces() == 3);
}

// The restored database is damaged when the app starts again. The old data is the only good copy left. The
// damaged one stays too: the user may have worked in it since.
void testRecoveryReturnsTheOldDataWhenTheRestoredDataIsDamaged() {
  RestoreCase restore("restore-damaged");
  stopWhileDeletingTheOldData(restore, OldData::Whole);
  ofstream(restore.workspace / "inventory.db", ios::binary | ios::trunc) << "damaged";
  ofstream(restore.workspace / "notes.txt") << "written after the restore";

  string error;
  assert(!recoverInventatoryRestore(restore.workspace, restore.settings, error));
  assert(restore.pieces() == 7);
  assert(readTextFile(restore.workspace / "notes.txt") == "written after the restore");
  const auto damaged = folderBeside(restore, ".restore-damaged");
  assert(readTextFile(damaged / "inventory.db") == "damaged");
  // The user has to hear that this is the inventory of another day, and where the other one is.
  assert(error.find(damaged.u8string()) != string::npos);
  assert(recoverInventatoryRestore(restore.workspace, restore.settings, error));
  assert(restore.pieces() == 7);
}

// The old data is half deleted, so there is nothing to go back to. Both folders stay as they are, the app
// finds the damage itself, and another folder can take a backup.
void testRecoveryDeletesNothingWhenNoCopyIsWhole() {
  RestoreCase restore("restore-no-whole-copy");
  stopWhileDeletingTheOldData(restore, OldData::HalfDeleted);
  ofstream(restore.workspace / "inventory.db", ios::binary | ios::trunc) << "damaged";
  string error;
  for (int start = 0; start < 2; ++start) {
    assert(recoverInventatoryRestore(restore.workspace, restore.settings, error));
    assert(readTextFile(restore.workspace / "inventory.db") == "damaged");
    assert(!folderBeside(restore, ".restore-old-data").empty());
  }
  assert(restoreInventatoryBackup(restore.bundle, restore.root / "fresh", restore.settings, error));
}

// The restored database is gone altogether. Opened like this, the app would start with an empty inventory.
void testRecoveryDoesNotOpenAFolderWithoutItsDatabase() {
  RestoreCase restore("restore-database-gone");
  stopWhileDeletingTheOldData(restore, OldData::HalfDeleted);
  // Empty, as some disks leave a file after a power cut. SQLite takes that for a new database.
  ofstream(restore.workspace / "inventory.db", ios::binary | ios::trunc).flush();
  string error;
  assert(!recoverInventatoryRestore(restore.workspace, restore.settings, error));
  filesystem::remove(restore.workspace / "inventory.db");
  assert(!recoverInventatoryRestore(restore.workspace, restore.settings, error));
}

// The restore was cut off, and its folders were on a drive that is not plugged in now. To the app that looks as
// if somebody had deleted them, so only the user can end that restore.
void testAnUnfinishedRestoreIsNeverForgotten() {
  RestoreCase restore("restore-unplugged");
  InventoryTransferTestHooks hooks;
  hooks.renamePath = [&](const filesystem::path& from, const filesystem::path& to, string&) {
    if (to == restore.workspace) throw runtime_error("the app stops");
    filesystem::rename(from, to);
    return true;
  };
  string error;
  assert(!restoreInventatoryBackup(restore.bundle, restore.workspace, restore.settings, error, &hooks));
  const auto elsewhere = restore.root / "elsewhere";
  assert(!restoreInventatoryBackup(restore.bundle, elsewhere, restore.settings, error));
  assert(error.find(restore.workspace.u8string()) != string::npos);  // It says which folder to open.

  const auto journal = inventory_transfer_detail::restoreJournalPath(restore.settings);
  const auto staging = folderBeside(restore, ".restore-staging");
  const auto oldData = folderBeside(restore, ".restore-old-data");
  const auto drive = restore.root / "unplugged";
  filesystem::create_directories(drive);
  filesystem::rename(staging, drive / "staging");
  filesystem::rename(oldData, drive / "old");
  assert(!restoreInventatoryBackup(restore.bundle, elsewhere, restore.settings, error));
  assert(error.find("Plug in its drive") != string::npos);
  assert(error.find("settings.conf") == string::npos);  // Cut off at the edge, that would be the wrong file.
  assert(filesystem::exists(journal));

  filesystem::rename(drive / "staging", staging);
  filesystem::rename(drive / "old", oldData);
  assert(recoverInventatoryRestore(restore.workspace, restore.settings, error));
  assert(restore.pieces() == 7);
  assert(restoreInventatoryBackup(restore.bundle, elsewhere, restore.settings, error));
}

// Nothing is wrong with the restored inventory: another program has it open, or a newer version of the app
// has worked with it.
void testADatabaseThatCannotBeCheckedIsNotDamaged() {
  RestoreCase restore("restore-not-checked");
  stopWhileDeletingTheOldData(restore, OldData::Whole);
  string error;
  {
    SqliteConnection other;
    assert(openDatabase(restore.workspace / "inventory.db", other));
    assert(execSql(other, "BEGIN EXCLUSIVE"));
    assert(!recoverInventatoryRestore(restore.workspace, restore.settings, error));
    assert(execSql(other, "ROLLBACK"));
    assert(execSql(other, "PRAGMA user_version = 99"));
  }
  assert(folderBeside(restore, ".restore-damaged").empty());
  assert(!recoverInventatoryRestore(restore.workspace, restore.settings, error));
  assert(folderBeside(restore, ".restore-damaged").empty());
  {
    SqliteConnection connection;
    assert(openDatabase(restore.workspace / "inventory.db", connection));
    assert(execSql(connection, "PRAGMA user_version = " + to_string(kInventoryDatabaseSchemaVersion)));
  }
  assert(recoverInventatoryRestore(restore.workspace, restore.settings, error));
  assert(restore.pieces() == 3);
  assert(folderBeside(restore, ".restore-").empty());
}

// The last note of the restore could not be written. The user went to another folder, which the settings name
// now, and comes back.
void testARestoreIsFinishedAlsoAfterAVisitElsewhere() {
  RestoreCase restore("restore-visit");
  InventoryTransferTestHooks hooks;
  hooks.replaceFile = [](const filesystem::path& from, const filesystem::path& to, string& error) {
    if (readTextFile(from).find("cleanup_pending") != string::npos) {
      error = "the disk is full";
      return false;
    }
    filesystem::rename(from, to);
    return true;
  };
  string error;
  assert(!restoreInventatoryBackup(restore.bundle, restore.workspace, restore.settings, error, &hooks));
  RestoreCase::saveSettings(restore.settings, restore.root / "other");
  assert(recoverInventatoryRestore(restore.workspace, restore.settings, error));
  assert(restore.pieces() == 3);
}

#ifndef _WIN32
// The app may not look into one of the two folders right now. That says nothing about the data in it.
void testAFolderThatCannotBeReadIsNotDamaged() {
  if (geteuid() == 0) return;  // root can read everything
  const auto recoverWithout = [](const RestoreCase& restore, const filesystem::path& folder) {
    filesystem::permissions(folder, filesystem::perms::none);
    string error;
    const bool recovered = recoverInventatoryRestore(restore.workspace, restore.settings, error);
    filesystem::permissions(folder, filesystem::perms::owner_all);
    return recovered;
  };
  string error;
  {
    RestoreCase restore("restore-not-readable");
    stopWhileDeletingTheOldData(restore, OldData::Whole);
    assert(!recoverWithout(restore, restore.workspace));
    assert(folderBeside(restore, ".restore-damaged").empty());
    assert(recoverInventatoryRestore(restore.workspace, restore.settings, error));
    assert(restore.pieces() == 3);
  }
  // The restored database is damaged, so the old one is all there is. The restore must not end without it.
  RestoreCase restore("restore-old-not-readable");
  stopWhileDeletingTheOldData(restore, OldData::Whole);
  ofstream(restore.workspace / "inventory.db", ios::binary | ios::trunc) << "damaged";
  assert(!recoverWithout(restore, folderBeside(restore, ".restore-old-data")));
  assert(filesystem::exists(inventory_transfer_detail::restoreJournalPath(restore.settings)));
  recoverInventatoryRestore(restore.workspace, restore.settings, error);
  assert(restore.pieces() == 7);
}

// Something that the restore left behind cannot be deleted. The data is good, so the app opens it.
void testFilesThatCannotBeDeletedDoNotLockTheApp() {
  if (geteuid() == 0) return;  // root can delete everything
  for (const string state : {"prepared", "protecting", "rolled_back"}) {
    setTestNote(state);
    RestoreCase restore("restore-leftovers-" + state);
    inventory_transfer_detail::RestoreJournal journal;
    journal.destination = restore.workspace;
    journal.settings = restore.settings;
    journal.staging = restore.root / "workspace.restore-staging-1";
    journal.oldData = restore.root / "workspace.restore-old-data-1";
    journal.settingsBackup = restore.settings.parent_path() / "settings.conf.restore-old-1";
    journal.destinationExisted = journal.settingsExisted = true;
    journal.state = state;
    const auto locked = journal.staging / "locked";
    filesystem::create_directories(locked);
    ofstream(locked / "file") << "x";
    filesystem::permissions(locked, filesystem::perms::owner_read | filesystem::perms::owner_exec);
    const auto journalPath = inventory_transfer_detail::restoreJournalPath(restore.settings);
    string error;
    assert(inventory_transfer_detail::writeRestoreJournal(journalPath, journal, {}, error));

    assert(recoverInventatoryRestore(restore.workspace, restore.settings, error));
    assert(error.find("couldn't be deleted") != string::npos);
    assert(restore.pieces() == 7);
    assert(filesystem::exists(journalPath));
    filesystem::permissions(locked, filesystem::perms::owner_all);
    assert(recoverInventatoryRestore(restore.workspace, restore.settings, error));
    assert(!filesystem::exists(journalPath));
    assert(!filesystem::exists(journal.staging));
    assert(restore.pieces() == 7);
  }
  setTestNote("");
}
#endif

// With the old data gone the restore has nothing left to say. The app itself finds the damage.
void testADamagedDatabaseAfterARestoreBlocksNoOtherRestore() {
  RestoreCase restore("restore-damaged-alone");
  stopWhileDeletingTheOldData(restore, OldData::Deleted);
  ofstream(restore.workspace / "inventory.db", ios::binary | ios::trunc) << "damaged";
  string error;
  assert(recoverInventatoryRestore(restore.workspace, restore.settings, error));
  assert(readTextFile(restore.workspace / "inventory.db") == "damaged");
  assert(!filesystem::exists(inventory_transfer_detail::restoreJournalPath(restore.settings)));
}

// The user works in the restored inventory while the old data still waits to be deleted, and the power goes
// in the middle of a save. The database is not damaged: SQLite only has to take the half save back.
void testAPowerCutAfterARestoreKeepsTheRestoredData() {
  for (const auto left : {OldData::HalfDeleted, OldData::Whole}) {
    RestoreCase restore(left == OldData::Whole ? "restore-cut-whole" : "restore-cut-half");
    stopWhileDeletingTheOldData(restore, left);
    const auto database = restore.workspace / "inventory.db";
    const auto journal = restore.workspace / "inventory.db-journal";
    const auto copy = restore.root / "copy";
    filesystem::create_directories(copy);
    {
      SqliteConnection connection;
      assert(openDatabase(database, connection));
      assert(execSql(connection, "PRAGMA cache_size=1"));  // So that SQLite writes before the commit.
      assert(execSql(connection, "BEGIN IMMEDIATE"));
      assert(execSql(connection, "UPDATE inventatory_items SET quantity = 99"));
      assert(execSql(connection, "CREATE TABLE filler (a)"));
      assert(execSql(connection,
                     "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 3000) "
                     "INSERT INTO filler SELECT randomblob(900) FROM n"));
      filesystem::copy_file(database, copy / "inventory.db");
      filesystem::copy_file(journal, copy / "inventory.db-journal");
      assert(execSql(connection, "ROLLBACK"));
    }
    filesystem::copy_file(copy / "inventory.db", database, filesystem::copy_options::overwrite_existing);
    filesystem::copy_file(copy / "inventory.db-journal", journal, filesystem::copy_options::overwrite_existing);

    for (int start = 0; start < 2; ++start) {
      string error;
      assert(recoverInventatoryRestore(restore.workspace, restore.settings, error));
      assert(restore.pieces() == 3);
    }
    assert(folderBeside(restore, ".restore-").empty());
  }
}

// Something else than the database does not pass the check. No reason to give up the restored inventory.
void testABrokenSettingsFileDoesNotUndoARestore() {
  for (const auto left : {OldData::HalfDeleted, OldData::Whole}) {
    RestoreCase restore(left == OldData::Whole ? "restore-printer-whole" : "restore-printer-half");
    stopWhileDeletingTheOldData(restore, left);
    ofstream(restore.workspace / "printer.conf", ios::binary) << string("\0\1 no settings", 14);
    string error;
    assert(!inventory_transfer_detail::validateWorkspaceData(restore.workspace, error));
    assert(recoverInventatoryRestore(restore.workspace, restore.settings, error));
    assert(!error.empty());
    assert(restore.pieces() == 3);
    assert(!folderBeside(restore, ".restore-old-data").empty());
  }
}

// The restore was cut off, and then the user opened another folder. That one opens as usual, and the old data
// waits for the day somebody comes back.
void testAnUnfinishedRestoreWaitsForItsFolder() {
  RestoreCase restore("restore-elsewhere");
  InventoryTransferTestHooks hooks;
  hooks.renamePath = [&](const filesystem::path& from, const filesystem::path& to, string&) {
    if (to == restore.workspace) throw runtime_error("the app stops");
    filesystem::rename(from, to);
    return true;
  };
  string error;
  assert(!restoreInventatoryBackup(restore.bundle, restore.workspace, restore.settings, error, &hooks));
  assert(!filesystem::exists(restore.workspace));

  assert(!inventatoryRestoreWaits(restore.root / "other", restore.settings));
  assert(recoverInventatoryRestore(restore.root / "other", restore.settings, error));
  assert(!filesystem::exists(restore.workspace));
  // A folder without an inventory would open empty, as if there had never been one.
  assert(!recoverInventatoryRestore(restore.root / "nothing", restore.settings, error));

  assert(inventatoryRestoreWaits(restore.workspace, restore.settings));
  assert(recoverInventatoryRestore(restore.workspace, restore.settings, error));
  assert(restore.pieces() == 7);
  assert(!inventatoryRestoreWaits(restore.workspace, restore.settings));
}

// A backup on a CD, or one that somebody protected.
void testAReadOnlyBackupCanBeRestored() {
  RestoreCase restore("restore-read-only");
  for (const auto& entry : filesystem::directory_iterator(restore.bundle)) {
    filesystem::permissions(entry.path(), filesystem::perms::owner_read);
  }
  string error;
  assert(restoreInventatoryBackup(restore.bundle, restore.workspace, restore.settings, error));
  assert(restore.pieces() == 3);
  const auto fresh = restore.root / "fresh";
  assert(restoreInventatoryBackup(restore.bundle, fresh, restore.root / "fresh.conf", error));
  InventoryStore store;
  assert(store.load(fresh / "inventory.db"));
  assert(store.save(fresh / "inventory.db"));
  for (const auto& entry : filesystem::directory_iterator(restore.bundle)) {
    filesystem::permissions(entry.path(), filesystem::perms::owner_all);  // Windows cannot delete them otherwise.
  }
}

void testABackupHoldsEveryFileOfTheWorkspace() {
  RestoreCase workspace("backup-every-file");
  const vector<string> files = {"activity.tsv", "printer.conf", "quick_labels.conf"};
  assert(saveQuickLabels(quickLabelsPath(workspace.workspace), {"5V", "GND"}, 1));
  LabelPrinterService printer;
  printer.setConfiguredPrinter("Label printer");
  assert(printer.saveConfig(workspace.workspace / "printer.conf"));
  assert(saveActivities(workspace.workspace / "activity.tsv", {makeActivity("stock", "Counted")}));
  string error;
  assert(createInventatoryBackup(workspace.workspace, workspace.settings, workspace.root / "all", "1.0.0", error));
  for (const auto& file : files) {
    setTestNote(file);
    assert(readTextFile(workspace.root / "all" / file) == readTextFile(workspace.workspace / file));
  }
}

// The user finds out now, not on the day the backup is needed.
void testABackupThatCannotBeRestoredIsNotReportedAsSaved() {
  RestoreCase workspace("backup-damaged");
  ofstream(workspace.workspace / "quick_labels.conf", ios::binary) << "quick_label=\"unterminated\n";
  string error;
  assert(!createInventatoryBackup(workspace.workspace, workspace.settings, workspace.root / "bad", "1.0.0", error));
  assert(!filesystem::exists(workspace.root / "bad"));
}

void testABackupWithoutTheInventoryIsRefused() {
  RestoreCase restore("backup-no-inventory");
  string error;
  assert(validateInventatoryBackup(restore.bundle, error));
  filesystem::remove(restore.bundle / "inventory.db");
  istringstream manifest(readTextFile(restore.bundle / "manifest.tsv"));
  ofstream shorter(restore.bundle / "manifest.tsv", ios::binary | ios::trunc);
  int left = 0;
  for (string line; getline(manifest, line);) {
    if (line.find("inventory.db") != string::npos) continue;
    shorter << line << '\n';
    ++left;
  }
  shorter.close();
  assert(left > 1);
  assert(!validateInventatoryBackup(restore.bundle, error));
  assert(!restoreInventatoryBackup(restore.bundle, restore.workspace, restore.settings, error));
  assert(restore.pieces() == 7);
}

// Another program has the database open in write-ahead mode: the newest count is in a file next to it.
void testABackupHoldsTheNewestCount() {
  RestoreCase workspace("backup-newest");
  SqliteConnection other;
  assert(openDatabase(workspace.workspace / "inventory.db", other));
  assert(execSql(other, "PRAGMA journal_mode=WAL"));
  assert(execSql(other, "UPDATE inventatory_items SET quantity=70"));
  const auto backup = workspace.root / "newest";
  string error;
  assert(createInventatoryBackup(workspace.workspace, workspace.settings, backup, "1.0.0", error));
  InventoryStore copy;
  assert(copy.load(backup / "inventory.db"));
  assert(copy.items().front().quantity == 70);
}

// SQLite would play the journal of the old database into the restored one.
void testTheJournalOfTheOldDatabaseIsNotKept() {
  RestoreCase restore("restore-journal");
  const vector<string> journals = {"inventory.db-wal", "inventory.db-shm", "inventory.db-journal"};
  for (const auto& name : journals) ofstream(restore.workspace / name, ios::binary) << "of the old database";
  ofstream(restore.workspace / "my notes.txt", ios::binary) << "keep me";
  string error;
  assert(restoreInventatoryBackup(restore.bundle, restore.workspace, restore.settings, error));
  for (const auto& name : journals) {
    setTestNote(name);
    assert(!filesystem::exists(restore.workspace / name));
  }
  assert(readTextFile(restore.workspace / "my notes.txt") == "keep me");
  assert(restore.pieces() == 3);
}

// The old data is backed up first and the restored copy is made next to it, so both need room.
void testARestoreNeedsRoomForBothCopies() {
  RestoreCase restore("restore-room");
  TransferSpace old, bundle, both;
  string error;
  assert(inventatoryBackupSpace(restore.workspace, restore.root, old, error));
  assert(inventatoryBackupSpace(restore.bundle, restore.root, bundle, error));
  assert(inventatoryRestoreSpace(restore.bundle, restore.workspace, both, error));
  assert(both.required == old.required + bundle.required);
}

// The journal is what a later start cleans up with. A folder made before it is written stays for good when
// the app stops in between, with a full copy of the inventory in it.
void testTheJournalIsWrittenBeforeTheCopyIsMade() {
  RestoreCase restore("restore-journal-first");
  InventoryTransferTestHooks hooks;
  int journals = 0;
  hooks.replaceFile = [&](const filesystem::path&, const filesystem::path&, string& error) {
    ++journals;
    for (const auto& entry : filesystem::directory_iterator(restore.root)) {
      assert(entry.path().filename().u8string().find(".restore-staging") == string::npos);
    }
    error = "stopped here";
    return false;
  };
  string error;
  assert(!restoreInventatoryBackup(restore.bundle, restore.workspace, restore.settings, error, &hooks));
  assert(journals == 1);
  assert(restore.pieces() == 7);
}

// Every step of a restore fails once, before or after it did its work, and then the app stops at every step of
// taking the restore back. The next start has to find either inventory whole, with the user's own file in it.
class StepsOfARestore {
 public:
  enum class Failure { InsteadOfTheStep, AfterTheStep };
  StepsOfARestore(int failAt, Failure failure, int stopAt) : failAt_(failAt), failure_(failure), stopAt_(stopAt) {
    hooks.copyFile = [this](const filesystem::path& from, const filesystem::path& to, string& error) {
      return step(error, [&] { filesystem::copy_file(from, to, filesystem::copy_options::overwrite_existing); });
    };
    hooks.renamePath = [this](const filesystem::path& from, const filesystem::path& to, string& error) {
      return step(error, [&] { filesystem::rename(from, to); });
    };
    hooks.replaceFile = hooks.renamePath;
    hooks.removeAll = [this](const filesystem::path& path, string& error) {
      return step(error, [&] { filesystem::remove_all(path); });
    };
    hooks.saveSettings = [this](const filesystem::path& path, const AppSettings& settings, string& error) {
      return step(error, [&] { assert(saveAppSettings(path, settings)); });
    };
  }
  int count() const { return steps_; }
  InventoryTransferTestHooks hooks;

 private:
  bool step(string& error, const function<void()>& work) {
    const int now = ++steps_;
    if (now >= stopAt_) throw runtime_error("the app stops");
    if (now == failAt_ && failure_ == Failure::InsteadOfTheStep) {
      error = "failed";
      return false;
    }
    work();
    if (now == failAt_) error = "failed";
    return now != failAt_;
  }
  int failAt_;
  Failure failure_;
  int stopAt_;
  int steps_ = 0;
};

void testAnInterruptedRollbackIsFinishedAtTheNextStart() {
  const RestoreCase original("restore-steps");
  ofstream(original.workspace / "notes.txt") << "my own notes";
  const auto root = original.root.parent_path() / "restore-step";
  int restored = 0;
  int takenBack = 0;
  // Gives the number of steps that were made.
  const auto run = [&](int failAt, StepsOfARestore::Failure failure, int stopAt) {
    setTestNote("fail at " + to_string(failAt) +
                (failure == StepsOfARestore::Failure::AfterTheStep ? " after it" : "") + ", stop at " +
                to_string(stopAt));
    filesystem::remove_all(root);
    filesystem::copy(original.root, root, filesystem::copy_options::recursive);
    const auto workspace = root / "workspace";
    const auto settingsFile = root / "home" / "settings.conf";
    RestoreCase::saveSettings(settingsFile, workspace);
    StepsOfARestore steps(failAt, failure, stopAt);
    string error;
    restoreInventatoryBackup(root / "bundle", workspace, settingsFile, error, &steps.hooks);
    // The first start may say that something was wrong. The second one is a normal start.
    if (!recoverInventatoryRestore(workspace, settingsFile, error)) {
      assert(recoverInventatoryRestore(workspace, settingsFile, error));
    }
    InventoryStore store;
    assert(store.load(workspace / "inventory.db"));
    const int pieces = store.items().front().quantity;
    assert(pieces == 7 || pieces == 3);
    ++(pieces == 3 ? restored : takenBack);
    assert(readTextFile(workspace / "notes.txt") == "my own notes");
    AppSettings settings;
    assert(loadAppSettings(settingsFile, settings));
    assert(settings.dataDirectory == workspace);
    for (const auto& folder : {root, root / "home"}) {
      for (const auto& entry : filesystem::directory_iterator(folder)) {
        const auto name = entry.path().filename().u8string();
        // A small file that was not finished yet: the journal or the settings, and no inventory.
        if (name.find("restore-journal.tmp-") != string::npos || name.find("restore-copy-") != string::npos) continue;
        setTestNote("left behind: " + name + ", fail at " + to_string(failAt) + ", stop at " + to_string(stopAt));
        assert(name.find("restore-") == string::npos);
      }
    }
    return steps.count();
  };
  constexpr int kNever = 1000;
  using Failure = StepsOfARestore::Failure;
  const int all = run(kNever, Failure::InsteadOfTheStep, kNever);
  assert(all > 15);
  for (int step = 1; step <= all; ++step) {
    run(kNever, Failure::InsteadOfTheStep, step);
    for (const auto failure : {Failure::InsteadOfTheStep, Failure::AfterTheStep}) {
      const int steps = run(step, failure, kNever);
      for (int stop = step + 1; stop <= steps; ++stop) run(step, failure, stop);
    }
  }
  assert(restored > 0 && takenBack > 0);
  setTestNote("");
}

void testARestoreDoesNotTurnAConnectionOn() {
  RestoreCase restore("restore-connections");
  const auto afterRestoreWith = [&](bool on) {
    AppSettings settings;
    assert(loadAppSettings(restore.settings, settings));
    settings.updateChecksEnabled = settings.digiKeyEnabled = settings.tmeEnabled = settings.mouserEnabled = on;
    assert(saveAppSettings(restore.settings, settings));
    string error;
    assert(restoreInventatoryBackup(restore.bundle, restore.workspace, restore.settings, error));
    assert(loadAppSettings(restore.settings, settings));
    assert(settings.digiKeyEnabled == settings.updateChecksEnabled &&
           settings.tmeEnabled == settings.updateChecksEnabled &&
           settings.mouserEnabled == settings.updateChecksEnabled);
    return settings.updateChecksEnabled;
  };
  assert(afterRestoreWith(true));
  assert(!afterRestoreWith(false));
}

#ifndef _WIN32
filesystem::perms accessOf(const filesystem::path& path) { return filesystem::status(path).permissions(); }

// The user shares the folder with a group. The restored one is as open as the old one was, and no more.
void testARestoredFolderKeepsItsAccess() {
  using perms = filesystem::perms;
  RestoreCase restore("restore-access");
  string error;
  const auto database = restore.workspace / "inventory.db";
  for (const auto& [folder, file] : {pair{perms(0770), perms(0660)}, pair{perms(0700), perms(0600)}}) {
    filesystem::permissions(restore.workspace, folder);
    filesystem::permissions(database, file);
    assert(restoreInventatoryBackup(restore.bundle, restore.workspace, restore.settings, error));
    assert(accessOf(restore.workspace) == folder);
    assert(accessOf(database) == file);
  }
  // Copied from a read-only disk. The app has to be able to save again.
  filesystem::permissions(database, perms(0444));
  assert(restoreInventatoryBackup(restore.bundle, restore.workspace, restore.settings, error));
  assert(accessOf(database) == perms(0644));
  const auto fresh = restore.root / "fresh";
  assert(restoreInventatoryBackup(restore.bundle, fresh, restore.root / "fresh.conf", error));
  assert(accessOf(fresh) == perms::owner_all);
  assert(accessOf(restore.bundle) == perms::owner_all);
}

// The data folder is a link to another disk. The app stopped just after it had moved the old data aside, so
// the link leads to nothing. The next start finds the old data and puts it back.
void testRecoveryFindsTheOldDataBehindALink() {
  RestoreCase restore("restore-behind-link");
  const auto linked = restore.root / "linked";
  filesystem::create_directory_symlink(restore.workspace, linked);
  RestoreCase::saveSettings(restore.settings, linked);
  InventoryTransferTestHooks hooks;
  hooks.renamePath = [&](const filesystem::path& from, const filesystem::path& to, string& error) {
    if (to == restore.workspace) {
      error = "stopped here";
      return false;
    }
    filesystem::rename(from, to);
    return true;
  };
  string error;
  assert(!restoreInventatoryBackup(restore.bundle, linked, restore.settings, error, &hooks));
  assert(!filesystem::exists(linked));

  recoverInventatoryRestore(linked, restore.settings, error);
  assert(filesystem::is_symlink(linked));
  assert(restore.pieces() == 7);
  assert(recoverInventatoryRestore(linked, restore.settings, error));
}
#endif

}  // namespace

void inventatory_test::registerTransferTests(TestList& tests) {
#ifndef _WIN32
  tests.add("transfer", "BackupAndRestoreThroughDataFolderLinks", testBackupAndRestoreThroughDataFolderLinks);
#endif
  tests.add("transfer", "RestoreHoldsWaitingScans", testRestoreHoldsWaitingScans);
#ifndef _WIN32
  tests.add("transfer", "RestoreKeepsMachineSpecificSettings", testRestoreKeepsMachineSpecificSettings);
#endif
  tests.add("transfer", "TheJournalIsWrittenBeforeTheCopyIsMade", testTheJournalIsWrittenBeforeTheCopyIsMade);
  tests.add("transfer", "ARestoreDoesNotTurnAConnectionOn", testARestoreDoesNotTurnAConnectionOn);
  tests.add("transfer", "AnInterruptedRollbackIsFinishedAtTheNextStart",
            testAnInterruptedRollbackIsFinishedAtTheNextStart);
#ifndef _WIN32
  tests.add("transfer", "ARestoredFolderKeepsItsAccess", testARestoredFolderKeepsItsAccess);
#endif
  tests.add("transfer", "PathComparisonHelpers", testPathComparisonHelpers);
  tests.add("transfer", "BackupExportAndRestoreWorkflow", testBackupExportAndRestoreWorkflow);
  tests.add("transfer", "BackupEmptyWorkspaceAndInvalidSources", testBackupEmptyWorkspaceAndInvalidSources);
  tests.add("transfer", "BackupAndRestoreCheckFreeSpace", testBackupAndRestoreCheckFreeSpace);
  tests.add("transfer", "BackupBundleEnumerationFailure", testBackupBundleEnumerationFailure);
  tests.add("transfer", "BackupBundleDetectsSameSizeCorruption", testBackupBundleDetectsSameSizeCorruption);
  tests.add("transfer", "BackupBundleHoldsOnlyDocumentedFiles", testBackupBundleHoldsOnlyDocumentedFiles);
  tests.add("transfer", "CorruptRestoreJournalLeavesWorkspaceAlone", testCorruptRestoreJournalLeavesWorkspaceAlone);
  tests.add("transfer", "ARestoreDoesNotStartWhileAnotherOneIsUnfinished",
            testARestoreDoesNotStartWhileAnotherOneIsUnfinished);
  tests.add("transfer", "ARestoreThatEndsWithWrongSettingsIsTakenBack",
            testARestoreThatEndsWithWrongSettingsIsTakenBack);
  tests.add("transfer", "RecoveryReturnsTheOldDataWhenTheRestoredDataIsDamaged",
            testRecoveryReturnsTheOldDataWhenTheRestoredDataIsDamaged);
  tests.add("transfer", "RecoveryDeletesNothingWhenNoCopyIsWhole", testRecoveryDeletesNothingWhenNoCopyIsWhole);
  tests.add("transfer", "RecoveryDoesNotOpenAFolderWithoutItsDatabase",
            testRecoveryDoesNotOpenAFolderWithoutItsDatabase);
  tests.add("transfer", "AnUnfinishedRestoreIsNeverForgotten", testAnUnfinishedRestoreIsNeverForgotten);
  tests.add("transfer", "ADatabaseThatCannotBeCheckedIsNotDamaged", testADatabaseThatCannotBeCheckedIsNotDamaged);
  tests.add("transfer", "ARestoreIsFinishedAlsoAfterAVisitElsewhere", testARestoreIsFinishedAlsoAfterAVisitElsewhere);
#ifndef _WIN32
  tests.add("transfer", "AFolderThatCannotBeReadIsNotDamaged", testAFolderThatCannotBeReadIsNotDamaged);
  tests.add("transfer", "FilesThatCannotBeDeletedDoNotLockTheApp", testFilesThatCannotBeDeletedDoNotLockTheApp);
#endif
  tests.add("transfer", "ADamagedDatabaseAfterARestoreBlocksNoOtherRestore",
            testADamagedDatabaseAfterARestoreBlocksNoOtherRestore);
  tests.add("transfer", "APowerCutAfterARestoreKeepsTheRestoredData", testAPowerCutAfterARestoreKeepsTheRestoredData);
  tests.add("transfer", "ABrokenSettingsFileDoesNotUndoARestore", testABrokenSettingsFileDoesNotUndoARestore);
  tests.add("transfer", "AnUnfinishedRestoreWaitsForItsFolder", testAnUnfinishedRestoreWaitsForItsFolder);
  tests.add("transfer", "AReadOnlyBackupCanBeRestored", testAReadOnlyBackupCanBeRestored);
  tests.add("transfer", "ABackupHoldsEveryFileOfTheWorkspace", testABackupHoldsEveryFileOfTheWorkspace);
  tests.add("transfer", "ABackupThatCannotBeRestoredIsNotReportedAsSaved",
            testABackupThatCannotBeRestoredIsNotReportedAsSaved);
  tests.add("transfer", "ABackupWithoutTheInventoryIsRefused", testABackupWithoutTheInventoryIsRefused);
  tests.add("transfer", "ABackupHoldsTheNewestCount", testABackupHoldsTheNewestCount);
  tests.add("transfer", "TheJournalOfTheOldDatabaseIsNotKept", testTheJournalOfTheOldDatabaseIsNotKept);
  tests.add("transfer", "ARestoreNeedsRoomForBothCopies", testARestoreNeedsRoomForBothCopies);
#ifndef _WIN32
  tests.add("transfer", "RecoveryFindsTheOldDataBehindALink", testRecoveryFindsTheOldDataBehindALink);
#endif
}
