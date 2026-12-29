// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/transfer/InventoryTransferPrivate.h"

#include "core/settings/AppSettings.h"
#include "core/bom/BomProjectStore.h"
#include "core/storage/AtomicFile.h"
#include "core/storage/InventorySqlite.h"
#include "label_printer/core/LabelPrinter.h"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace inventatory {
using namespace std;

using namespace inventory_transfer_detail;

bool createInventatoryBackup(const filesystem::path& dataDirectory, const filesystem::path& appSettingsPath,
                             const filesystem::path& destinationDirectory, const string& applicationVersion,
                             string& error, const InventoryTransferTestHooks* testHooks) {
  error.clear();
  error_code filesystemError;
#ifndef _WIN32
  // A data folder that is a symlink (dotfile manager, moved folder) is followed to its target.
  if (filesystem::is_symlink(dataDirectory, filesystemError) && !filesystemError) {
    const auto resolved = filesystem::canonical(dataDirectory, filesystemError);
    if (filesystemError || !filesystem::is_directory(resolved, filesystemError) || filesystemError) {
      error = "the link to your inventory folder leads nowhere: " + dataDirectory.u8string();
      return false;
    }
    return createInventatoryBackup(resolved, appSettingsPath, destinationDirectory, applicationVersion, error,
                                   testHooks);
  }
  filesystemError.clear();
#endif
  if (!filesystem::is_directory(dataDirectory, filesystemError) || filesystemError) {
    error = "your inventory folder is gone: " + dataDirectory.u8string();
    return false;
  }
  if (isLinkedOrReparseArtifact(dataDirectory, filesystemError) || filesystemError) {
    error = "your inventory folder is only a link";
    return false;
  }
  const auto inventorySource = dataDirectory / "inventory.db";
  if (isLinkedOrReparseArtifact(inventorySource, filesystemError) || filesystemError ||
      !filesystem::is_regular_file(inventorySource, filesystemError) || filesystemError) {
    error = "there is no inventory in your folder";
    return false;
  }
  if (filesystem::exists(destinationDirectory, filesystemError)) {
    error = "there is a backup with this name already";
    return false;
  }
  if (filesystemError) {
    error = "that folder can't be read: " + filesystemError.message();
    return false;
  }
  bool overlap = false;
  if (!pathsOverlap(dataDirectory, destinationDirectory, overlap, error)) return false;
  if (overlap) {
    error = "this folder is inside your inventory folder. Choose another one";
    return false;
  }
  if (!pathsOverlap(destinationDirectory, appSettingsPath, overlap, error)) return false;
  if (overlap) {
    error = "the settings of Inventatory are in that folder. Choose another one";
    return false;
  }
  if (!pathsOverlap(dataDirectory, appSettingsPath, overlap, error)) return false;
  if (overlap) {
    error = "the settings of Inventatory are inside your inventory folder";
    return false;
  }
  if (applicationVersion.empty() || containsLineBreakOrTab(applicationVersion)) {
    error = "Backup application version is invalid";
    return false;
  }

  const vector<string> optionalNames = {"activity.tsv", "printer.conf", "quick_labels.conf"};
  for (const auto& name : optionalNames) {
    const auto source = dataDirectory / name;
    const auto sourceStatus = filesystem::symlink_status(source, filesystemError);
    if (filesystemError && sourceStatus.type() != filesystem::file_type::not_found) {
      error = "one of your files can't be read: " + name;
      return false;
    }
    filesystemError.clear();
    if (sourceStatus.type() == filesystem::file_type::symlink ||
        (sourceStatus.type() != filesystem::file_type::not_found &&
         isLinkedOrReparseArtifact(source, filesystemError))) {
      error = "this isn't a normal file: " + name;
      return false;
    }
    if (filesystemError) {
      error = "one of your files can't be read: " + name;
      return false;
    }
    const bool sourceExists = filesystem::exists(source, filesystemError);
    if (filesystemError) {
      error = "one of your files can't be read: " + name;
      return false;
    }
    if (!sourceExists) continue;
    if (!filesystem::is_regular_file(source, filesystemError) || filesystemError) {
      error = "this isn't a normal file: " + name;
      return false;
    }
  }
  // Refuse before the copies start. If the disk still fills up, the staging folder is removed.
  TransferSpace space;
  if (!inventatoryBackupSpace(dataDirectory, destinationDirectory, space, error, testHooks)) return false;
  if (!space.enough()) {
    error = transferSpaceError(space);
    return false;
  }

  AppSettings settings;
  if (!loadAppSettings(appSettingsPath, settings)) {
    error = "your settings can't be read";
    return false;
  }
  settings.dataDirectory = filesystem::path(".");

  filesystem::path staging;
  if (!createUniqueDirectory(destinationDirectory, ".backup-staging", staging, error)) return false;
  const TransferOps ops{testHooks};
  const auto fail = [&](const string& primary) {
    string cleanupError;
    ops.removeAll(staging, cleanupError);
    error = primary;
    return false;
  };
  if (!saveAppSettings(staging / "settings.conf", settings)) return fail("the settings couldn't be written into it");
  string snapshotError;
  if (!createSqliteSnapshot(dataDirectory / "inventory.db", staging / "inventory.db", &snapshotError)) {
    return fail(snapshotError.empty() ? "your inventory couldn't be copied" : snapshotError);
  }
  for (const auto& name : optionalNames) {
    const auto source = dataDirectory / name;
    const bool sourceExists = filesystem::exists(source, filesystemError);
    if (filesystemError) return fail("one of your files can't be read: " + name);
    if (!sourceExists) {
      filesystemError.clear();
      continue;
    }
    if (filesystem::is_symlink(source, filesystemError) || filesystemError ||
        !filesystem::is_regular_file(source, filesystemError) || filesystemError) {
      return fail("this isn't a normal file: " + name);
    }
    if (!ops.copy(source, staging / name, error)) return fail(error);
  }

  const vector<string> names = {"inventory.db", "activity.tsv", "printer.conf", "quick_labels.conf", "settings.conf"};
  vector<BackupEntry> entries;
  for (const auto& name : names) {
    const auto target = staging / name;
    filesystemError.clear();
    const bool targetExists = filesystem::exists(target, filesystemError);
    if (filesystemError) return fail("a copied file can't be read: " + name);
    if (!targetExists) continue;
    const bool targetIsFile = filesystem::is_regular_file(target, filesystemError);
    if (filesystemError) return fail("a copied file can't be read: " + name);
    if (!targetIsFile) return fail("this isn't a normal file: " + name);
    BackupEntry entry;
    entry.name = name;
    entry.size = filesystem::file_size(target, filesystemError);
    if (filesystemError || !sha256File(target, entry.hash, error)) return fail(error);
    entries.push_back(move(entry));
  }
  if (!writeManifest(staging, applicationVersion, entries, error)) return fail(error);
  // Read-only check: it must not migrate or create the database.
  if (!validateInventatoryBackup(staging, error)) return fail(error);
  // Flush the file names to disk before the rename publishes the backup.
  string syncError;
  if (!syncDirectory(staging, &syncError)) return fail("the disk didn't finish writing it: " + syncError);
  if (!ops.rename(staging, destinationDirectory, error)) return fail(error);
  return true;
}

int inventatoryBackupParts(const filesystem::path& backupDirectory) {
  SqliteConnection connection;
  SqliteStatement statement;
  if (!openDatabaseReadOnly(backupDirectory / "inventory.db", connection) ||
      sqliteApi().prepare_v2(connection.db, "SELECT COUNT(*) FROM inventatory_items", -1, &statement.stmt, nullptr) !=
          SQLITE_OK ||
      sqliteApi().step(statement.stmt) != SQLITE_ROW) {
    return -1;
  }
  return sqliteApi().column_int(statement.stmt, 0);
}

bool validateInventatoryBackup(const filesystem::path& backupDirectory, string& error) {
  try {
    error.clear();
    error_code filesystemError;
    if (isLinkedOrReparseArtifact(backupDirectory, filesystemError) || filesystemError ||
        !filesystem::is_directory(backupDirectory, filesystemError) || filesystemError) {
      error = "that folder doesn't exist";
      return false;
    }
    vector<BackupEntry> entries;
    return readManifest(backupDirectory, entries, error) && validateEntries(backupDirectory, entries, error);
  } catch (const filesystem::filesystem_error& exception) {
    error = string("it can't be read: ") + exception.what();
    return false;
  } catch (const exception& exception) {
    error = string("it can't be read: ") + exception.what();
    return false;
  }
}

}  // namespace inventatory
