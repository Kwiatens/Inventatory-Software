// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/transfer/InventoryTransferPrivate.h"

#include "core/settings/AppSettings.h"
#include "core/bom/BomProjectStore.h"
#include "core/storage/InventorySqlite.h"
#include "label_printer/core/LabelPrinter.h"

#include <exception>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace inventatory {
using namespace std;
namespace inventory_transfer_detail {

namespace {

// An empty file does not count: SQLite opens one as a new database, and the app would show an empty inventory.
// Throws when nobody can tell, for example without permission. That is not the same as missing.
bool holdsDatabase(const filesystem::path& directory) {
  const auto file = directory / "inventory.db";
  return filesystem::exists(file) && filesystem::file_size(file) > 0;
}

enum class DatabaseState { Good, Damaged, Unknown };

// Unknown when another program has locked the database, when it cannot be read, or when a newer version of
// the app wrote it. None of that says anything about the data in it.
DatabaseState lookAtDatabase(const filesystem::path& directory) {
  SqliteConnection connection;
  if (!openDatabaseReadOnly(directory / "inventory.db", connection)) return DatabaseState::Unknown;
  // In one transaction, so that nobody can lock the database half way through the checks.
  if (!execSql(connection, "BEGIN") || !execSql(connection, "SELECT count(*) FROM sqlite_master")) {
    const int code = sqlite3_errcode(connection.db) & 0xff;
    return code == SQLITE_CORRUPT || code == SQLITE_NOTADB ? DatabaseState::Damaged : DatabaseState::Unknown;
  }
  SqliteStatement version;
  if (sqliteApi().prepare_v2(connection.db, "PRAGMA user_version", -1, &version.stmt, nullptr) == SQLITE_OK &&
      sqliteApi().step(version.stmt) == SQLITE_ROW &&
      sqliteApi().column_int(version.stmt, 0) > kInventoryDatabaseSchemaVersion) {
    return DatabaseState::Unknown;
  }
  string ignored;
  return validateInventoryDatabase(connection, &ignored) && validateBomProjects(connection, &ignored)
             ? DatabaseState::Good
             : DatabaseState::Damaged;
}

// The app may have stopped in the middle of a save. SQLite takes that save back when somebody opens the
// database, but it has to write for it, and the checks here only read: to them the database looks damaged.
void takeBackInterruptedSave(const filesystem::path& directory) {
  error_code ignored;
  if (!filesystem::exists(directory / "inventory.db-journal", ignored)) return;
  SqliteConnection connection;
  if (openDatabase(directory / "inventory.db", connection, false)) {
    execSql(connection, "SELECT count(*) FROM sqlite_master");
  }
}

// What a rollback leaves for the end: the settings and the data of the user are back.
bool finishRollback(RestoreJournal journal, const TransferOps& ops, string& error) {
  string ignored;
  filesystem::path keptCopy;
  // This restore was finished, so the user may have worked in the copy since. It stays, however damaged.
  if (journal.state == "cleanup_pending" && filesystem::exists(journal.staging)) {
    filesystem::path kept;
    if (!chooseUnusedSibling(journal.destination, ".restore-damaged", kept, error) ||
        !ops.rename(journal.staging, kept, error)) {
      return false;
    }
    keptCopy = kept;
  }
  journal.state = "rolled_back";
  const auto journalPath = restoreJournalPath(journal.settings);
  // On a full disk this fails, and the folders alone still tell how far the rollback got.
  writeRestoreJournal(journalPath, journal, ops, ignored);
  // The staging folder goes after the settings backup: while it is there, oldDataIsBack() is true.
  if (!ops.removeAll(journal.settingsBackup, error) || !ops.removeAll(journal.staging, error) ||
      !ops.removeAll(journalPath, error)) {
    return false;
  }
  if (!keptCopy.empty()) {
    error = "The restored inventory is damaged, so the one from before the restore is back. The damaged one is in " +
            keptCopy.u8string();
  }
  return true;
}

// The data is good, and only something next to it could not be deleted. The next start tries again.
bool openWithLeftovers(string& error) {
  error = "An interrupted restore left files that could not be deleted. " + error;
  return true;
}

// A rollback was interrupted after it had put the old folder back. On the way forward these three never
// come together after "protecting": the staging folder becomes the destination while the old data is kept.
bool oldDataIsBack(const RestoreJournal& journal, bool oldDataExists) {
  return journal.destinationExisted && !oldDataExists && filesystem::exists(journal.destination) &&
         filesystem::exists(journal.staging);
}

}  // namespace

bool rollbackRestore(const RestoreJournal& journal, const TransferOps& ops, string& error) {
  string stepError;
  bool oldDataExists = false;
  if (!inspectOwnedArtifact(journal.oldData, journal.destination, ".restore-old-data", true, false, oldDataExists,
                            stepError)) {
    error = stepError;
    return false;
  }
  bool stagingExists = false;
  if (!inspectOwnedArtifact(journal.staging, journal.destination, ".restore-staging", true, false, stagingExists,
                            stepError)) {
    error = stepError;
    return false;
  }
  const bool dataIsBack = oldDataIsBack(journal, oldDataExists);
  if (journal.destinationExisted && !oldDataExists && !dataIsBack) {
    // Never remove the active destination unless the owned protected copy exists to put back.
    error = "Required restore artifact is missing";
    return false;
  }
  if (!journal.destinationExisted && oldDataExists) {
    // Never remove an unexpected old-data artifact: it may be user data or a journal mismatch.
    error = "Unexpected protected old-data artifact is present";
    return false;
  }
  bool settingsBackupExists = false;
  // The backup of the settings goes after they are back, so an interrupted rollback may have removed it.
  if (!inspectOwnedArtifact(journal.settingsBackup, journal.settings, ".restore-old", false,
                            journal.settingsExisted && !dataIsBack, settingsBackupExists, stepError)) {
    error = stepError;
    return false;
  }
  if (!journal.settingsExisted && settingsBackupExists) {
    error = "Unexpected settings backup is present";
    return false;
  }
  if (journal.destinationExisted && !dataIsBack) {
    error_code filesystemError;
    const bool destinationExists = filesystem::exists(journal.destination, filesystemError);
    if (filesystemError) {
      error = "Unable to inspect restored data during rollback: " + filesystemError.message();
      return false;
    }
    // Return unmanaged entries from staging before it is discarded below.
    if (stagingExists &&
        !moveUnmanagedEntries(journal.staging, journal.oldData, WorkspaceEntrySource::RestoredCopy, ops,
                              stepError)) {
      error = "Unable to return preserved files to the protected data: " + stepError;
      return false;
    }
    // The restored copy goes back to the name that the journal knows. If this is interrupted, the next
    // start still finds it, with the user's own files that are in it.
    auto newData = journal.staging;
    if (destinationExists) {
      if ((stagingExists && !chooseUnusedSibling(journal.destination, ".restore-rollback-new", newData, stepError)) ||
          !ops.rename(journal.destination, newData, stepError)) {
        error = stepError;
        return false;
      }
      // Move preserved entries out of the failed replacement; only restore-owned files may go.
      string returnError;
      if (!moveUnmanagedEntries(newData, journal.oldData, WorkspaceEntrySource::RestoredCopy, ops, returnError)) {
        string restoreError;
        if (!ops.rename(newData, journal.destination, restoreError) && !restoreError.empty()) {
          returnError += "; failed to restore the active destination: " + restoreError;
        }
        error = "Unable to return preserved files to the protected data: " + returnError;
        return false;
      }
    }
    if (!ops.rename(journal.oldData, journal.destination, stepError)) {
      // Also false when the folder has moved and only the flush after it failed. Then it stays where it is.
      if (destinationExists && !filesystem::exists(journal.destination, filesystemError)) {
        string restoreError;
        if (!ops.rename(newData, journal.destination, restoreError) && !restoreError.empty()) {
          stepError += "; failed to restore the active destination: " + restoreError;
        }
      }
      error = stepError;
      return false;
    }
    if (newData != journal.staging && !ops.removeAll(newData, stepError)) {
      error = "Restored data was rolled back, but the failed activation could not be removed: " + stepError;
      return false;
    }
  } else if (!journal.destinationExisted && filesystem::exists(journal.destination) &&
             !ops.removeAll(journal.destination, stepError)) {
    error = stepError;
    return false;
  }
  if ((!journal.settingsExisted || settingsBackupExists) && !restoreSettingsFromJournal(journal, ops, stepError)) {
    error = stepError;
    return false;
  }
  error.clear();
  return finishRollback(journal, ops, error);  // With a notice when it kept a damaged copy.
}

bool cleanupCommittedRestore(const RestoreJournal& journal, const TransferOps& ops, string& error) {
  string stepError;
  bool oldDataExists = false;
  if (!inspectOwnedArtifact(journal.oldData, journal.destination, ".restore-old-data", true, false, oldDataExists,
                            stepError)) {
    error = "Restored data is active, but old-data cleanup is pending: " + stepError;
    return false;
  }
  if (!journal.destinationExisted && oldDataExists) {
    error = "Restored data is active, but unexpected old-data cleanup is pending";
    return false;
  }

  bool settingsBackupExists = false;
  if (!inspectOwnedArtifact(journal.settingsBackup, journal.settings, ".restore-old", false, false,
                            settingsBackupExists, stepError)) {
    error = "Restored data is active, but settings backup cleanup is pending: " + stepError;
    return false;
  }
  if (!journal.settingsExisted && settingsBackupExists) {
    error = "Restored data is active, but unexpected settings backup cleanup is pending";
    return false;
  }

  bool stagingExists = false;
  if (!inspectOwnedArtifact(journal.staging, journal.destination, ".restore-staging", true, false, stagingExists,
                            stepError)) {
    error = "Restored data is active, but staging cleanup is pending: " + stepError;
    return false;
  }
  if (stagingExists && !ops.removeAll(journal.staging, stepError)) {
    error = "Restored data is active, but staging cleanup failed: " + stepError;
    return false;
  }
  // Move leftover unmanaged entries back first; a name clash keeps the old data in place.
  if (oldDataExists &&
      !moveUnmanagedEntries(journal.oldData, journal.destination, WorkspaceEntrySource::OldWorkspace, ops,
                            stepError)) {
    error = "Restored data is active, but preserved files could not be moved back: " + stepError;
    return false;
  }
  if (oldDataExists && !ops.removeAll(journal.oldData, stepError)) {
    error = "Restored data is active, but old data cleanup failed: " + stepError;
    return false;
  }
  if (settingsBackupExists && !ops.removeAll(journal.settingsBackup, stepError)) {
    error = "Restored data is active, but settings backup cleanup failed: " + stepError;
    return false;
  }
  if (!ops.removeAll(restoreJournalPath(journal.settings), stepError)) {
    error = "Restored data is active, but restore journal cleanup failed: " + stepError;
    return false;
  }
  return true;
}

}  // namespace inventory_transfer_detail

using namespace inventory_transfer_detail;

namespace {

// A restore works on the folder that a linked data folder leads to. While that folder is moved aside the
// link leads nowhere, and canonical() cannot follow it. The link itself still says where it was.
filesystem::path folderBehindLinks(filesystem::path folder) {
  error_code linkError;
  for (int links = 0; links < 40 && filesystem::is_symlink(folder, linkError); ++links) {
    const auto target = filesystem::read_symlink(folder, linkError);
    if (linkError) break;
    folder = target.is_absolute() ? target : folder.parent_path() / target;
  }
  return folder;
}

}  // namespace

bool inventatoryRestoreWaits(const filesystem::path& dataDirectory, const filesystem::path& appSettingsPath) {
  try {
    const auto journalPath = restoreJournalPath(appSettingsPath);
    RestoreJournal journal;
    string ignored;
    return filesystem::exists(journalPath) && readRestoreJournal(journalPath, journal, ignored) &&
           equivalentPath(journal.destination, folderBehindLinks(dataDirectory));
  } catch (const exception&) {
    return false;
  }
}

bool recoverInventatoryRestore(const filesystem::path& dataDirectory, const filesystem::path& appSettingsPath,
                               string& error) {
  try {
  error.clear();
  const auto destinationDirectory = folderBehindLinks(dataDirectory);
  bool overlap = false;
  if (!pathsOverlap(destinationDirectory, appSettingsPath, overlap, error)) return false;
  if (overlap) {
    error = "Restore destination overlaps application settings";
    return false;
  }
  const auto journalPath = restoreJournalPath(appSettingsPath);
  error_code filesystemError;
  if (!filesystem::exists(journalPath, filesystemError)) {
    if (filesystemError) error = "Unable to inspect restore journal: " + filesystemError.message();
    return !filesystemError;
  }
  if (filesystemError) {
    error = "Unable to inspect restore journal: " + filesystemError.message();
    return false;
  }
  RestoreJournal journal;
  if (!readRestoreJournal(journalPath, journal, error)) return false;
  // The user opened another folder meanwhile. The restore waits until its own folder is opened again.
  if (!equivalentPath(journal.destination, destinationDirectory) &&
      equivalentPath(journal.settings, appSettingsPath) &&
      filesystem::exists(destinationDirectory / "inventory.db", filesystemError)) {
    return true;
  }
  if (!validateJournalOwnership(journal, destinationDirectory, appSettingsPath, error)) return false;
  bool oldDataExists = false;
  if (!inspectOwnedArtifact(journal.oldData, journal.destination, ".restore-old-data", true, false, oldDataExists,
                            error)) {
    return false;
  }
  if (!journal.destinationExisted && oldDataExists) {
    error = "Unexpected protected old-data artifact is present";
    return false;
  }
  bool settingsBackupExists = false;
  if (!inspectOwnedArtifact(journal.settingsBackup, journal.settings, ".restore-old", false, false,
                            settingsBackupExists, error)) {
    return false;
  }
  if (!journal.settingsExisted && settingsBackupExists) {
    error = "Unexpected settings backup is present";
    return false;
  }
  const TransferOps ops;
  if (journal.state == "prepared") {
    if (oldDataExists) {
      error = "Unexpected protected old-data artifact is present in prepared restore";
      return false;
    }
    if (!ops.removeAll(journal.staging, error) || !ops.removeAll(journal.settingsBackup, error) ||
        !ops.removeAll(journalPath, error)) {
      return openWithLeftovers(error);
    }
    return true;
  }
  if (journal.state == "protecting" && filesystem::exists(journal.destination) &&
      !filesystem::exists(journal.oldData)) {
    if (!ops.removeAll(journal.staging, error) || !ops.removeAll(journal.settingsBackup, error) ||
        !ops.removeAll(journalPath, error)) {
      return openWithLeftovers(error);
    }
    return true;
  }
  if (journal.state == "rolled_back") {
    if (!finishRollback(journal, ops, error)) return openWithLeftovers(error);
    error = "Interrupted restore was rolled back";
    return true;
  }
  if ((journal.state == "settings_activated" || journal.state == "cleanup_pending") &&
      !oldDataIsBack(journal, oldDataExists)) {
    if (journal.state == "settings_activated" && journal.settingsExisted && !settingsBackupExists) {
      error = "Restored data is active, but the settings backup is missing";
      return false;
    }
    takeBackInterruptedSave(journal.destination);
    string validationError;
    // The settings may name another folder by now: the user can come back to this one later.
    AppSettings settings;
    if (filesystem::exists(journal.destination) && validateWorkspaceData(journal.destination, validationError) &&
        loadAppSettings(journal.settings, settings)) {
        string cleanupError;
        if (journal.state == "settings_activated" && journal.destinationExisted && !oldDataExists) {
          error = "Restored data is active, but the protected old data is missing";
          return false;
        }
        if (filesystem::exists(journal.destination / "manifest.tsv") &&
            !ops.removeAll(journal.destination / "manifest.tsv", cleanupError)) {
          error = cleanupError;
          return false;
        }
        if (filesystem::exists(journal.destination / "settings.conf") &&
            !ops.removeAll(journal.destination / "settings.conf", cleanupError)) {
          error = cleanupError;
          return false;
        }
        if (journal.state == "settings_activated") {
          journal.state = "cleanup_pending";
          if (!writeRestoreJournal(journalPath, journal, ops, cleanupError)) {
            error = "Restored data is active, but cleanup could not be committed: " + cleanupError;
            return false;
          }
        }
        // The restored data is good. What could not be deleted yet is no reason to lock the user out.
        cleanupCommittedRestore(journal, ops, error);
        return true;
    } else if (validationError.empty()) {
      validationError = "Restored workspace data could not be validated";
    }
    const bool restoredExists = holdsDatabase(journal.destination);
    const auto restored = restoredExists ? lookAtDatabase(journal.destination) : DatabaseState::Damaged;
    error = validationError;
    if (restored == DatabaseState::Unknown) return false;
    if (journal.state == "cleanup_pending") {
      // From here on the old data may be half deleted, and the user may have worked in the restored data.
      if (restored == DatabaseState::Good) return true;
      const auto old = holdsDatabase(journal.oldData) ? lookAtDatabase(journal.oldData) : DatabaseState::Damaged;
      if (old == DatabaseState::Unknown) return false;
      if (old == DatabaseState::Damaged) {
        // Without a database the app would start empty, as if there had never been an inventory.
        if (!restoredExists) return false;
        // Nothing to go back to. The app finds the damage itself when it loads the database. The restore ends
        // here, or no backup could be restored any more. What is left of both folders stays.
        string leftoverError;
        if (!ops.removeAll(journal.settingsBackup, leftoverError) || !ops.removeAll(journalPath, leftoverError)) {
          error += ". " + leftoverError;
        }
        return true;
      }
    }
    // Activated data without valid settings is not committed: roll back, keep the error.
    string rollbackError;
    if (rollbackRestore(journal, ops, rollbackError)) {
      error = rollbackError.empty() ? validationError : rollbackError;
      return false;
    }
    error = validationError + "; rollback failed: " + rollbackError;
    return false;
  }

  const string interruptedState = journal.state;
  string rollbackError;
  if (rollbackRestore(journal, ops, rollbackError)) {
    error = rollbackError.empty() ? "Interrupted restore in state " + interruptedState + " was rolled back" : rollbackError;
    return true;
  }
  error = "Unable to roll back interrupted restore in state " + interruptedState + ": " + rollbackError;
  return false;
  } catch (const filesystem::filesystem_error& exception) {
    error = string("Restore recovery filesystem error: ") + exception.what();
    return false;
  } catch (const exception& exception) {
    error = string("Restore recovery error: ") + exception.what();
    return false;
  }
}

}  // namespace inventatory
