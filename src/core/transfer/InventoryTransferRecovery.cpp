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

// What a rollback leaves for the end: the settings and the data of the user are back.
bool finishRollback(RestoreJournal journal, const TransferOps& ops, string& error) {
  string ignored;
  journal.state = "rolled_back";
  const auto journalPath = restoreJournalPath(journal.settings);
  // On a full disk this fails, and the folders alone still tell how far the rollback got.
  writeRestoreJournal(journalPath, journal, ops, ignored);
  // The staging folder goes after the settings backup: while it is there, oldDataIsBack() is true.
  return ops.removeAll(journal.settingsBackup, error) && ops.removeAll(journal.staging, error) &&
         ops.removeAll(journalPath, error);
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
  if (!finishRollback(journal, ops, stepError)) {
    error = stepError;
    return false;
  }
  return true;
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
  if (!readRestoreJournal(journalPath, journal, error) ||
      !validateJournalOwnership(journal, destinationDirectory, appSettingsPath, error)) {
    return false;
  }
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
    string cleanupError;
    if (oldDataExists) {
      error = "Unexpected protected old-data artifact is present in prepared restore";
      return false;
    }
    if (!ops.removeAll(journal.staging, cleanupError) || !ops.removeAll(journal.settingsBackup, cleanupError) ||
        !ops.removeAll(journalPath, cleanupError)) {
      error = cleanupError;
      return false;
    }
    return true;
  }
  if (journal.state == "protecting" && filesystem::exists(journal.destination) &&
      !filesystem::exists(journal.oldData)) {
    string cleanupError;
    if (!ops.removeAll(journal.staging, cleanupError) || !ops.removeAll(journal.settingsBackup, cleanupError) ||
        !ops.removeAll(journalPath, cleanupError)) {
      error = cleanupError;
      return false;
    }
    return true;
  }
  if (journal.state == "rolled_back") {
    if (!finishRollback(journal, ops, error)) return false;
    error = "Interrupted restore was rolled back";
    return true;
  }
  if ((journal.state == "settings_activated" || journal.state == "cleanup_pending") &&
      !oldDataIsBack(journal, oldDataExists)) {
    if (journal.state == "settings_activated" && journal.settingsExisted && !settingsBackupExists) {
      error = "Restored data is active, but the settings backup is missing";
      return false;
    }
    string validationError;
    if (filesystem::exists(journal.destination) && validateWorkspaceData(journal.destination, validationError) &&
        validateWorkspaceSettings(journal.settings, journal.destination, validationError)) {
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
        return cleanupCommittedRestore(journal, ops, error);
    } else if (validationError.empty()) {
      validationError = "Restored workspace data could not be validated";
    }
    // Activated data without valid settings is not committed: roll back, keep the error.
    string rollbackError;
    if (rollbackRestore(journal, ops, rollbackError)) {
      error = validationError.empty() ? "Interrupted restore was rolled back" : validationError;
      return false;
    }
    error = validationError + "; rollback failed: " + rollbackError;
    return false;
  }

  const string interruptedState = journal.state;
  string rollbackError;
  if (rollbackRestore(journal, ops, rollbackError)) {
    error = "Interrupted restore in state " + interruptedState + " was rolled back";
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
