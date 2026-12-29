// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "core/storage/PrivateFiles.h"

#ifndef _WIN32
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <sys/xattr.h>
#include <vector>
#endif

namespace inventatory {

using namespace std;

#ifdef _WIN32

bool createPrivateDirectories(const filesystem::path& path, error_code& error) {
  return filesystem::create_directories(path, error);
}

bool createPrivateDirectory(const filesystem::path& path, error_code& error) {
  return filesystem::create_directory(path, error);
}

void createPrivateFile(const filesystem::path&) {}
void closeFolderToOthers(const filesystem::path&) {}
void copyAccess(const filesystem::path&, const filesystem::path&) {}

#else

namespace {

#ifdef __linux__
constexpr char kAccessList[] = "system.posix_acl_access";
constexpr char kListForNewFiles[] = "system.posix_acl_default";
#endif

// Access given to single users or further groups, with setfacl. The group's bits of the mode are then the
// most that anybody on the list gets, and not what the group has.
bool hasAccessList(const filesystem::path& path) {
#ifdef __linux__
  return getxattr(path.c_str(), kAccessList, nullptr, 0) > 0;
#else
  (void)path;
  return false;
#endif
}

// True if there is nothing to copy.
bool copyAccessLists(const filesystem::path& source, const filesystem::path& target) {
#ifdef __linux__
  for (const char* name : {kAccessList, kListForNewFiles}) {
    const ssize_t size = getxattr(source.c_str(), name, nullptr, 0);
    if (size <= 0) continue;
    vector<char> list(static_cast<size_t>(size));
    if (getxattr(source.c_str(), name, list.data(), list.size()) != size ||
        setxattr(target.c_str(), name, list.data(), list.size(), 0) != 0) {
      return false;
    }
  }
  return true;
#else
  (void)source;
  (void)target;
  return true;
#endif
}

}  // namespace

bool createPrivateDirectories(const filesystem::path& path, error_code& error) {
  error.clear();
  if (path.empty() || filesystem::is_directory(path, error)) {
    error.clear();
    return false;
  }
  const auto parent = path.parent_path();
  if (!parent.empty() && parent != path) {
    createPrivateDirectories(parent, error);
    if (error) return false;
  }
  // "folder/" and "folder/." name the parent that was just made.
  if (path.filename().empty() || path.filename() == ".") return false;
  return createPrivateDirectory(path, error);
}

bool createPrivateDirectory(const filesystem::path& path, error_code& error) {
  error.clear();
  if (mkdir(path.c_str(), 0700) == 0) return true;
  const int reason = errno;
  error_code ignored;
  if (reason != EEXIST || !filesystem::is_directory(path, ignored)) error.assign(reason, generic_category());
  return false;
}

void createPrivateFile(const filesystem::path& path) {
  const int descriptor = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (descriptor >= 0) close(descriptor);
}

void closeFolderToOthers(const filesystem::path& folder) {
  struct stat status{};
  if (lstat(folder.c_str(), &status) != 0 || !S_ISDIR(status.st_mode) || status.st_uid != geteuid()) return;
  const mode_t mode = status.st_mode & 07777;
  const mode_t closed = (mode & S_IWGRP) != 0 || hasAccessList(folder) ? mode & ~static_cast<mode_t>(S_IRWXO)
                                                                       : mode & ~static_cast<mode_t>(S_IRWXG | S_IRWXO);
  if (closed != mode) static_cast<void>(chmod(folder.c_str(), closed));
}

void copyAccess(const filesystem::path& source, const filesystem::path& target) {
  struct stat from{};
  struct stat to{};
  if (stat(source.c_str(), &from) != 0 || stat(target.c_str(), &to) != 0) return;
  // Always with the rights of the owner. What was copied from a CD is read-only, and nothing could be saved.
  const mode_t owner = S_ISDIR(from.st_mode) ? S_IRWXU : S_IRUSR | S_IWUSR;
  mode_t mode = (from.st_mode & 07777) | owner;
  // Without the right group or the access list, their rights would go to somebody else.
  if (from.st_gid != to.st_gid && chown(target.c_str(), static_cast<uid_t>(-1), from.st_gid) != 0) {
    mode &= ~static_cast<mode_t>(S_IRWXG | S_ISGID);
  } else if (!copyAccessLists(source, target)) {
    mode &= ~static_cast<mode_t>(S_IRWXG);
  }
  static_cast<void>(chmod(target.c_str(), mode));
}

#endif

}  // namespace inventatory
