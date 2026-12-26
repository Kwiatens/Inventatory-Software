// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "core/inventory/Inventory.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace inventatory {

struct AppSettings;

bool exportInventoryCsv(const InventoryStore& store, const std::filesystem::path& path, std::string& error);

// Test-only seams. Production callers pass nullptr; integrity checks are never delegated here.
struct InventoryTransferTestHooks {
  std::function<bool(const std::filesystem::path&, const std::filesystem::path&, std::string&)> copyFile;
  std::function<bool(const std::filesystem::path&, const std::filesystem::path&, std::string&)> renamePath;
  std::function<bool(const std::filesystem::path&, std::string&)> removeAll;
  std::function<bool(const std::filesystem::path&, const std::filesystem::path&, std::string&)> replaceFile;
  std::function<bool(const std::filesystem::path&, const AppSettings&, std::string&)> saveSettings;
  std::function<std::uintmax_t(const std::filesystem::path&)> availableBytes;
};

// Disk space for a backup or restore: the files copied, what must be free for all copies that
// exist at the same time plus a margin, and what is free in `folder`.
struct TransferSpace {
  std::filesystem::path folder;
  std::uintmax_t payload = 0;
  std::uintmax_t required = 0;
  std::uintmax_t available = 0;
  bool enough() const { return available >= required; }
};
// Above this the user confirms the size first. It was the former hard limit of a backup.
inline constexpr std::uintmax_t kLargeTransferBytes = 512U * 1024U * 1024U;

bool inventatoryBackupSpace(const std::filesystem::path& dataDirectory,
                            const std::filesystem::path& destinationDirectory, TransferSpace& space,
                            std::string& error, const InventoryTransferTestHooks* testHooks = nullptr);
// Covers the safety backup of the current workspace as well as the restored files.
bool inventatoryRestoreSpace(const std::filesystem::path& backupDirectory,
                             const std::filesystem::path& dataDirectory, TransferSpace& space,
                             std::string& error, const InventoryTransferTestHooks* testHooks = nullptr);
std::string transferSpaceError(const TransferSpace& space);

// Secrets are not included in the bundle; scanner pairing is re-established on restore.
bool createInventatoryBackup(const std::filesystem::path& dataDirectory,
                             const std::filesystem::path& appSettingsPath,
                             const std::filesystem::path& destinationDirectory,
                             const std::string& applicationVersion, std::string& error,
                             const InventoryTransferTestHooks* testHooks = nullptr);
bool validateInventatoryBackup(const std::filesystem::path& backupDirectory, std::string& error);
// How many parts are in it, or -1 if it cannot be read.
int inventatoryBackupParts(const std::filesystem::path& backupDirectory);
bool restoreInventatoryBackup(const std::filesystem::path& backupDirectory,
                             const std::filesystem::path& destinationDirectory,
                             const std::filesystem::path& appSettingsPath, std::string& error,
                             const InventoryTransferTestHooks* testHooks = nullptr,
                             // Set when false is returned after publishing the replacement and
                             // the outcome is unclear. Keep services stopped until reload.
                             bool* replacementWorkspaceActiveOnFailure = nullptr);

// True when a restore into this folder was cut off and recoverInventatoryRestore() has not finished it yet.
bool inventatoryRestoreWaits(const std::filesystem::path& dataDirectory,
                             const std::filesystem::path& appSettingsPath);

// Run at startup before loading the workspace: completes a committed restore or rolls back
// an interrupted one. The journal next to appSettingsPath holds no secrets. False means that the folder must
// not be opened. `error` may also hold a notice when it is true.
bool recoverInventatoryRestore(const std::filesystem::path& destinationDirectory,
                               const std::filesystem::path& appSettingsPath, std::string& error);

}  // namespace inventatory
