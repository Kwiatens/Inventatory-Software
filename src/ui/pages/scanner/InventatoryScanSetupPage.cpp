// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Simple pairing and status page for one Inventatory Scanner R1 device.

#include "App.h"
#include "core/text/AsciiText.h"

#include "platform/security/CredentialStore.h"
#include "platform/system/UpdateService.h"
#include "ui/shared/AppUiShared.h"

#include <algorithm>
#include <chrono>
#include <future>
#include <string>

namespace inventatory {

using namespace std;

namespace {

constexpr const char* kInventatoryScanTokenCredential = "inventatory-scanner-pairing-token";

}  // namespace

bool App::regenerateInventatoryScanToken() {
  const auto now = time(nullptr);
  if (settingsConfirmAction_ != "regenerate-token" || now > settingsConfirmUntil_) {
    settingsConfirmAction_ = "regenerate-token";
    const auto scans = outstandingScansText();
    settingsConfirmUntil_ = now + (scans.empty() ? 5 : 10);
    setMessage(scans.empty() ? "Regenerating invalidates the current token; activate again within 5 seconds to confirm"
                             : scans + ", or press again within 10 seconds to regenerate the token anyway",
               scans.empty() ? 5 : 10);
    return false;
  }
  settingsConfirmAction_.clear();
  settingsConfirmUntil_ = 0;
  return rotateInventatoryScanPairing(
      "Generated a new token, but it could not be stored securely; pair again after saving succeeds",
      "Generated a new pairing token; pair the scanner again");
}

bool App::clearInventatoryScanPairing() {
  if (trim(inventatoryScanConfig_.deviceId).empty() && !inventatoryScanConfig_.setupComplete) {
    setMessage("No paired device to clear", 2);
    return false;
  }

  const auto now = time(nullptr);
  if (settingsConfirmAction_ != "clear-device" || now > settingsConfirmUntil_) {
    settingsConfirmAction_ = "clear-device";
    const auto scans = outstandingScansText();
    settingsConfirmUntil_ = now + (scans.empty() ? 5 : 10);
    setMessage(scans.empty() ? "Clearing removes the paired device identity; activate again within 5 seconds to confirm"
                             : scans + ", or press again within 10 seconds to forget the R1 anyway",
               scans.empty() ? 5 : 10);
    return false;
  }
  settingsConfirmAction_.clear();
  settingsConfirmUntil_ = 0;
  return rotateInventatoryScanPairing("Cleared pairing, but the replacement token could not be stored securely",
                                      "Cleared paired device identity; pair the scanner again");
}

// Gives the scanner a new pairing token and forgets the paired device. If the configuration cannot
// be saved, the previous pairing is restored and the service runs as before.
bool App::rotateInventatoryScanPairing(const string& tokenNotStoredMessage, const string& doneMessage) {
  const auto rotatedToken = generateInventatoryScanToken();
  const auto previousConfig = inventatoryScanConfig_;
  const bool previousCredentialPending = scannerCredentialSavePending_;
  const bool previousConfigPending = scannerConfigSavePending_;
  const auto previousPersistenceError = persistenceError_;
  const bool serviceWasRunning = server_.running();
  mdnsService_.stop();
  server_.stop();
  inventatoryScanConfig_.token = rotatedToken;
  inventatoryScanConfig_.deviceId.clear();
  inventatoryScanConfig_.setupComplete = false;
  if (!saveScannerConfigChecked(true)) {
    inventatoryScanConfig_ = previousConfig;
    scannerCredentialSavePending_ = previousCredentialPending;
    scannerConfigSavePending_ = previousConfigPending;
    persistenceError_ = previousPersistenceError;
    if (serviceWasRunning) restartDeviceService();
    return false;
  }
  if (!holdDeviceScansForReview(inventoryPath_) || !saveScannerCredentialChecked(true)) {
    scannerCredentialSavePending_ = true;
    setMessage(tokenNotStoredMessage, 7);
    return false;
  }
  deviceLastSeen_ = 0;
  deviceFirmwareVersion_.clear();
  deviceRssi_ = 0;
  deviceQueueDepth_ = 0;
  scannerLink_.forgetQuickLabels();
  error_code replayError;
  filesystem::remove(inventatoryScanReplayStatePath(dataPath_), replayError);
  server_.setDeviceCredentials(inventatoryScanConfig_.deviceId, inventatoryScanConfig_.token,
                               inventatoryScanReplayStatePath(dataPath_));
  setMessage(doneMessage, 5);
  dirty_ = true;
  return true;
}

bool App::copyInventatoryScanToken() {
  const auto token = trim(inventatoryScanConfig_.token);
  if (token.empty()) {
    setMessage("No pairing token to copy", 2);
    return false;
  }

  if (!copyToClipboard(token)) {
    setMessage("Unable to copy the pairing token", 3);
    return false;
  }

  setMessage("Copied the pairing token to the clipboard", 3);
  return true;
}

void App::beginScanFirmwareCheck() {
  // Runs alongside the software update check; Settings > Updates shows progress.
  if (scanFirmwareFuture_.valid()) return;
  scanFirmwareChecked_ = false;
  scanFirmwareCheckFailed_ = false;
  scanFirmwareFuture_ = async(launch::async, [installed = deviceFirmwareVersion_] {
    return checkLatestScanFirmwareRelease(installed);
  });
  dirty_ = true;
}

void App::processScanFirmwareCheck() {
  if (!scanFirmwareFuture_.valid() || scanFirmwareFuture_.wait_for(chrono::seconds(0)) != future_status::ready) return;
  const auto result = scanFirmwareFuture_.get();
  scanFirmwareChecked_ = true;
  scanFirmwareCheckFailed_ = !result.completed;
  scanFirmwareLatestVersion_ = result.completed ? result.latestVersion : string();
  if (!result.completed) {
    setMessage("Could not reach the firmware release channel", 4);
  } else if (result.updateAvailable) {
    setMessage("Scan R1 firmware " + result.latestVersion + " is available", 6);
  }
  // Keep the newest release, so it can be offered to the scanner even while the scanner is current.
  // isVersionNewer compares against an empty version as not newer, so an empty copy is handled here.
  if (result.completed && (scanFirmware_.packageVersion().empty() ||
                           isVersionNewer(result.latestVersion, scanFirmware_.packageVersion()))) {
    beginScanFirmwareDownload(result.latestVersion);
  }
  dirty_ = true;
}

void App::beginScanFirmwareDownload(const string& tag) {
  // Nothing is downloaded until a trusted key exists, so no unusable package is kept.
  const auto keys = trustedScanFirmwareKeys();
  if (scanFirmwareDownloadFuture_.valid() || keys.empty()) return;
  const auto package = scanFirmwarePackagePath(dataPath_);
  const auto progress = make_shared<ScanFirmwareDownloadProgress>();
  scanFirmwareDownloadProgress_ = progress;
  scanFirmwareDownloadVersion_ = tag;
  scanFirmwareDownloadFuture_ = async(launch::async, [tag, package, keys, progress] {
    ScanFirmwareDownloadResult result;
    const auto partial = package.parent_path() / "firmware.ota.part";
    error_code folderError;
    filesystem::create_directories(package.parent_path(), folderError);
    const auto report = [progress](const string&, uint64_t downloaded, uint64_t total) {
      progress->downloaded.store(downloaded);
      progress->total.store(total);
      return true;
    };
    if (folderError || !downloadScanFirmwarePackage(tag, partial, report, result.error) ||
        !loadScanFirmwarePackage(partial, keys, result.package, result.error)) {
      if (folderError) result.error = "Scan R1 firmware folder could not be created";
      error_code removeError;
      filesystem::remove(partial, removeError);
      return result;
    }
    error_code renameError;
    filesystem::rename(partial, package, renameError);
    if (renameError) {
      result.error = "Scan R1 firmware package could not be kept";
      return result;
    }
    result.completed = true;
    return result;
  });
}

void App::processScanFirmwareDownload() {
  if (!scanFirmwareDownloadFuture_.valid() ||
      scanFirmwareDownloadFuture_.wait_for(chrono::seconds(0)) != future_status::ready) {
    return;
  }
  const auto result = scanFirmwareDownloadFuture_.get();
  if (result.completed) {
    scanFirmware_.setPackage(result.package);
    setMessage("Scan R1 firmware " + result.package.version + " is ready to offer", 6);
  } else if (!result.error.empty()) {
    setMessage(result.error, 6);
  }
  dirty_ = true;
}

void App::processScanFirmwareTransfer() {
  // The scanner reports each install state. Each new state gets one message, here on the UI thread.
  const auto status = scanFirmware_.lastStatus();
  if (status.state.empty()) {
    scanFirmwareSeenState_.clear();
    return;
  }
  if (status.state == scanFirmwareSeenState_) return;
  scanFirmwareSeenState_ = status.state;
  const auto text = scanFirmwareOutcomeText(status.state, scanFirmware_.packageVersion(), status.reason);
  if (text.empty()) return;
  const auto severity = status.state == "installed"  ? UiMessageSeverity::Success
                        : status.state == "declined" ? UiMessageSeverity::Warning
                                                     : UiMessageSeverity::Error;
  setMessage(text, 10, severity);
  dirty_ = true;
}

void App::prepareScanFirmwareCourier() {
  // The kept package is checked again on load, in case the trusted keys have changed since it was saved.
  if (scanFirmware_.packageVersion().empty()) {
    ScanFirmwarePackage kept;
    string error;
    if (loadScanFirmwarePackage(scanFirmwarePackagePath(dataPath_), trustedScanFirmwareKeys(), kept, error)) {
      scanFirmware_.setPackage(move(kept));
    }
  }
  server_.setFirmwareCourier(&scanFirmware_);
  // Check for a new Scan R1 release once per start, when a scanner is paired and daily checks are on.
  if (!scanFirmwareStartupCheckStarted_ && settings_.updateChecksEnabled && !inventatoryScanConfig_.token.empty()) {
    scanFirmwareStartupCheckStarted_ = true;
    beginScanFirmwareCheck();
  }
}

void App::loadScanFirmwareFile() {
  filesystem::path selectedPath;
  const auto result = openFirmwareFileDialog(selectedPath);
  choosePath(result, selectedPath, {PathKind::OpenFile, "Firmware file", "Firmware file selection cancelled",
                                    [this](const filesystem::path& path) { loadScanFirmwareFrom(path); }, {}});
}

void App::loadScanFirmwareFrom(const filesystem::path& selectedPath) {
  // A file from disk passes the same checks as a downloaded release before it is kept or offered.
  ScanFirmwarePackage package;
  string error;
  if (!loadScanFirmwarePackage(selectedPath, trustedScanFirmwareKeys(), package, error)) {
    setMessage("Firmware file refused: " + error, 6);
    return;
  }
  const auto kept = scanFirmwarePackagePath(dataPath_);
  error_code keepError;
  filesystem::create_directories(kept.parent_path(), keepError);
  if (!keepError) filesystem::copy_file(selectedPath, kept, filesystem::copy_options::overwrite_existing, keepError);
  if (keepError) {
    setMessage("Firmware file could not be kept", 6);
    return;
  }
  const auto version = package.version;
  scanFirmware_.setPackage(move(package));
  setMessage("Scan R1 firmware " + version + " loaded", 6);
  dirty_ = true;
}

void App::openInventatoryScanSetup() {
  bleProvisioning_.stopDiscovery();
  bleWifiSsid_.clear();
  bleWifiPassword_.assign(bleWifiPassword_.size(), '\0');
  bleWifiPassword_.clear();
  blePairingCode_.clear();
  bleSetupSelection_ = 0;
  bleSetupMessage_.clear();
  bleSetupOutcomeUncertain_ = false;
  scanSetupStep_ = ScanSetupStep::Introduction;
  inputBuffer_.clear();
  if (returnToOnboardingAfterScan_) {
    beginWizardTransition(Page::ScanSetup, onboardingStep_, scanSetupStep_, true);
  } else {
    changePage(Page::ScanSetup);
  }
  if (inputMode_ != InputMode::ExitConfirmation) setMessage("Scan R1 setup wizard started", 3);
}

void App::refreshBleSetupDiscovery() {
  bleProvisioning_.startDiscovery();
  bleSetupSelection_ = 0;
  bleSetupMessage_ = "Searching for nearby unconfigured Scan R1 devices";
  setMessage(bleSetupMessage_, 4);
  dirty_ = true;
}

bool App::provisionSelectedBleSetupDevice() {
  if (bleProvisionRunning()) {
    setMessage("Setup is already running", 3);
    return false;
  }
  const auto devices = bleProvisioning_.devices();
  if (devices.empty() || bleSetupSelection_ >= devices.size()) {
    setMessage("Select a nearby Scan R1 first", 4);
    return false;
  }
  if (trim(bleWifiSsid_).empty() || blePairingCode_.size() != 6) {
    setMessage("Enter the Wi-Fi name and the six-digit code shown on the R1", 5);
    return false;
  }
  if (const auto scans = outstandingScansText(); !scans.empty()) {
    const auto now = time(nullptr);
    if (settingsConfirmAction_ != "pair-with-scans" || now > settingsConfirmUntil_) {
      settingsConfirmAction_ = "pair-with-scans";
      settingsConfirmUntil_ = now + 10;
      setMessage(scans + ", or press again within 10 seconds to pair anyway", 10, UiMessageSeverity::Warning);
      return false;
    }
    settingsConfirmAction_.clear();
    settingsConfirmUntil_ = 0;
  }
  const auto candidateToken = generateInventatoryScanToken();
  BleProvisioningRequest request;
  request.address = devices[bleSetupSelection_].address;
  request.wifiSsid = trim(bleWifiSsid_);
  request.wifiPassword = bleWifiPassword_;
  request.deviceToken = candidateToken;
  request.pairingCode = blePairingCode_;
  const auto context = currentWorkspaceContext();
  if (context == nullptr) {
    setMessage("Scanner setup unavailable while the workspace is changing", 4);
    return false;
  }
  const auto generation = context->generation;
  bleProvisionFuture_ = std::async(std::launch::async, [ble = &bleProvisioning_, request = std::move(request), generation]() mutable {
    BleProvisionResult r;
    r.workspaceGeneration = generation;
    r.candidateToken = request.deviceToken;
    r.outcome = ble->provision(request, r.error);
    request.wifiPassword.assign(request.wifiPassword.size(), '\0');
    request.pairingCode.clear();
    return r;
  });
  bleSetupMessage_ = "Sending the setup to the Scan R1; this can take up to a minute";
  setMessage(bleSetupMessage_, 6);
  dirty_ = true;
  return true;
}

void App::finishBleProvisioning(BleProvisionResult result) {
  if (result.outcome == BleProvisioningOutcome::Failed) {
    setMessage(result.error.empty() ? "Bluetooth setup failed" : result.error, 5);
    dirty_ = true;
    result.candidateToken.assign(result.candidateToken.size(), '\0');
    result.candidateToken.clear();
    return;
  }
  inventatoryScanConfig_.token = result.candidateToken;
  inventatoryScanConfig_.deviceId.clear();
  // Persist the unpaired state first: if the final paired write fails, a restart
  // stays fail-closed even when the credential store already took the new token.
  inventatoryScanConfig_.setupComplete = false;
  const bool unpairedConfigSaved = saveScannerConfigChecked(false);
  const bool tokenSaved = unpairedConfigSaved && holdDeviceScansForReview(inventoryPath_) &&
                          saveScannerCredentialChecked(false);
  deviceQueueDepth_ = 0;
  bool configSaved = false;
  if (tokenSaved) {
    inventatoryScanConfig_.setupComplete = true;
    configSaved = saveScannerConfigChecked(false);
  }
  error_code replayError;
  filesystem::remove(inventatoryScanReplayStatePath(dataPath_), replayError);
  if (tokenSaved && !configSaved) {
    CredentialStore::eraseForWorkspace(dataPath_, kInventatoryScanTokenCredential);
    inventatoryScanConfig_.token.clear();
    inventatoryScanConfig_.deviceId.clear();
    inventatoryScanConfig_.setupComplete = false;
    scannerCredentialSavePending_ = false;
    saveScannerConfigChecked(false);
  }
  if (tokenSaved && configSaved) {
    server_.setDeviceCredentials({}, inventatoryScanConfig_.token,
                                 inventatoryScanReplayStatePath(dataPath_));
    restartDeviceService();
  } else {
    mdnsService_.stop();
    server_.stop();
  }
  bleWifiPassword_.assign(bleWifiPassword_.size(), '\0');
  bleWifiPassword_.clear();
  blePairingCode_.clear();
  bleSetupOutcomeUncertain_ = result.outcome == BleProvisioningOutcome::Indeterminate;
  bleSetupMessage_ = bleSetupOutcomeUncertain_
                         ? "Setup result was not confirmed; the token was retained so the R1 can recover if it accepted it"
                         : "Wi-Fi setup confirmed securely; waiting for the R1 to join the PC service";
  if (!tokenSaved || !configSaved) {
    bleSetupMessage_ = "Scanner setup was sent, but pairing data is not fully saved; press R to retry saving";
    setMessage(bleSetupMessage_, 7);
    dirty_ = true;
    result.candidateToken.assign(result.candidateToken.size(), '\0');
    result.candidateToken.clear();
    return;
  }
  setMessage(bleSetupMessage_, 6);
  if (page_ == Page::ScanSetup && scanSetupStep_ == ScanSetupStep::Confirm) {
    inputBuffer_.assign(inputBuffer_.size(), '\0');
    inputBuffer_.clear();
    if (returnToOnboardingAfterScan_) {
      beginWizardTransition(Page::ScanSetup, onboardingStep_, ScanSetupStep::Complete, true);
    } else {
      scanSetupStep_ = ScanSetupStep::Complete;
    }
  }
  dirty_ = true;
  result.candidateToken.assign(result.candidateToken.size(), '\0');
  result.candidateToken.clear();
}

void App::processBleProvisioning() {
  if (!bleProvisionFuture_.valid() || bleProvisionFuture_.wait_for(chrono::seconds(0)) != future_status::ready) return;
  auto result = bleProvisionFuture_.get();
  if (!workspaceIsCurrent(result.workspaceGeneration)) {
    result.candidateToken.assign(result.candidateToken.size(), '\0');
    result.candidateToken.clear();
    setMessage("Scanner setup finished for a different workspace; run the setup again", 7, UiMessageSeverity::Warning);
    dirty_ = true;
    return;
  }
  finishBleProvisioning(move(result));
}

void App::handleInventatoryScanSetupKey(const KeyEvent& key) {
  const auto cancel = [this] {
    bleProvisioning_.stopDiscovery();
    if (returnToOnboardingAfterScan_) {
      beginWizardTransition(Page::Onboarding, OnboardingStep::Complete, scanSetupStep_, false);
    } else {
      bleWifiSsid_.clear();
      bleWifiPassword_.assign(bleWifiPassword_.size(), '\0');
      bleWifiPassword_.clear();
      blePairingCode_.clear();
      inputBuffer_.clear();
      changePage(Page::Stock);
    }
  };

  if (key.type == KeyType::Escape) {
    cancel();
    return;
  }

  // R retries saving, as the setup result message promises; only on steps without typed text.
  if (key.type == KeyType::Character && key.ch == 'R' &&
      (scanSetupStep_ == ScanSetupStep::Confirm || scanSetupStep_ == ScanSetupStep::Complete) &&
      (scannerConfigSavePending_ || scannerCredentialSavePending_)) {
    retrySaveState();
    if (scanSetupStep_ == ScanSetupStep::Confirm && !scannerConfigSavePending_ && !scannerCredentialSavePending_) {
      // Pairing data is saved and the R1 is already provisioned; finish instead of re-sending.
      if (returnToOnboardingAfterScan_) {
        beginWizardTransition(Page::ScanSetup, onboardingStep_, ScanSetupStep::Complete, true);
      } else {
        scanSetupStep_ = ScanSetupStep::Complete;
      }
    }
    dirty_ = true;
    return;
  }

  if (scanSetupStep_ == ScanSetupStep::WifiName || scanSetupStep_ == ScanSetupStep::WifiPassword ||
      scanSetupStep_ == ScanSetupStep::PairingCode) {
    if (key.type == KeyType::Character) {
      appendKeyText(inputBuffer_, key);
      dirty_ = true;
      return;
    }
    if (key.type == KeyType::Backspace) {
      if (!inputBuffer_.empty()) eraseLastCharacter(inputBuffer_);
      dirty_ = true;
      return;
    }
  }

  if (scanSetupStep_ == ScanSetupStep::FindScanner) {
    const auto devices = bleProvisioning_.devices();
    if (key.type == KeyType::Up && bleSetupSelection_ > 0) {
      --bleSetupSelection_;
      dirty_ = true;
      return;
    }
    if (key.type == KeyType::Down && bleSetupSelection_ + 1 < devices.size()) {
      ++bleSetupSelection_;
      dirty_ = true;
      return;
    }
    if (key.type == KeyType::Character && asciiToLower(static_cast<unsigned char>(key.ch)) == 'r') {
      bleProvisioning_.stopDiscovery();
      refreshBleSetupDiscovery();
      return;
    }
  }

  if (key.type != KeyType::Enter) return;
  const auto advanceScanStep = [this](ScanSetupStep next) {
    // Clear the field so the previous step's text (maybe the Wi-Fi password) is not kept.
    inputBuffer_.assign(inputBuffer_.size(), '\0');
    inputBuffer_.clear();
    if (returnToOnboardingAfterScan_) {
      beginWizardTransition(Page::ScanSetup, onboardingStep_, next, true);
    } else {
      scanSetupStep_ = next;
      dirty_ = true;
    }
  };
  switch (scanSetupStep_) {
    case ScanSetupStep::Introduction:
      advanceScanStep(ScanSetupStep::WifiName);
      break;
    case ScanSetupStep::WifiName:
      bleWifiSsid_ = trim(inputBuffer_);
      if (bleWifiSsid_.empty()) {
        setMessage("Enter a Wi-Fi network name", 3);
        return;
      }
      advanceScanStep(ScanSetupStep::WifiPassword);
      break;
    case ScanSetupStep::WifiPassword:
      bleWifiPassword_ = inputBuffer_;
      advanceScanStep(ScanSetupStep::PairingCode);
      break;
    case ScanSetupStep::PairingCode:
      blePairingCode_ = trim(inputBuffer_);
      if (blePairingCode_.size() != 6 ||
          !all_of(blePairingCode_.begin(), blePairingCode_.end(), [](unsigned char ch) { return isdigit(ch) != 0; })) {
        setMessage("The R1 verification code must contain exactly six digits", 4);
        return;
      }
      advanceScanStep(ScanSetupStep::FindScanner);
      refreshBleSetupDiscovery();
      break;
    case ScanSetupStep::FindScanner:
      if (bleProvisioning_.devices().empty()) {
        setMessage("Wait for a nearby unconfigured Scan R1, then try again", 4);
        return;
      }
      advanceScanStep(ScanSetupStep::Confirm);
      break;
    case ScanSetupStep::Confirm:
      bleProvisioning_.stopDiscovery();
      provisionSelectedBleSetupDevice();
      break;
    case ScanSetupStep::Complete:
      cancel();
      return;
  }
  dirty_ = true;
}

}  // namespace inventatory
