// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Keeps the files of this app to the user who owns them. They hold the stock, prices and the account ids of
// the stores, and on Linux other users of the computer may read a new file unless told otherwise. On Windows
// these functions only create: a user's folders there are closed to other users already.
#pragma once

#include <filesystem>
#include <system_error>

namespace inventatory {

// Like filesystem::create_directories, but only the owner gets into the folders it makes.
bool createPrivateDirectories(const std::filesystem::path& path, std::error_code& error);

// Like filesystem::create_directory: false without an error when something with this name is there already.
bool createPrivateDirectory(const std::filesystem::path& path, std::error_code& error);

// Makes an empty file that only the owner can read, so that whoever opens it next writes into that one. A
// file that is there already stays as it is. SQLite gives its journal files the access of the database.
void createPrivateFile(const std::filesystem::path& path);

// Closes a folder of older versions, which made it readable for everyone. A folder whose group may write, or
// with an access list, is shared on purpose, so these people keep their access. One behind a link belongs to the user's own arrangement.
void closeFolderToOthers(const std::filesystem::path& folder);

// Gives `target` the group and the access of `source`, for a file or folder that takes its place. The owner
// can always write to it.
void copyAccess(const std::filesystem::path& source, const std::filesystem::path& target);

}  // namespace inventatory
