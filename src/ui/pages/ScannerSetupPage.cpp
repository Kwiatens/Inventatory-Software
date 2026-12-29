// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "core/text/AsciiText.h"

#include "core/storage/PrivateFiles.h"
#include "core/text/SecretText.h"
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
  if (!saidYes("regenerate-token")) return false;
  return rotateInventatoryScanPairing(
      "There is a new token, but it isn't saved yet. Press R, then pair the scanner again",
      "There is a new token now. Pair the scanner again");
}

bool App::clearInventatoryScanPairing() {
  if (trim(inventatoryScanConfig_.deviceId).empty() && !inventatoryScanConfig_.setupComplete) {
    setMessage("No scanner is paired", 2);
    return false;
  }
  if (!saidYes("clear-device")) return false;
  return rotateInventatoryScanPairing("The scanner is forgotten, but that isn't saved yet. Press R to try again",
                                      "The scanner is forgotten");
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
  // What the old scanner sent just before is not from the next one: a contact without a paired device pairs.
  scannerLink_.dropContacts();
  inventatoryScanConfig_.token = rotatedToken;
  inventatoryScanConfig_.deviceId.clear();
  inventatoryScanConfig_.setupComplete = false;
  scannerPairingUnsaved_ = false;
  if (!saveScannerConfigChecked(true)) {
    inventatoryScanConfig_ = previousConfig;
    scannerCredentialSavePending_ = previousCredentialPending;
    scannerConfigSavePending_ = previousConfigPending;
    persistenceError_ = previousPersistenceError;
    if (serviceWasRunning) restartDeviceService();
    return false;
  }
  scannerKeyringLocked_ = keyringRefused_ = false;
  if (!holdDeviceScansForReview(inventoryPath_) || !saveScannerCredentialChecked(true)) {
    scannerCredentialSavePending_ = true;
    setMessage(tokenNotStoredMessage, 7);
    return false;
  }
  deviceLastSeen_ = 0;
  deviceFirmwareVersion_.clear();
  deviceRssi_ = 0;
  deviceQueueDepth_ = 0;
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
    setMessage("There is no token to copy", 2);
    return false;
  }

  if (!copyToClipboard(token)) {
    setMessage("Couldn't copy the token", 3);
    return false;
  }

  setMessage("Copied the token", 3);
  return true;
}

void App::beginScanFirmwareCheck() {
  // Runs alongside the software update check; Settings > Updates shows progress.
  if (scanFirmwareFuture_.valid()) return;
  scanFirmwareFuture_ = async(launch::async, [installed = deviceFirmwareVersion_] {
    return checkLatestScanFirmwareRelease(installed);
  });
  dirty_ = true;
}

void App::processScanFirmwareCheck() {
  if (!scanFirmwareFuture_.valid() || scanFirmwareFuture_.wait_for(chrono::seconds(0)) != future_status::ready) return;
  const auto result = scanFirmwareFuture_.get();
  scanFirmwareLatestVersion_ = result.completed ? result.latestVersion : string();
  if (!result.completed) {
    if (updateCheckAsked_) setMessage("Couldn't look for scanner updates. Are you online?", 4);
  } else if (result.updateAvailable) {
    setMessage("Version " + result.latestVersion + " is out for the scanner", 6);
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
    createPrivateDirectories(package.parent_path(), folderError);
    const auto report = [progress](const string&, uint64_t downloaded, uint64_t total) {
      progress->downloaded.store(downloaded);
      progress->total.store(total);
      return true;
    };
    if (folderError || !downloadScanFirmwarePackage(tag, partial, report, result.error) ||
        !loadScanFirmwarePackage(partial, keys, result.package, result.error)) {
      if (folderError) result.error = "There is no room for the scanner update. Its folder couldn't be made";
      error_code removeError;
      filesystem::remove(partial, removeError);
      return result;
    }
    error_code renameError;
    filesystem::rename(partial, package, renameError);
    if (renameError) {
      result.error = "The scanner update couldn't be saved";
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
    setMessage("Version " + result.package.version + " is ready for the scanner", 6);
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
}

void App::loadScanFirmwareFile() {
  filesystem::path selectedPath;
  const auto result = openFirmwareFileDialog(selectedPath);
  choosePath(result, selectedPath,
             {PathKind::OpenFile,
              "Firmware file",
              "Firmware file selection cancelled",
              [this](const filesystem::path& path) { loadScanFirmwareFrom(path); },
              {}});
}

void App::loadScanFirmwareFrom(const filesystem::path& selectedPath) {
  // A file from disk passes the same checks as a downloaded release before it is kept or offered.
  ScanFirmwarePackage package;
  string error;
  if (!loadScanFirmwarePackage(selectedPath, trustedScanFirmwareKeys(), package, error)) {
    setMessage("This file can't go on the scanner: " + error, 6);
    return;
  }
  const auto kept = scanFirmwarePackagePath(dataPath_);
  error_code keepError;
  createPrivateDirectories(kept.parent_path(), keepError);
  if (!keepError) filesystem::copy_file(selectedPath, kept, filesystem::copy_options::overwrite_existing, keepError);
  if (keepError) {
    setMessage("The scanner update couldn't be saved", 6);
    return;
  }
  const auto version = package.version;
  scanFirmware_.setPackage(move(package));
  setMessage("Version " + version + " is ready for the scanner", 6);
  dirty_ = true;
}

void App::openInventatoryScanSetup() {
  // Its answer would look like the answer to the new one.
  if (bleProvisionRunning()) {
    setMessage("The scanner is still being set up, try again in a moment", 5, UiMessageSeverity::Warning);
    return;
  }
  bleProvisioning_.stopDiscovery();
  bleWifiSsid_.clear();
  wipeSecret(bleWifiPassword_);
  blePairingCode_.clear();
  bleSetupSelection_ = 0;
  bleSetupMessage_.clear();
  bleSetupOutcomeUncertain_ = false;
  question_.clear();
  scanSetupStep_ = ScanSetupStep::Introduction;
  inputBuffer_.clear();
  changePage(Page::ScanSetup);
}

void App::refreshBleSetupDiscovery() {
  bleProvisioning_.startDiscovery();
  bleSetupSelection_ = 0;
  dirty_ = true;
}

bool App::provisionSelectedBleSetupDevice() {
  if (bleProvisionRunning()) {
    setMessage("The setup is already running", 3);
    return false;
  }
  const auto devices = bleProvisioning_.devices();
  if (devices.empty() || bleSetupSelection_ >= devices.size()) {
    setMessage("Choose your scanner first", 4);
    return false;
  }
  if (trim(bleWifiSsid_).empty() || blePairingCode_.size() != 6) {
    setMessage("Type the Wi-Fi name and the six digits on the scanner's screen", 5);
    return false;
  }
  if (!outstandingScansText().empty() && !saidYes("pair-with-scans")) return false;
  const auto candidateToken = generateInventatoryScanToken();
  BleProvisioningRequest request;
  request.address = devices[bleSetupSelection_].address;
  request.wifiSsid = trim(bleWifiSsid_);
  request.wifiPassword = bleWifiPassword_;
  request.deviceToken = candidateToken;
  request.pairingCode = blePairingCode_;
  const auto context = currentWorkspaceContext();
  if (context == nullptr) {
    setMessage("Your inventory is just being opened. Try again in a moment", 4);
    return false;
  }
  const auto generation = context->generation;
  bleSetupMessage_.clear();
  bleProvisionFuture_ = std::async(std::launch::async,
                                   [ble = &bleProvisioning_, request = std::move(request), generation]() mutable {
                                     BleProvisionResult r;
                                     r.workspaceGeneration = generation;
                                     r.candidateToken = request.deviceToken;
                                     r.outcome = ble->provision(request, r.error);
                                     wipeSecret(request.wifiPassword);
                                     request.pairingCode.clear();
                                     return r;
                                   });
  dirty_ = true;
  return true;
}

// Saves the token that an R1 has just been given. Until all of it is stored the workspace counts as not
// paired, also after a restart. R tries again.
bool App::saveScannerPairing() {
  scannerPairingUnsaved_ = true;
  scannerKeyringLocked_ = keyringRefused_ = false;
  inventatoryScanConfig_.setupComplete = false;
  if (!saveScannerConfigChecked(false)) return false;
  if (!holdDeviceScansForReview(inventoryPath_)) {
    persistenceError_ = "Your inventory isn't saved yet";
    return false;
  }
  if (!saveScannerCredentialChecked(false)) return false;
  inventatoryScanConfig_.setupComplete = true;
  if (!saveScannerConfigChecked(false)) {
    inventatoryScanConfig_.setupComplete = false;
    return false;
  }
  scannerPairingUnsaved_ = false;
  return true;
}

void App::finishBleProvisioning(BleProvisionResult result) {
  if (result.outcome == BleProvisioningOutcome::Failed) {
    bleSetupMessage_ = result.error.empty() ? "The scanner couldn't be set up over Bluetooth" : result.error;
    if (page_ != Page::ScanSetup) setMessage(bleSetupMessage_, 7, UiMessageSeverity::Warning);
    dirty_ = true;
    wipeSecret(result.candidateToken);
    return;
  }
  // The old scanner may still be talking to the service with the old token.
  mdnsService_.stop();
  server_.stop();
  scannerLink_.dropContacts();
  inventatoryScanConfig_.token = result.candidateToken;
  inventatoryScanConfig_.deviceId.clear();
  deviceQueueDepth_ = 0;
  error_code replayError;
  filesystem::remove(inventatoryScanReplayStatePath(dataPath_), replayError);
  const bool pairingSaved = saveScannerPairing();
  if (pairingSaved) {
    server_.setDeviceCredentials({}, inventatoryScanConfig_.token, inventatoryScanReplayStatePath(dataPath_));
    restartDeviceService();
    // Not from the first setup, where the user has not seen yet that this can be turned off.
    if (settings_.updateChecksEnabled && !returnToOnboardingAfterScan_) beginScanFirmwareCheck();
  }
  wipeSecret(bleWifiPassword_);
  blePairingCode_.clear();
  bleSetupOutcomeUncertain_ = result.outcome == BleProvisioningOutcome::Indeterminate;
  bleSetupMessage_ = bleSetupOutcomeUncertain_
                         ? "The scanner didn't say if it worked. If it isn't online in a minute, start again"
                         : "The scanner has your Wi-Fi now and is connecting";
  if (!pairingSaved) {
    bleSetupMessage_ = "The scanner is set up, but this computer couldn't save it yet. Press R to try again";
    setMessage(bleSetupMessage_, 7);
    dirty_ = true;
    wipeSecret(result.candidateToken);
    return;
  }
  setMessage(bleSetupMessage_, 6);
  if (page_ == Page::ScanSetup && scanSetupStep_ == ScanSetupStep::Confirm) {
    wipeSecret(inputBuffer_);
    scanSetupStep_ = ScanSetupStep::Complete;
  }
  dirty_ = true;
  wipeSecret(result.candidateToken);
}

void App::processBleProvisioning() {
  if (!bleProvisionFuture_.valid() || bleProvisionFuture_.wait_for(chrono::seconds(0)) != future_status::ready) return;
  auto result = bleProvisionFuture_.get();
  if (!workspaceIsCurrent(result.workspaceGeneration)) {
    wipeSecret(result.candidateToken);
    setMessage("You opened another inventory during the setup. Set up the scanner again", 7,
               UiMessageSeverity::Warning);
    dirty_ = true;
    return;
  }
  finishBleProvisioning(move(result));
}

void App::handleInventatoryScanSetupKey(const KeyEvent& key) {
  if (key.type == KeyType::Escape) {
    const bool asked = question_ == "pair-with-scans";
    question_.clear();
    if (!asked) leaveScanSetup();
    dirty_ = true;
    return;
  }
  if (retryScanSetupSave(key) || typeScanSetupAnswer(key) || handleFindScannerKey(key)) return;

  const char letter = key.type == KeyType::Character
                          ? static_cast<char>(asciiToLower(static_cast<unsigned char>(key.ch)))
                          : '\0';
  if (question_ == "pair-with-scans") {
    if (letter == 'y') answerYes([this] { provisionSelectedBleSetupDevice(); });
    if (letter == 'x') question_.clear();
    dirty_ = true;
    return;
  }
  if (scanSetupStep_ == ScanSetupStep::Confirm && !bleProvisionRunning() && letter == 'e') {
    bleProvisioning_.stopDiscovery();
    bleSetupMessage_.clear();
    openScanSetupStep(ScanSetupStep::WifiName);
    return;
  }
  if (key.type == KeyType::Enter) finishScanSetupStep();
}

void App::leaveScanSetup() {
  bleProvisioning_.stopDiscovery();
  // changePage() forgets the Wi-Fi password.
  if (returnToOnboardingAfterScan_) {
    returnToOnboardingAfterScan_ = false;
    finishOnboarding();
  } else {
    changePage(Page::Settings);
    openSettingRow("scanner");
  }
}

// R saves again, as the message after a failed save says. Only on steps without a text field, which would need the letter.
bool App::retryScanSetupSave(const KeyEvent& key) {
  if (key.type != KeyType::Character || key.ch != 'R') return false;
  if (scanSetupStep_ != ScanSetupStep::Confirm && scanSetupStep_ != ScanSetupStep::Complete) return false;
  if (!scannerPairingUnsaved_ && !scannerConfigSavePending_ && !scannerCredentialSavePending_) return false;
  const bool provisioned = scannerPairingUnsaved_;
  retrySaveState();
  // The scanner has its settings already, so they aren't sent again.
  if (provisioned && !scannerPairingUnsaved_) scanSetupStep_ = ScanSetupStep::Complete;
  dirty_ = true;
  return true;
}

bool App::typeScanSetupAnswer(const KeyEvent& key) {
  if (scanSetupStep_ != ScanSetupStep::WifiName && scanSetupStep_ != ScanSetupStep::WifiPassword &&
      scanSetupStep_ != ScanSetupStep::PairingCode) {
    return false;
  }
  if (key.type != KeyType::Character && key.type != KeyType::Backspace) return false;
  const bool replaces = exchange(ui_.lineChosen, false);
  if (replaces) wipeSecret(inputBuffer_);
  if (key.type == KeyType::Character) appendKeyText(inputBuffer_, key);
  else if (!replaces && !inputBuffer_.empty()) eraseLastCharacter(inputBuffer_);
  dirty_ = true;
  return true;
}

bool App::handleFindScannerKey(const KeyEvent& key) {
  if (scanSetupStep_ != ScanSetupStep::FindScanner) return false;
  if (key.type == KeyType::Up && bleSetupSelection_ > 0) {
    --bleSetupSelection_;
  } else if (key.type == KeyType::Down && bleSetupSelection_ + 1 < bleProvisioning_.devices().size()) {
    ++bleSetupSelection_;
  } else if (key.type == KeyType::Character && (key.ch == 'r' || key.ch == 'R')) {
    bleProvisioning_.stopDiscovery();
    refreshBleSetupDiscovery();
    return true;
  } else {
    return false;
  }
  dirty_ = true;
  return true;
}

void App::openScanSetupStep(ScanSetupStep step) {
  // Clear the field so the previous step's text (maybe the Wi-Fi password) is not kept.
  wipeSecret(inputBuffer_);
  // After a wrong password or code the other answers are still right.
  if (step == ScanSetupStep::WifiName) inputBuffer_ = bleWifiSsid_;
  if (step == ScanSetupStep::WifiPassword) inputBuffer_ = bleWifiPassword_;
  if (step == ScanSetupStep::PairingCode) inputBuffer_ = blePairingCode_;
  ui_.lineChosen = !inputBuffer_.empty();
  scanSetupStep_ = step;
  dirty_ = true;
}

void App::finishScanSetupStep() {
  switch (scanSetupStep_) {
    case ScanSetupStep::Introduction: openScanSetupStep(ScanSetupStep::WifiName); break;
    case ScanSetupStep::WifiName:
      bleWifiSsid_ = trim(inputBuffer_);
      if (bleWifiSsid_.empty()) {
        setMessage("Type the name of your Wi-Fi", 3);
        return;
      }
      openScanSetupStep(ScanSetupStep::WifiPassword);
      break;
    case ScanSetupStep::WifiPassword:
      bleWifiPassword_ = inputBuffer_;
      openScanSetupStep(ScanSetupStep::PairingCode);
      break;
    case ScanSetupStep::PairingCode:
      blePairingCode_ = trim(inputBuffer_);
      if (blePairingCode_.size() != 6 ||
          !all_of(blePairingCode_.begin(), blePairingCode_.end(), [](unsigned char ch) { return isdigit(ch) != 0; })) {
        setMessage("The code has six digits", 4);
        return;
      }
      openScanSetupStep(ScanSetupStep::FindScanner);
      refreshBleSetupDiscovery();
      break;
    case ScanSetupStep::FindScanner:
      if (bleProvisioning_.devices().empty()) {
        setMessage("No new scanner is in reach yet. Wait until it shows up", 4);
        return;
      }
      openScanSetupStep(ScanSetupStep::Confirm);
      break;
    case ScanSetupStep::Confirm:
      bleProvisioning_.stopDiscovery();
      provisionSelectedBleSetupDevice();
      break;
    case ScanSetupStep::Complete: leaveScanSetup(); return;
  }
  dirty_ = true;
}

}  // namespace inventatory
