// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - Backup hashing and manifest serialization.

#include "core/transfer/InventoryTransferPrivate.h"

#include "core/settings/AppSettings.h"
#include "core/bom/BomProjectStore.h"
#include "core/storage/AtomicFile.h"
#include "core/storage/InventorySqlite.h"
#include "core/text/HexText.h"
#include "label_printer/core/LabelPrinter.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cctype>
#include <exception>
#include <fstream>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#else
#include <openssl/evp.h>
#endif

namespace inventatory {
using namespace std;
namespace inventory_transfer_detail {

bool sha256File(const filesystem::path& path, string& hash, string& error) {
#ifdef _WIN32
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  BCRYPT_HASH_HANDLE hashHandle = nullptr;
  vector<unsigned char> object;
  vector<unsigned char> digest;
  auto cleanup = [&] {
    if (hashHandle != nullptr) BCryptDestroyHash(hashHandle);
    if (algorithm != nullptr) BCryptCloseAlgorithmProvider(algorithm, 0);
  };
  if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
    error = "Unable to initialize SHA-256";
    return false;
  }
  DWORD objectLength = 0;
  DWORD hashLength = 0;
  DWORD propertyLength = 0;
  if (BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objectLength), sizeof(objectLength),
                        &propertyLength, 0) != 0 ||
      BCryptGetProperty(algorithm, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLength), sizeof(hashLength),
                        &propertyLength, 0) != 0 || hashLength == 0) {
    cleanup();
    error = "Unable to read SHA-256 properties";
    return false;
  }
  object.resize(objectLength);
  digest.resize(hashLength);
  if (BCryptCreateHash(algorithm, &hashHandle, object.data(), objectLength, nullptr, 0, 0) != 0) {
    cleanup();
    error = "Unable to initialize file hash";
    return false;
  }
  ifstream input(path, ios::binary);
  if (!input) {
    cleanup();
    error = "Unable to read " + path.u8string();
    return false;
  }
  array<unsigned char, 64 * 1024> buffer{};
  while (input) {
    input.read(reinterpret_cast<char*>(buffer.data()), static_cast<streamsize>(buffer.size()));
    const auto count = input.gcount();
    if (count > 0 && BCryptHashData(hashHandle, buffer.data(), static_cast<ULONG>(count), 0) != 0) {
      cleanup();
      error = "Unable to hash " + path.u8string();
      return false;
    }
  }
  if (!input.eof() || BCryptFinishHash(hashHandle, digest.data(), hashLength, 0) != 0) {
    cleanup();
    error = "Unable to finish hash for " + path.u8string();
    return false;
  }
  hash = hexText(digest.data(), digest.size());
  cleanup();
  return true;
#else
  ifstream input(path, ios::binary);
  if (!input) {
    error = "Unable to read " + path.u8string();
    return false;
  }
  const unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
  if (context == nullptr || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1) {
    error = "Unable to initialize SHA-256";
    return false;
  }
  array<unsigned char, 64 * 1024> buffer{};
  while (true) {
    input.read(reinterpret_cast<char*>(buffer.data()), static_cast<streamsize>(buffer.size()));
    const auto count = input.gcount();
    if (count > 0 && EVP_DigestUpdate(context.get(), buffer.data(), static_cast<size_t>(count)) != 1) {
      error = "Unable to hash " + path.u8string();
      return false;
    }
    if (input.eof()) break;
    if (!input) {
      error = "Unable to read " + path.u8string();
      return false;
    }
  }
  array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned int length = 0;
  if (EVP_DigestFinal_ex(context.get(), digest.data(), &length) != 1) {
    error = "Unable to finish hash for " + path.u8string();
    return false;
  }
  hash = hexText(digest.data(), length);
  return true;
#endif
}

bool containsLineBreakOrTab(const string& value) {
  return value.find_first_of("\t\r\n") != string::npos;
}

vector<string> splitManifestRow(string line) {
  if (!line.empty() && line.back() == '\r') line.pop_back();
  vector<string> fields;
  size_t start = 0;
  while (true) {
    const auto tab = line.find('\t', start);
    if (tab == string::npos) {
      fields.push_back(line.substr(start));
      return fields;
    }
    fields.push_back(line.substr(start, tab - start));
    start = tab + 1;
  }
}

bool supportedBackupName(const string& name) {
  return name == "inventory.db" || name == "activity.tsv" || name == "printer.conf" ||
         name == "quick_labels.conf" || name == "settings.conf";
}

bool parseManifestSize(const string& text, uintmax_t& value) {
  if (text.empty() || !all_of(text.begin(), text.end(), [](unsigned char ch) { return isdigit(ch) != 0; })) return false;
  try {
    size_t consumed = 0;
    const auto parsed = stoull(text, &consumed, 10);
    if (consumed != text.size() || parsed > (numeric_limits<uintmax_t>::max)()) return false;
    value = static_cast<uintmax_t>(parsed);
    return true;
  } catch (const exception&) {
    return false;
  }
}

bool writeManifest(const filesystem::path& destination, const string& applicationVersion,
                   const vector<BackupEntry>& entries, string& error) {
  if (applicationVersion.empty() || containsLineBreakOrTab(applicationVersion)) {
    error = "Backup application version is invalid";
    return false;
  }
  ofstream output(destination / "manifest.tsv", ios::binary | ios::trunc);
  if (!output) {
    error = "Unable to create backup manifest";
    return false;
  }
  output << "inventatory_backup_format\t1\n" << "application_version\t" << applicationVersion << "\n";
  for (const auto& entry : entries) {
    output << "file\t" << entry.name << '\t' << entry.size << '\t' << entry.hash << '\n';
  }
  output.flush();
  output.close();
  if (!output) {
    error = "Unable to finish backup manifest";
    return false;
  }
  string syncError;
  if (!syncFile(destination / "manifest.tsv", &syncError)) {
    error = "Unable to flush backup manifest: " + syncError;
    return false;
  }
  return true;
}

bool readManifest(const filesystem::path& backupDirectory, vector<BackupEntry>& entries, string& error) {
  error_code sizeError;
  const auto manifestSize = filesystem::file_size(backupDirectory / "manifest.tsv", sizeError);
  if (sizeError || manifestSize > kMaximumBackupManifestBytes) {
    error = "Backup manifest is missing or too large";
    return false;
  }
  ifstream input(backupDirectory / "manifest.tsv", ios::binary);
  if (!input) {
    error = "Backup manifest is missing";
    return false;
  }
  bool formatFound = false;
  bool applicationVersionFound = false;
  set<string> names;
  string line;
  while (getline(input, line)) {
    if (line.empty() || line.find('\0') != string::npos) {
      error = "Backup manifest contains an empty or invalid row";
      return false;
    }
    const auto fields = splitManifestRow(line);
    if (fields[0] == "inventatory_backup_format") {
      if (fields.size() != 2 || formatFound || fields[1] != "1") {
        error = "Backup manifest has an invalid or duplicate format row";
        return false;
      }
      formatFound = true;
    } else if (fields[0] == "application_version") {
      if (fields.size() != 2 || applicationVersionFound || fields[1].empty() ||
          containsLineBreakOrTab(fields[1])) {
        error = "Backup manifest has an invalid or duplicate application version row";
        return false;
      }
      applicationVersionFound = true;
    } else if (fields[0] == "file") {
      if (fields.size() != 4 || !supportedBackupName(fields[1]) ||
          fields[1].find_first_of("/\\") != string::npos || !names.insert(fields[1]).second ||
          !isSha256Text(fields[3])) {
        error = "Backup manifest contains an invalid or duplicate file row";
        return false;
      }
      BackupEntry entry;
      entry.name = fields[1];
      if (!parseManifestSize(fields[2], entry.size)) {
        error = "Backup manifest contains an invalid file size";
        return false;
      }
      entry.hash = fields[3];
      entries.push_back(move(entry));
    } else {
      error = "Backup manifest contains an unknown row";
      return false;
    }
  }
  if (!input.eof()) {
    error = "Unable to read backup manifest";
    return false;
  }
  if (!formatFound || !applicationVersionFound || entries.empty() || names.count("inventory.db") == 0 ||
      names.count("settings.conf") == 0) {
    error = "Backup manifest is incomplete";
    return false;
  }
  return true;
}

}  // namespace inventory_transfer_detail
}  // namespace inventatory
