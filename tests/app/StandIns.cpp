// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "app/StandIns.h"

#include "label_printer/core/LabelPrinter.h"
#include "label_printer/core/LabelPrinterPrivate.h"
#include "platform/web/Http.h"
#include "platform/scanner/MdnsService.h"
#include "platform/security/CredentialStore.h"
#include "platform/system/Console.h"
#include "platform/system/StartupRegistration.h"

#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {

// Printer jobs and price lookups run on threads that can outlive main(), so nothing here is ever deleted.
std::mutex& standInMutex() {
  static auto& instance = *new std::mutex;
  return instance;
}

auto& labels = *new std::vector<std::string>;
int storeRequests = 0;

}  // namespace

#ifndef _WIN32
// Takes the place of the function of the C library in this program. No test cuts the power, so none has to
// wait for the disk (DiskFaults.cpp does the same for the database).
extern "C" int fsync(int) { return 0; }
#endif

namespace inventatory_test {

Keyring& keyring() {
  static auto& instance = *new Keyring;
  return instance;
}

std::vector<std::string> printedLabels() {
  const std::lock_guard<std::mutex> lock(standInMutex());
  return labels;
}

Desktop& desktop() {
  static auto& instance = *new Desktop;
  return instance;
}

Web& web() {
  static auto& instance = *new Web;
  return instance;
}

int webRequests() {
  const std::lock_guard<std::mutex> lock(standInMutex());
  return storeRequests;
}

Bluetooth& bluetooth() {
  static auto& instance = *new Bluetooth;
  return instance;
}

void resetStandIns() {
  const std::lock_guard<std::mutex> lock(standInMutex());
  keyring() = {};
  labels.clear();
  desktop() = {};
  web() = {};
  storeRequests = 0;
  bluetooth() = {};
}

}  // namespace inventatory_test

namespace inventatory {

using inventatory_test::bluetooth;
using inventatory_test::desktop;
using inventatory_test::keyring;
using inventatory_test::web;

BleProvisioningService::BleProvisioningService() = default;
BleProvisioningService::~BleProvisioningService() = default;
void BleProvisioningService::startDiscovery() {}
void BleProvisioningService::stopDiscovery() {}
std::vector<BleSetupDevice> BleProvisioningService::devices() const { return bluetooth().nearby; }

BleProvisioningOutcome BleProvisioningService::provision(const BleProvisioningRequest& request, std::string&) const {
  bluetooth().received = request;
  return bluetooth().outcome;
}

MdnsService::~MdnsService() = default;
bool MdnsService::start(std::uint16_t, const std::string&) { return running_ = true; }
void MdnsService::stop() { running_ = false; }
bool MdnsService::running() const { return running_; }

CredentialLookup CredentialStore::lookup(const std::string& key) {
  const std::lock_guard<std::mutex> lock(standInMutex());
  if (keyring().missing) return {CredentialReadStatus::Unavailable, std::nullopt};
  const auto found = keyring().secrets.find(key);
  if (keyring().locked) {
    if (found != keyring().secrets.end()) ++keyring().questions;
    return {CredentialReadStatus::Unavailable, std::nullopt};
  }
  if (found == keyring().secrets.end()) return {CredentialReadStatus::NotFound, std::nullopt};
  return {CredentialReadStatus::Found, found->second};
}

std::optional<std::string> CredentialStore::read(const std::string& key) { return lookup(key).secret; }

bool CredentialStore::mayHold(const std::string& key) {
  const std::lock_guard<std::mutex> lock(standInMutex());
  return keyring().missing || keyring().secrets.count(key) != 0;
}

bool CredentialStore::write(const std::string& key, const std::string& secret) {
  if (secret.empty()) return erase(key);
  const std::lock_guard<std::mutex> lock(standInMutex());
  if (keyring().locked || keyring().missing) {
    ++keyring().refusedWrites;
    return false;
  }
  keyring().secrets[key] = secret;
  return true;
}

bool CredentialStore::erase(const std::string& key) {
  const std::lock_guard<std::mutex> lock(standInMutex());
  if (keyring().locked || keyring().missing) return false;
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
    const std::lock_guard<std::mutex> lock(standInMutex());
    std::vector<PrinterQueueInfo> queues;
    for (const auto& name : desktop().printers) {
      PrinterQueueInfo queue;
      queue.name = name;
      queues.push_back(queue);
    }
    return queues;
  }
  PrinterCheckResult probePrinter(const std::string&) const override { return {true, "Ready"}; }
  bool sendRawJob(const std::string&, const std::string&, const std::string& zpl, std::string*) const override {
    const std::lock_guard<std::mutex> lock(standInMutex());
    labels.push_back(zpl);
    return true;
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

namespace {

PathDialogResult pickPath(std::filesystem::path& selectedPath) {
  if (desktop().pick.empty()) return PathDialogResult::Unavailable;
  selectedPath = std::exchange(desktop().pick, {});
  return PathDialogResult::Chosen;
}

}  // namespace

PathDialogResult openCsvFileDialog(std::filesystem::path& selectedPath) { return pickPath(selectedPath); }
PathDialogResult openFirmwareFileDialog(std::filesystem::path& selectedPath) { return pickPath(selectedPath); }
PathDialogResult saveFileDialog(std::filesystem::path& selectedPath, const std::string&, const std::string&,
                                const std::string&) {
  return pickPath(selectedPath);
}
PathDialogResult openFolderDialog(std::filesystem::path& selectedPath, const std::string&) {
  return pickPath(selectedPath);
}

bool openUrl(const std::string& url) {
  desktop().openedPages.push_back(url);
  return true;
}
bool copyToClipboard(const std::string&) { return true; }
void setConsoleTitle(const std::string&) {}
void requestTerminalAttention() {}
void discardTypedInput() { desktop().typedBehindWindow.clear(); }
void waitForAcknowledgement(int) {}
void initializeConsoleWindow() {}
bool ensureTerminalAttached(int, char*[]) { return true; }
std::vector<std::string> privateLocalAddresses() { return {"127.0.0.1"}; }
bool controlModifierPressed() { return false; }

namespace web_api {

// The requests are plain ASCII, so a character is a byte.
std::wstring widen(const std::string& value) { return std::wstring(value.begin(), value.end()); }
std::string narrow(const std::wstring& value) {
  std::string text;
  for (const wchar_t character : value) text += static_cast<char>(character);
  return text;
}

bool requestHttp(const std::wstring&, const std::wstring& url, const std::wstring&, const std::string& body,
                 HttpResponse& response, std::string* error, const std::string&) {
  std::function<std::string(const std::string&, const std::string&)> answer;
  {
    const std::lock_guard<std::mutex> lock(standInMutex());
    answer = web().answer;
    ++storeRequests;
  }
  response = {};
  response.body = answer ? answer(narrow(url), body) : std::string();
  response.statusCode = 200;
  if (response.body.empty() && error != nullptr) *error = "No network";
  return !response.body.empty();
}

}  // namespace web_api

}  // namespace inventatory
