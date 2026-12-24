// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "app/StandIns.h"

#include "label_printer/core/LabelPrinter.h"
#include "label_printer/core/LabelPrinterPrivate.h"
#include "platform/security/CredentialStore.h"
#include "platform/system/StartupRegistration.h"

#include <filesystem>
#include <memory>
#include <mutex>

namespace {

// Printer jobs and price lookups run on threads of their own.
std::mutex& standInMutex() {
  static std::mutex instance;
  return instance;
}

}  // namespace

namespace inventatory_test {

Keyring& keyring() {
  static Keyring instance;
  return instance;
}

Printer& printer() {
  static Printer instance;
  return instance;
}

void resetStandIns() {
  const std::lock_guard<std::mutex> lock(standInMutex());
  keyring() = {};
  printer() = {};
}

}  // namespace inventatory_test

namespace inventatory {

using inventatory_test::keyring;
using inventatory_test::printer;

CredentialLookup CredentialStore::lookup(const std::string& key) {
  const std::lock_guard<std::mutex> lock(standInMutex());
  if (keyring().locked) return {CredentialReadStatus::Unavailable, std::nullopt};
  const auto found = keyring().secrets.find(key);
  if (found == keyring().secrets.end()) return {CredentialReadStatus::NotFound, std::nullopt};
  return {CredentialReadStatus::Found, found->second};
}

std::optional<std::string> CredentialStore::read(const std::string& key) { return lookup(key).secret; }

bool CredentialStore::write(const std::string& key, const std::string& secret) {
  if (secret.empty()) return erase(key);
  const std::lock_guard<std::mutex> lock(standInMutex());
  if (keyring().locked) return false;
  keyring().secrets[key] = secret;
  return true;
}

bool CredentialStore::erase(const std::string& key) {
  const std::lock_guard<std::mutex> lock(standInMutex());
  if (keyring().locked) return false;
  keyring().secrets.erase(key);
  return true;
}

std::string CredentialStore::workspaceScopedKey(const std::filesystem::path& workspaceDirectory,
                                                const std::string& key) {
  return key + "@" + std::filesystem::weakly_canonical(workspaceDirectory).u8string();
}

CredentialLookup CredentialStore::lookupForWorkspace(const std::filesystem::path& workspaceDirectory,
                                                     const std::string& key) {
  return lookup(workspaceScopedKey(workspaceDirectory, key));
}

std::optional<std::string> CredentialStore::readForWorkspace(const std::filesystem::path& workspaceDirectory,
                                                             const std::string& key) {
  return read(workspaceScopedKey(workspaceDirectory, key));
}

bool CredentialStore::writeForWorkspace(const std::filesystem::path& workspaceDirectory, const std::string& key,
                                        const std::string& secret) {
  return write(workspaceScopedKey(workspaceDirectory, key), secret);
}

bool CredentialStore::eraseForWorkspace(const std::filesystem::path& workspaceDirectory, const std::string& key) {
  return erase(workspaceScopedKey(workspaceDirectory, key));
}

namespace {

class StandInPrinter final : public PrinterBackend {
 public:
  std::vector<PrinterQueueInfo> enumeratePrinters() const override {
    PrinterQueueInfo queue;
    queue.name = inventatory_test::kTestPrinterName;
    return {queue};
  }
  PrinterCheckResult probePrinter(const std::string&) const override { return {true, "Ready"}; }
  bool sendRawJob(const std::string&, const std::string&, const std::string& zpl, std::string* error) const override {
    const std::lock_guard<std::mutex> lock(standInMutex());
    printer().jobs.push_back(zpl);
    if (printer().jammed && error != nullptr) *error = "Out of paper";
    return !printer().jammed;
  }
};

}  // namespace

std::unique_ptr<PrinterBackend> createPlatformPrinterBackend() { return std::make_unique<StandInPrinter>(); }

std::wstring buildBackgroundStartupLauncherPath(const std::wstring&) { return {}; }
std::wstring buildBackgroundStartupCommand(const std::wstring&) { return {}; }
std::wstring buildDesktopShortcutPath(const std::wstring&) { return {}; }
bool createDesktopShortcut(std::string&) { return true; }
bool setBackgroundStartupEnabled(bool, std::string&) { return true; }
#ifndef _WIN32
bool startBackgroundServiceUnit(std::string&) { return true; }
#endif

}  // namespace inventatory
