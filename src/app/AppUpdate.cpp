// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "core/text/AsciiText.h"

#include "app/UpdateWizardPresentation.h"
#include "core/storage/AtomicFile.h"
#include "core/text/Voice.h"
#include "platform/system/Environment.h"
#include "ui/shared/AppUiShared.h"

#include <ftxui/dom/elements.hpp>
#include <ftxui/component/screen_interactive.hpp>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <fstream>
#include <future>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace inventatory {

using namespace std;

namespace {

constexpr size_t kMaximumMarkerBytes = 4096U;
constexpr size_t kMaximumNotesBytes = 64U * 1024U;

// False for a file larger than `maximum`. One byte more than that is read to tell, never the whole file.
bool readBoundedFile(const filesystem::path& path, size_t maximum, string& contents) {
  contents.clear();
  ifstream input(path, ios::binary);
  if (!input) return false;
  contents.resize(maximum + 1);
  input.read(contents.data(), static_cast<streamsize>(contents.size()));
  contents.resize(static_cast<size_t>(input.gcount()));
  return contents.size() <= maximum;
}

string markerValue(const string& marker, const string& key) {
  istringstream input(marker);
  string line;
  while (getline(input, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const auto separator = line.find('=');
    if (separator != string::npos && line.substr(0, separator) == key) return line.substr(separator + 1);
  }
  return {};
}

string sanitizeMarkerValue(string value, size_t maximum) {
  value.erase(remove_if(value.begin(), value.end(), [](char ch) { return ch == '\r' || ch == '\n'; }), value.end());
  if (value.size() > maximum) value.resize(maximum);
  return value;
}

void removeUpdateDownloadDirectory(const filesystem::path& directory) {
  if (directory.empty()) return;
  error_code ignored;
  filesystem::remove_all(directory, ignored);
}

}  // namespace

void App::loadUpdateCompletionMarker() {
  updateCompletionPending_ = false;
  updateCompletionVersion_.clear();
  updateCompletionNotes_.clear();
  string marker;
  if (!readBoundedFile(updateMarkerPath_, kMaximumMarkerBytes, marker)) return;
  const auto state = markerValue(marker, "state");
  if (state != "complete" && state != "failed" && state != "pending") return;
  updateCompletionVersion_ = sanitizeMarkerValue(markerValue(marker, "version"), 128U);
  if (!readBoundedFile(updateNotesPath_, kMaximumNotesBytes, updateCompletionNotes_)) {
    updateCompletionNotes_ = "There are no notes for this version.";
  }
  if (state == "pending") {
    updateError_ = "The update didn't finish. You still have the version from before";
    updateStep_ = UpdateWizardStep::Failed;
  } else if (state == "failed") {
    updateError_ = sanitizeMarkerValue(markerValue(marker, "error"), 512U);
    if (updateError_.empty()) updateError_ = "The update didn't finish. You still have the version from before";
    updateStep_ = UpdateWizardStep::Failed;
  } else {
    updateStep_ = UpdateWizardStep::Complete;
  }
  updateCompletionPending_ = true;
  updateNotesScroll_ = 0;
}

bool App::writeUpdateMarker(const string& state, const string& version, const string& error) {
  const auto safeState = sanitizeMarkerValue(state, 32U);
  const auto safeVersion = sanitizeMarkerValue(version, 128U);
  const auto safeError = sanitizeMarkerValue(error, 512U);
  const string contents = "schema_version=1\nstate=" + safeState + "\nversion=" + safeVersion + "\nerror=" + safeError +
                          "\n";
  string writeError;
  if (!writeFileAtomically(updateMarkerPath_, contents, &writeError)) {
    updateError_ = "The update couldn't be prepared" + (writeError.empty() ? string() : ": " + writeError);
    return false;
  }
  return true;
}

void App::beginSoftwareUpdate() {
  if (updateOperationFuture_.valid() && updateStep_ == UpdateWizardStep::Preparing) {
    inputMode_ = InputMode::None;
    page_ = Page::Update;  // GitHub is still being asked
    dirty_ = true;
    return;
  }
  if (updateOperationFuture_.valid() || updateStep_ == UpdateWizardStep::HandingOff) return;
  if (!isVersionNewer(settings_.latestAvailableVersion, softwareVersion())) {
    beginUpdateChecks();
    setMessage("Looking for a new version", 4);
    return;
  }
  // Installing it closes the app, and counts are only kept until then.
  if (const auto counts = static_cast<int>(ui_.counting.counts.size()); counts > 0) {
    setMessage("You have " + voiceCount(counts, "count", "counts") + " that " + (counts == 1 ? "isn't" : "aren't") +
                   " saved. Press Space to save or drop " + (counts == 1 ? "it" : "them") + " first",
               7, UiMessageSeverity::Warning);
    return;
  }
#ifndef _WIN32
  // The installer replaces the executable in place; check writability before downloading.
  if (!isInstallDirectoryWritable(currentExecutablePath())) {
    setMessage("You can't update this copy from here. Use the tool that installed it", 8);
    return;
  }
#endif
  updateCompletionPending_ = false;
  updateError_.clear();
  updatePackage_.reset();
  updateNotesScroll_ = 0;
  inputMode_ = InputMode::None;
  page_ = Page::Update;
  beginUpdatePreparation();
  dirty_ = true;
}

void App::beginUpdatePreparation() {
  if (updateOperationFuture_.valid()) return;
  updateStep_ = UpdateWizardStep::Preparing;
  updateError_.clear();
  dirty_ = true;
  const auto installedVersion = softwareVersion();
  updateOperationFuture_ = async(launch::async, [installedVersion] {
    UpdateOperationResult result;
    result.package.release = checkLatestRelease(installedVersion);
    if (!result.package.release.completed) {
      result.error = "GitHub didn't answer. Are you online?";
    } else if (!result.package.release.updateAvailable) {
      result.error = "This is the newest version";
    } else {
      result.success = true;
    }
    return result;
  });
}

void App::beginUpdateDownload() {
  if (!updatePackage_.has_value() || updateOperationFuture_.valid()) return;
  if (updatePackage_->downloadDirectory.empty()) {
    const auto directory = createUpdateDownloadDirectory();
    if (directory.empty()) {
      updateStep_ = UpdateWizardStep::Failed;
      updateError_ = "The folder for the download couldn't be made";
      dirty_ = true;
      return;
    }
    updatePackage_->downloadDirectory = directory;
    updatePackage_->archivePath = directory / kUpdateArchiveAsset;
    updatePackage_->checksumsPath = directory / kUpdateChecksumsAsset;
    updatePackage_->installerPath = directory / kUpdateInstallerAsset;
  }
  updateStep_ = UpdateWizardStep::Downloading;
  updateError_.clear();
  updateNotesScroll_ = 0;
  auto state = make_shared<UpdateDownloadState>();
  updateDownloadState_ = state;
  const auto package = *updatePackage_;
  updateOperationFuture_ = async(launch::async, [package, state]() mutable {
    UpdateOperationResult result;
    result.package = package;
    error_code filesystemError;
    filesystem::create_directories(package.downloadDirectory, filesystemError);
    if (filesystemError) {
      result.error = "The folder for the download couldn't be made";
      return result;
    }
    const auto progress = [state](const string& asset, uint64_t downloaded, uint64_t total) {
      if (state->cancelRequested.load()) return false;
      lock_guard<mutex> lock(state->mutex);
      if (state->startedAt.time_since_epoch().count() == 0) state->startedAt = chrono::steady_clock::now();
      const auto elapsed = chrono::duration<double>(chrono::steady_clock::now() - state->startedAt).count();
      state->assetName = asset;
      state->downloadedBytes = downloaded;
      state->totalBytes = total;
      if (elapsed > 0.05) state->bytesPerSecond = static_cast<double>(downloaded) / elapsed;
      return !state->cancelRequested.load();
    };
    const auto download = [&](const string& asset, const filesystem::path& destination) {
      {
        lock_guard<mutex> lock(state->mutex);
        state->assetName = asset;
        state->downloadedBytes = 0;
        state->totalBytes = 0;
        state->bytesPerSecond = 0.0;
        state->startedAt = chrono::steady_clock::now();
        state->verifying = false;
      }
      const auto url = buildReleaseAssetUrl(Inventatory_RELEASE_REPOSITORY, package.release.latestVersion, asset);
      return !url.empty() && downloadReleaseAsset(url, destination, progress, result.error);
    };
    if (!download(kUpdateArchiveAsset, result.package.archivePath) ||
        !download(kUpdateChecksumsAsset, result.package.checksumsPath) ||
        !download(kUpdateInstallerAsset, result.package.installerPath)) {
      result.cancelled = state->cancelRequested.load();
      if (result.cancelled) result.error = "The download was stopped";
      return result;
    }
    if (state->cancelRequested.load()) {
      result.cancelled = true;
      result.error = "The download was stopped";
      return result;
    }
    result.success = true;
    return result;
  });
  dirty_ = true;
}

void App::beginUpdateVerification() {
  if (!updatePackage_.has_value() || updateOperationFuture_.valid()) return;
  updateStep_ = UpdateWizardStep::Verifying;
  updateError_.clear();
  const auto package = *updatePackage_;
  const auto state = updateDownloadState_;
  if (state != nullptr) {
    lock_guard<mutex> lock(state->mutex);
    state->assetName = "Verifying checksums";
    state->downloadedBytes = 0;
    state->totalBytes = 0;
    state->bytesPerSecond = 0.0;
    state->startedAt = chrono::steady_clock::now();
    state->verifying = true;
  }
  updateOperationFuture_ = async(launch::async, [package, state]() {
    UpdateOperationResult result;
    result.package = package;
    if (state != nullptr && state->cancelRequested.load()) {
      result.cancelled = true;
      result.error = "The download was stopped";
      return result;
    }
    if (!verifyReleaseFiles(result.package.checksumsPath, result.package.archivePath, result.package.installerPath,
                            result.error)) {
      return result;
    }
    if (state != nullptr && state->cancelRequested.load()) {
      result.cancelled = true;
      result.error = "The download was stopped";
      return result;
    }
    result.success = true;
    return result;
  });
  dirty_ = true;
}

void App::processSoftwareUpdate() {
  if (!updateOperationFuture_.valid()) return;
  if (updateOperationFuture_.wait_for(chrono::milliseconds(0)) != future_status::ready) return;
  UpdateOperationResult result;
  try {
    result = updateOperationFuture_.get();
  } catch (const exception&) {
    updateStep_ = UpdateWizardStep::Failed;
    updateError_ = "The update couldn't be checked";
    discardUpdateDownload();
    updateDownloadState_.reset();
    dirty_ = true;
    return;
  } catch (...) {
    updateStep_ = UpdateWizardStep::Failed;
    updateError_ = "The update couldn't be checked";
    discardUpdateDownload();
    updateDownloadState_.reset();
    dirty_ = true;
    return;
  }
  if (updateStep_ == UpdateWizardStep::Preparing && page_ != Page::Update) return;  // the user has left in the meantime
  if (updateStep_ == UpdateWizardStep::Preparing) {
    if (!result.success) {
      if (result.error == "This is the newest version") {
        page_ = Page::Settings;
        updateStep_ = UpdateWizardStep::Preparing;
        setMessage(result.error, 4);
      } else {
        updateStep_ = UpdateWizardStep::Failed;
        updateError_ = result.error;
      }
    } else {
      // The download folder is created only when the download starts.
      updatePackage_ = move(result.package);
      updateStep_ = UpdateWizardStep::Preview;
      updateNotesScroll_ = 0;
    }
  } else if (updateStep_ == UpdateWizardStep::Downloading) {
    if (!result.success) {
      if (result.cancelled) {
        updateStep_ = UpdateWizardStep::Preview;
        updateError_ = "The download was stopped";
      } else {
        updateStep_ = UpdateWizardStep::Failed;
        updateError_ = result.error.empty() ? "The update couldn't be downloaded" : result.error;
      }
      discardUpdateDownload();
      updateDownloadState_.reset();
    } else {
      updatePackage_ = move(result.package);
      updateStep_ = UpdateWizardStep::Verifying;
      beginUpdateVerification();
    }
  } else if (updateStep_ == UpdateWizardStep::Verifying) {
    if (!result.success) {
      if (result.cancelled) {
        updateStep_ = UpdateWizardStep::Preview;
        updateError_ = "The download was stopped";
      } else {
        updateStep_ = UpdateWizardStep::Failed;
        updateError_ = result.error.empty() ? "The download is damaged, so it wasn't installed" : result.error;
      }
      discardUpdateDownload();
      updateDownloadState_.reset();
    } else {
      updatePackage_ = move(result.package);
      updateStep_ = UpdateWizardStep::HandingOff;
      updateDownloadState_.reset();
      prepareUpdateHandoff();
    }
  }
  dirty_ = true;
}

bool App::prepareUpdateHandoff() {
  if (!updatePackage_.has_value()) {
    updateStep_ = UpdateWizardStep::Failed;
    updateError_ = "The downloaded update is gone. Download it again";
    return false;
  }
  if (importSyncRunning_ || hasPendingPersistence() || !ui_.counting.counts.empty()) {
    updateStep_ = UpdateWizardStep::Failed;
    updateError_ = "Something isn't saved yet. Save it first, then try again";
    discardUpdateDownload();
    return false;
  }
  const bool serviceWasRunning = server_.running();
  mdnsService_.stop();
  server_.stop();
  stopWorkspaceBoundWork();
  if (!saveWhatWaits()) {
    if (serviceWasRunning) restartDeviceService();
    updateStep_ = UpdateWizardStep::Failed;
    updateError_ = persistenceError_.empty() ? "Your last changes couldn't be saved, so nothing was updated"
                                             : persistenceError_;
    discardUpdateDownload();
    return false;
  }
  string notesError;
  if (!writeFileAtomically(updateNotesPath_, updatePackage_->release.releaseNotes, &notesError) ||
      !writeUpdateMarker("pending", updatePackage_->release.latestVersion)) {
    if (serviceWasRunning) restartDeviceService();
    updateStep_ = UpdateWizardStep::Failed;
    if (!notesError.empty()) updateError_ = "The update couldn't be prepared: " + notesError;
    discardUpdateDownload();
    return false;
  }
  string launchError;
  if (!launchUpdateInstaller(updatePackage_->installerPath, updatePackage_->archivePath, updatePackage_->checksumsPath,
                             updateMarkerPath_, updateNotesPath_, updatePackage_->release.latestVersion, launchError)) {
    writeUpdateMarker("failed", updatePackage_->release.latestVersion, launchError);
    if (serviceWasRunning) restartDeviceService();
    updateStep_ = UpdateWizardStep::Failed;
    updateError_ = launchError;
    discardUpdateDownload();
    return false;
  }
  updateInstallerLaunched_ = true;
  running_ = false;
  return true;
}

void App::discardUpdateDownload() {
  // After a successful hand-off the installer owns the folder and removes it itself.
  if (updateInstallerLaunched_ || !updatePackage_.has_value()) return;
  removeUpdateDownloadDirectory(updatePackage_->downloadDirectory);
  updatePackage_->downloadDirectory.clear();
  updatePackage_->archivePath.clear();
  updatePackage_->checksumsPath.clear();
  updatePackage_->installerPath.clear();
}

void App::cancelSoftwareUpdate() {
  if (updateStep_ == UpdateWizardStep::Downloading && updateDownloadState_ != nullptr) {
    updateDownloadState_->cancelRequested.store(true);
    return;
  }
  if (updateOperationFuture_.valid()) {
    if (updateStep_ != UpdateWizardStep::Preparing) return;
    page_ = Page::Settings;
    dirty_ = true;
    return;
  }
  discardUpdateDownload();
  updatePackage_.reset();
  updateError_.clear();
  updateStep_ = UpdateWizardStep::Preparing;
  page_ = Page::Settings;
  dirty_ = true;
}

void App::retrySoftwareUpdate() {
  if (updateOperationFuture_.valid()) return;
  discardUpdateDownload();
  // The failed try has been read, so the next start doesn't need to show it again.
  error_code ignored;
  filesystem::remove(updateMarkerPath_, ignored);
  filesystem::remove(updateNotesPath_, ignored);
  updateCompletionPending_ = false;
  updateError_.clear();
  updatePackage_.reset();
  updateStep_ = UpdateWizardStep::Preparing;
  updateNotesScroll_ = 0;
  page_ = Page::Update;
  beginUpdatePreparation();
  dirty_ = true;
}

void App::dismissUpdateResult() {
  error_code ignored;
  filesystem::remove(updateMarkerPath_, ignored);
  filesystem::remove(updateNotesPath_, ignored);
  updateCompletionPending_ = false;
  updateCompletionVersion_.clear();
  updateCompletionNotes_.clear();
  updateError_.clear();
  updateStep_ = UpdateWizardStep::Preparing;
  updateNotesScroll_ = 0;
  page_ = Page::Stock;
  dirty_ = true;
}

void App::handleUpdateKey(const KeyEvent& key) {
  const char ch = key.type == KeyType::Character ? static_cast<char>(asciiToLower(static_cast<unsigned char>(key.ch)))
                                                 : '\0';
  if (updateStep_ == UpdateWizardStep::Downloading || updateStep_ == UpdateWizardStep::Preparing) {
    if (key.type == KeyType::Escape || ch == 'c') cancelSoftwareUpdate();
    return;
  }
  if (updateStep_ == UpdateWizardStep::Verifying) return;
  if (updateStep_ == UpdateWizardStep::Complete) {
    if (key.type == KeyType::Escape || key.type == KeyType::Enter) dismissUpdateResult();
    else if (key.type == KeyType::Up) updateNotesScroll_ = updateNotesScroll_ > 0 ? updateNotesScroll_ - 1U : 0U;
    else if ((key.type == KeyType::Down || key.type == KeyType::PageDown) && updateNotesScroll_ < updateNotesEnd_)
      ++updateNotesScroll_;
    dirty_ = true;
    return;
  }
  if (updateStep_ == UpdateWizardStep::Failed) {
    if (ch == 'r') retrySoftwareUpdate();
    else if (key.type == KeyType::Escape || key.type == KeyType::Enter) {
      if (updateCompletionPending_) dismissUpdateResult();
      else cancelSoftwareUpdate();
    }
    return;
  }
  if (updateStep_ == UpdateWizardStep::Preview) {
    if (key.type == KeyType::Enter) beginUpdateDownload();
    else if (key.type == KeyType::Escape || ch == 'c') cancelSoftwareUpdate();
    else if (key.type == KeyType::Up) updateNotesScroll_ = updateNotesScroll_ > 0 ? updateNotesScroll_ - 1U : 0U;
    else if ((key.type == KeyType::Down || key.type == KeyType::PageDown) && updateNotesScroll_ < updateNotesEnd_)
      ++updateNotesScroll_;
    dirty_ = true;
  }
}

void App::beginUpdateCheckIfDue() {
  const auto now = static_cast<int64_t>(time(nullptr));
  if (updateCheckFuture_.valid() ||
      !isUpdateCheckDue(settings_.updateChecksEnabled, settings_.lastUpdateCheckUnixSeconds, now)) {
    return;
  }
  updateCheckFailed_ = false;
  updateCheckAsked_ = false;
  updateCheckFuture_ = async(launch::async, [version = softwareVersion()] { return checkLatestRelease(version); });
  if (inventatoryScanConfig_.setupComplete) beginScanFirmwareCheck();
}

void App::beginUpdateChecks() {
  bool started = false;
  if (!updateCheckFuture_.valid()) {
    // Manual checks run even when the daily background check is off.
    settings_.lastUpdateCheckUnixSeconds = 0;
    updateCheckFailed_ = false;
    updateCheckFuture_ = async(launch::async, [version = softwareVersion()] { return checkLatestRelease(version); });
    started = true;
  }
  updateCheckAsked_ = true;
  beginScanFirmwareCheck();
  setMessage(started ? "Looking for updates" : "Already looking for updates", 4);
  dirty_ = true;
}

void App::processUpdateCheck() {
  if (!updateCheckFuture_.valid() || updateCheckFuture_.wait_for(chrono::seconds(0)) != future_status::ready) return;
  const auto result = updateCheckFuture_.get();
  updateCheckFailed_ = !result.completed;
  // The daily check ends a moment after the start and must not cover a warning from it.
  const bool warningShown = messageVisible() && messageSeverity_ >= UiMessageSeverity::Warning;
  if (result.completed) {
    settings_.lastUpdateCheckUnixSeconds = static_cast<int64_t>(time(nullptr));
    settings_.latestAvailableVersion = result.updateAvailable ? result.latestVersion : string();
    settings_.latestReleaseUrl = result.updateAvailable ? result.releaseUrl : string();
    // Refresh the cached release result without touching staged settings edits.
    settingsDraft_.lastUpdateCheckUnixSeconds = settings_.lastUpdateCheckUnixSeconds;
    settingsDraft_.latestAvailableVersion = settings_.latestAvailableVersion;
    settingsDraft_.latestReleaseUrl = settings_.latestReleaseUrl;
    if (!saveAppSettings(settingsPath_, settings_)) {
      appSettingsSavePending_ = true;
      persistenceError_ = "The result of the update check isn't saved yet";
      setMessage(persistenceError_ + ". Press R to try again", 5);
    } else {
      appSettingsSavePending_ = false;
    }
    if (result.updateAvailable && !warningShown) {
      setMessage("Inventatory " + result.latestVersion + " is out. You can get it in the settings", 6);
    }
  } else if (updateCheckAsked_ && !warningShown) {
    setMessage("Couldn't look for updates. Are you online?", 5);
  }
  dirty_ = true;
}

string App::softwareVersion() const {
#ifdef Inventatory_VERSION_STRING
  return Inventatory_VERSION_STRING;
#else
  return "dev";
#endif
}

}  // namespace inventatory
