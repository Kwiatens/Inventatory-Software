// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <filesystem>
#include <string>

namespace inventatory {

enum class FolderTrouble {
  None,
  Missing,      // not there: moved, deleted, or on a drive that is not plugged in
  NoInventory,  // there, without an inventory in it. An unplugged drive often leaves its empty folder behind
  NoAccess,     // there, but this user may not read it
  Unreachable,  // the system cannot say. Never read it as Missing
};

// Whether the inventory in this folder can be opened, before anything in it is read.
FolderTrouble folderTrouble(const std::filesystem::path& dataDirectory);

// Why nothing can be saved in this folder, for a message ("the folder is read-only"). Empty if the folder
// is not the reason.
std::string folderSaveProblem(const std::filesystem::path& dataDirectory);

}  // namespace inventatory
