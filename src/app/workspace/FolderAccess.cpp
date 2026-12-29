// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "app/workspace/FolderAccess.h"

#include <cerrno>
#include <cstdint>
#include <fstream>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace inventatory {

using namespace std;

namespace {

// Below this SQLite cannot even write its journal.
constexpr uintmax_t kFullDiskBytes = 256U * 1024U;

bool writable(const filesystem::path& path) {
#ifdef _WIN32
  // _waccess() only knows the read-only mark of a file, and says yes to every folder.
  error_code error;
  const DWORD access = filesystem::is_directory(path, error) ? FILE_ADD_FILE : FILE_WRITE_DATA;
  const HANDLE handle = CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    const auto reason = GetLastError();
    return reason != ERROR_ACCESS_DENIED && reason != ERROR_WRITE_PROTECT;
  }
  CloseHandle(handle);
  return true;
#else
  return access(path.c_str(), W_OK) == 0;
#endif
}

FolderTrouble troubleOf(const error_code& error) {
  return error == errc::permission_denied || error == errc::operation_not_permitted ? FolderTrouble::NoAccess
                                                                                    : FolderTrouble::Unreachable;
}

}  // namespace

FolderTrouble folderTrouble(const filesystem::path& dataDirectory) {
  // status() also sets the error when there is nothing at the path; the type tells the two apart.
  error_code error;
  const auto inventory = dataDirectory / "inventory.db";
  const auto file = filesystem::status(inventory, error);
  if (file.type() == filesystem::file_type::not_found) {
    const auto folder = filesystem::status(dataDirectory, error);
    if (folder.type() == filesystem::file_type::not_found) return FolderTrouble::Missing;
    if (error) return troubleOf(error);
    return FolderTrouble::NoInventory;
  }
  if (error) return troubleOf(error);
  errno = 0;
  if (!ifstream(inventory, ios::binary) && (errno == EACCES || errno == EPERM)) return FolderTrouble::NoAccess;
  return FolderTrouble::None;
}

string folderSaveProblem(const filesystem::path& dataDirectory) {
  error_code error;
  const auto inventory = dataDirectory / "inventory.db";
  if (filesystem::status(dataDirectory, error).type() == filesystem::file_type::not_found) {
    return "the folder is gone";
  }
  const auto space = filesystem::space(dataDirectory, error);
  if (!error && space.available < kFullDiskBytes) return "the disk is full";
  if (!writable(dataDirectory)) return "the folder is read-only";
  if (filesystem::exists(inventory, error) && !writable(inventory)) return "the inventory file is read-only";
  return {};
}

}  // namespace inventatory
