// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Disk space needed by a backup or restore, checked before anything is written.

#include "core/transfer/InventoryTransferPrivate.h"

#include "core/text/ByteText.h"

#include <limits>
#include <system_error>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace inventatory {
using namespace std;
using namespace inventory_transfer_detail;

namespace {

const char* const kPayloadNames[] = {"inventory.db", "activity.tsv", "printer.conf", "quick_labels.conf",
                                     "settings.conf"};

uintmax_t added(uintmax_t first, uintmax_t second) {
  return first > numeric_limits<uintmax_t>::max() - second ? numeric_limits<uintmax_t>::max() : first + second;
}

// The database can grow between this check and the copy, and the manifest, settings and
// filesystem blocks take room too.
uintmax_t withMargin(uintmax_t payload) { return added(payload, added(payload / 10U, 8U * 1024U * 1024U)); }

// Total size of the files a bundle of this folder holds. A missing optional file adds nothing;
// whether the folder is valid is checked elsewhere.
bool payloadSize(const filesystem::path& directory, uintmax_t& total, string& error) {
  total = 0;
  for (const auto* name : kPayloadNames) {
    error_code sizeError;
    const auto size = filesystem::file_size(directory / name, sizeError);
    if (!sizeError) {
      total = added(total, size);
    } else if (sizeError != errc::no_such_file_or_directory) {
      error = string("the size can't be read of ") + name + ": " + sizeError.message();
      return false;
    }
  }
  return true;
}

bool freeSpace(const filesystem::path& target, const InventoryTransferTestHooks* hooks, TransferSpace& space,
               string& error) {
  // The target may not exist yet. Its nearest existing parent is on the filesystem that receives it.
  error_code pathError;
  auto folder = filesystem::absolute(target, pathError);
  if (pathError) {
    error = "this can't be read: " + target.u8string() + ", " + pathError.message();
    return false;
  }
  while (!filesystem::is_directory(folder, pathError) && folder != folder.parent_path()) folder = folder.parent_path();
  space.folder = folder;
  if (hooks != nullptr && hooks->availableBytes) {
    space.available = hooks->availableBytes(folder);
    return true;
  }
  const auto info = filesystem::space(folder, pathError);
  if (pathError) {
    error = "Inventatory can't see how much space is left in " + folder.u8string() + ": " + pathError.message();
    return false;
  }
  space.available = info.available;
  return true;
}

bool sameFilesystem(const filesystem::path& first, const filesystem::path& second) {
#ifdef _WIN32
  // Only a symlinked data folder splits the two, and that is not followed on Windows.
  return first.root_name() == second.root_name();
#else
  struct stat firstInfo {};
  struct stat secondInfo {};
  return stat(first.c_str(), &firstInfo) == 0 && stat(second.c_str(), &secondInfo) == 0 &&
         firstInfo.st_dev == secondInfo.st_dev;
#endif
}

}  // namespace

string transferSpaceError(const TransferSpace& space) {
  return "there isn't enough space in " + space.folder.u8string() + ": " + formatBytes(space.required) + " needed, " +
         formatBytes(space.available) + " free";
}

bool inventatoryBackupSpace(const filesystem::path& dataDirectory, const filesystem::path& destinationDirectory,
                            TransferSpace& space, string& error, const InventoryTransferTestHooks* testHooks) {
  space = {};
  if (!payloadSize(dataDirectory, space.payload, error)) return false;
  space.required = withMargin(space.payload);
  return freeSpace(destinationDirectory, testHooks, space, error);
}

bool inventatoryRestoreSpace(const filesystem::path& backupDirectory, const filesystem::path& dataDirectory,
                             TransferSpace& space, string& error, const InventoryTransferTestHooks* testHooks) {
  // Both copies exist at once: the safety backup beside the data folder and the staged bundle
  // beside its real location.
  TransferSpace safety;
  if (!inventatoryBackupSpace(dataDirectory, dataDirectory.parent_path(), safety, error, testHooks)) return false;
  error_code pathError;
  auto realData = filesystem::weakly_canonical(dataDirectory, pathError);
  if (pathError) realData = dataDirectory;
  space = {};
  if (!payloadSize(backupDirectory, space.payload, error)) return false;
  space.required = withMargin(space.payload);
  if (!freeSpace(realData.parent_path(), testHooks, space, error)) return false;
  if (sameFilesystem(safety.folder, space.folder)) {
    space.payload = added(space.payload, safety.payload);
    space.required = added(space.required, safety.required);
  } else if (!safety.enough()) {
    space = std::move(safety);
  }
  return true;
}

}  // namespace inventatory
