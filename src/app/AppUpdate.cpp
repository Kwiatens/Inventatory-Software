// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - in-app GitHub release update workflow.

#include "App.h"
#include "core/text/AsciiText.h"

#include "app/UpdateWizardPresentation.h"
#include "core/storage/AtomicFile.h"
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
#ifdef _WIN32
constexpr const char* kUpdateArchiveAsset = "Inventatory-win-x64.zip";
constexpr const char* kUpdateChecksumsAsset = "SHA256SUMS.txt";
constexpr const char* kUpdateInstallerAsset = "Install-Inventatory.ps1";
#else
constexpr const char* kUpdateArchiveAsset = "Inventatory-linux-x64.tar.gz";
constexpr const char* kUpdateChecksumsAsset = "SHA256SUMS-linux.txt";
constexpr const char* kUpdateInstallerAsset = "Install-Inventatory.sh";
#endif

bool readBoundedFile(const filesystem::path& path, size_t maximum, string& contents) {
  contents.clear();
  ifstream input(path, ios::binary);
  if (!input) return false;
  contents.assign(istreambuf_iterator<char>(input), istreambuf_iterator<char>());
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

string formatEta(double seconds) {
  if (!(seconds > 0.0) || !isfinite(seconds)) return "calculating ETA";
  const auto rounded = static_cast<uint64_t>(max(1.0, ceil(seconds)));
  const auto minutes = rounded / 60U;
  const auto remaining = rounded % 60U;
  if (minutes == 0) return to_string(remaining) + "s remaining";
  return to_string(minutes) + "m " + to_string(remaining) + "s remaining";
}

string previewNotes(const string& notes) {
  if (notes.empty()) return "No release notes were provided for this release.";
  constexpr size_t kPreviewCharacters = 1800U;
  if (notes.size() <= kPreviewCharacters) return notes;
  // Back up to a UTF-8 character boundary so no multi-byte character is split.
  size_t cut = kPreviewCharacters;
  while (cut > 0 && (static_cast<unsigned char>(notes[cut]) & 0xC0U) == 0x80U) --cut;
  return notes.substr(0, cut) + "\n\n... release notes continue after the update";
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
    updateCompletionNotes_ = "No release notes are available for this update.";
  }
  if (state == "pending") {
    updateError_ = "The update did not finish. Your previous installation is still active.";
    updateStep_ = UpdateWizardStep::Failed;
  } else if (state == "failed") {
    updateError_ = sanitizeMarkerValue(markerValue(marker, "error"), 512U);
    if (updateError_.empty()) updateError_ = "The update could not be completed. Your previous installation is still active.";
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
  const string contents = "schema_version=1\nstate=" + safeState + "\nversion=" + safeVersion +
                          "\nerror=" + safeError + "\n";
  string writeError;
  if (!writeFileAtomically(updateMarkerPath_, contents, &writeError)) {
    updateError_ = writeError.empty() ? "Could not record the update state" : writeError;
    return false;
  }
  return true;
}

void App::beginSoftwareUpdate() {
  if (updateOperationFuture_.valid() || updateStep_ == UpdateWizardStep::HandingOff) return;
  if (!isVersionNewer(settings_.latestAvailableVersion, softwareVersion())) {
    beginUpdateChecks();
    setMessage("Checking for the latest Inventatory release", 4);
    return;
  }
#ifndef _WIN32
  // The installer replaces the executable in place; check writability before downloading.
  if (!isInstallDirectoryWritable(currentExecutablePath())) {
    setMessage("This Inventatory install is not writable by you; update it with the tool that installed it", 8);
    return;
  }
#endif
  updateCompletionPending_ = false;
  updateError_.clear();
  updatePackage_.reset();
  updateNotesScroll_ = 0;
  inputMode_ = InputMode::None;
  focusedTargetId_.clear();
  page_ = Page::Update;
  if (settingsDirty_) {
    updateStep_ = UpdateWizardStep::SavePrompt;
  } else {
    beginUpdatePreparation();
  }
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
      result.error = "Inventatory could not read the latest GitHub release.";
    } else if (!result.package.release.updateAvailable) {
      result.error = "No newer Inventatory release is available.";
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
      updateError_ = "Could not create a private temporary update folder.";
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
      result.error = "Could not create a temporary update folder.";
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
      if (result.cancelled) result.error = "Update download cancelled.";
      return result;
    }
    if (state->cancelRequested.load()) {
      result.cancelled = true;
      result.error = "Update download cancelled.";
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
  focusedTargetId_.clear();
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
      result.error = "Update verification cancelled.";
      return result;
    }
    string checksums;
    if (!readBoundedFile(result.package.checksumsPath, 1U * 1024U * 1024U, checksums)) {
      result.error = "The checksum manifest is missing or too large.";
      return result;
    }
    string archiveHash;
    string installerHash;
    if (!parseSha256Checksum(checksums, kUpdateArchiveAsset, archiveHash) ||
        !parseSha256Checksum(checksums, kUpdateInstallerAsset, installerHash)) {
      result.error = "The release checksum manifest does not contain the update assets.";
      return result;
    }
    if (!verifyReleaseFileSha256(result.package.archivePath, archiveHash, result.error)) return result;
    if (state != nullptr && state->cancelRequested.load()) {
      result.cancelled = true;
      result.error = "Update verification cancelled.";
      return result;
    }
    if (!verifyReleaseFileSha256(result.package.installerPath, installerHash, result.error)) return result;
    if (state != nullptr && state->cancelRequested.load()) {
      result.cancelled = true;
      result.error = "Update verification cancelled.";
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
    updateError_ = "The update failed unexpectedly while checking its files.";
    discardUpdateDownload();
    updateDownloadState_.reset();
    dirty_ = true;
    return;
  } catch (...) {
    updateStep_ = UpdateWizardStep::Failed;
    updateError_ = "The update failed unexpectedly while checking its files.";
    discardUpdateDownload();
    updateDownloadState_.reset();
    dirty_ = true;
    return;
  }
  if (updateStep_ == UpdateWizardStep::Preparing) {
    if (!result.success) {
      if (result.error == "No newer Inventatory release is available.") {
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
        updateError_ = "Update download cancelled.";
      } else {
        updateStep_ = UpdateWizardStep::Failed;
        updateError_ = result.error.empty() ? "The update package could not be downloaded." : result.error;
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
        updateError_ = "Update verification cancelled.";
      } else {
        updateStep_ = UpdateWizardStep::Failed;
        updateError_ = result.error.empty() ? "The update package failed checksum verification." : result.error;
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
    updateError_ = "The verified update package is unavailable.";
    return false;
  }
  if (settingsDirty_) {
    updateStep_ = UpdateWizardStep::SavePrompt;
    updateError_ = "Save the pending settings before starting the update.";
    return false;
  }
  if (importSyncRunning_ || hasPendingPersistence()) {
    updateStep_ = UpdateWizardStep::Failed;
    updateError_ = "Inventatory has pending work that must be saved before updating.";
    discardUpdateDownload();
    return false;
  }
  const bool serviceWasRunning = server_.running();
  mdnsService_.stop();
  server_.stop();
  stopWorkspaceBoundWork();
  if (!saveState()) {
    if (serviceWasRunning) restartDeviceService();
    updateStep_ = UpdateWizardStep::Failed;
    updateError_ = persistenceError_.empty() ? "Inventatory could not save before updating." : persistenceError_;
    discardUpdateDownload();
    return false;
  }
  string notesError;
  if (!writeFileAtomically(updateNotesPath_, updatePackage_->release.releaseNotes, &notesError) ||
      !writeUpdateMarker("pending", updatePackage_->release.latestVersion)) {
    if (serviceWasRunning) restartDeviceService();
    updateStep_ = UpdateWizardStep::Failed;
    updateError_ = notesError.empty() ? updateError_ : notesError;
    discardUpdateDownload();
    return false;
  }
  string launchError;
  if (!launchUpdateInstaller(updatePackage_->installerPath, updatePackage_->archivePath,
                             updatePackage_->checksumsPath, updateMarkerPath_, updateNotesPath_,
                             updatePackage_->release.latestVersion, launchError)) {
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
  if (updateOperationFuture_.valid()) return;
  discardUpdateDownload();
  updatePackage_.reset();
  updateError_.clear();
  updateStep_ = UpdateWizardStep::Preparing;
  page_ = Page::Settings;
  focusedTargetId_.clear();
  dirty_ = true;
}

void App::retrySoftwareUpdate() {
  if (updateOperationFuture_.valid()) return;
  discardUpdateDownload();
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
  focusedTargetId_.clear();
  dirty_ = true;
}

void App::handleUpdateKey(const KeyEvent& key) {
  const char ch = key.type == KeyType::Character ? static_cast<char>(asciiToLower(static_cast<unsigned char>(key.ch))) : '\0';
  if (key.type == KeyType::Tab) {
    moveUiFocus(1);
    return;
  }
  if (key.type == KeyType::TabReverse) {
    moveUiFocus(-1);
    return;
  }
  if (key.type == KeyType::Enter && activateFocusedTarget()) return;
  if (updateStep_ == UpdateWizardStep::Downloading) {
    if (key.type == KeyType::Escape || ch == 'c') cancelSoftwareUpdate();
    return;
  }
  if (updateStep_ == UpdateWizardStep::Verifying) return;
  if (updateStep_ == UpdateWizardStep::Complete) {
    if (key.type == KeyType::Escape || key.type == KeyType::Enter) dismissUpdateResult();
    else if (key.type == KeyType::Up) updateNotesScroll_ = updateNotesScroll_ > 0 ? updateNotesScroll_ - 1U : 0U;
    else if (key.type == KeyType::Down || key.type == KeyType::PageDown) ++updateNotesScroll_;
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
  if (updateStep_ == UpdateWizardStep::SavePrompt) {
    if (ch == 's' || key.type == KeyType::Enter) {
      if (saveSettingsDraft()) beginUpdatePreparation();
    } else if (key.type == KeyType::Escape || ch == 'c') {
      cancelSoftwareUpdate();
    }
    return;
  }
  if (updateStep_ == UpdateWizardStep::Preview) {
    if (updatePreviewStartsOnKey(key)) beginUpdateDownload();
    else if (key.type == KeyType::Escape || ch == 'c') cancelSoftwareUpdate();
    else if (key.type == KeyType::Up) updateNotesScroll_ = updateNotesScroll_ > 0 ? updateNotesScroll_ - 1U : 0U;
    else if (key.type == KeyType::Down || key.type == KeyType::PageDown) ++updateNotesScroll_;
    dirty_ = true;
  }
}

ftxui::Element App::renderUpdateContent() const {
  auto self = const_cast<App*>(this);
  const auto* active = ftxui::ScreenInteractive::Active();
  const int width = max(60, (active != nullptr ? active->dimx() : 120) - 12);
  const int notesHeight = max(5, min(10, (active != nullptr ? active->dimy() : 30) - 18));
  ftxui::Elements rows;
  auto notesPanel = [&](const string& notes) {
    const int availableWidth = max(36, width - 4);
    const auto noteLines = formatUpdateNotes(notes, availableWidth);
    const int notesWidth = updateNotesPanelWidth(noteLines, availableWidth);
    const size_t maximumScroll = noteLines.size() > static_cast<size_t>(notesHeight)
                                     ? noteLines.size() - static_cast<size_t>(notesHeight)
                                     : 0U;
    const size_t start = min(updateNotesScroll_, maximumScroll);
    ftxui::Elements visible;
    for (size_t index = start; index < min(noteLines.size(), start + static_cast<size_t>(notesHeight)); ++index) {
      const auto& line = noteLines[index];
      switch (line.kind) {
        case UpdateNoteLineKind::Heading:
          visible.push_back(
              ftxui::hbox({ftxui::text("  "),
                           ftxui::text(line.text) | ftxui::bold | ftxui::color(uiAccentColor()),
                           ftxui::filler()}) |
              ftxui::bgcolor(uiSurfaceBg()));
          break;
        case UpdateNoteLineKind::BulletStart:
          visible.push_back(
              ftxui::hbox({ftxui::text("  "),
                           ftxui::text("- ") | ftxui::color(uiLinkColor()),
                           ftxui::text(line.text) | ftxui::color(uiPrimaryText()),
                           ftxui::filler()}) |
              ftxui::bgcolor(uiSurfaceBg()));
          break;
        case UpdateNoteLineKind::BulletContinuation:
          visible.push_back(
              ftxui::hbox({ftxui::text("    "),
                           ftxui::text(line.text) | ftxui::color(uiPrimaryText()),
                           ftxui::filler()}) |
              ftxui::bgcolor(uiSurfaceBg()));
          break;
        case UpdateNoteLineKind::Paragraph:
          visible.push_back(
              ftxui::hbox({ftxui::text("  "),
                           ftxui::text(line.text) | ftxui::color(uiPrimaryText()),
                           ftxui::filler()}) |
              ftxui::bgcolor(uiSurfaceBg()));
          break;
        case UpdateNoteLineKind::Empty:
          visible.push_back(fullLine(" ", uiSurfaceBg(), uiSurfaceBg()));
          break;
      }
    }
    if (visible.empty()) visible.push_back(fullLine(" ", uiMutedText(), uiSurfaceBg()));
    auto panel = ftxui::vbox(move(visible)) | ftxui::size(ftxui::HEIGHT, ftxui::EQUAL, notesHeight) |
                 ftxui::size(ftxui::WIDTH, ftxui::EQUAL, notesWidth) |
                 ftxui::reflect(self->updateNotesBounds_) | ftxui::bgcolor(uiSurfaceBg());
    return panel;
  };

  switch (updateStep_) {
    case UpdateWizardStep::Preparing:
      rows.push_back(uiHeaderText("Preparing your update", uiTitleColor()));
      rows.push_back(styledText("Checking the latest GitHub release...", uiLinkColor()));
      rows.push_back(styledText("The current Inventatory installation remains available until verification finishes.",
                                uiSecondaryText()));
      break;
    case UpdateWizardStep::SavePrompt:
      rows.push_back(uiHeaderText("Save settings before updating?", uiTitleColor()));
      rows.push_back(styledText("Your Settings page has unsaved changes. Save them before Inventatory restarts.",
                                uiSecondaryText()));
      rows.push_back(ftxui::hbox({target(uiPrimaryButton("Save and update"), "update.save", UiTargetKind::Button,
                                  [self] {
                                    if (self->saveSettingsDraft()) self->beginUpdatePreparation();
                                  }),
                                  ftxui::text("  "),
                                  target(uiSecondaryButton("Cancel"), "update.cancel", UiTargetKind::Button,
                                         [self] { self->cancelSoftwareUpdate(); })}));
      rows.push_back(styledText("S save and update   Esc cancel", uiMutedText()));
      break;
    case UpdateWizardStep::Preview:
      if (updatePackage_.has_value()) {
        const auto previewHints = updatePreviewControlHints();
        rows.push_back(centered(uiHeaderText(previewHints.title, uiTitleColor())));
        rows.push_back(centered(styledText(updatePreviewVersionLine(softwareVersion(),
                                                                     updatePackage_->release.latestVersion),
                                          uiMutedText())));
        rows.push_back(styledText(" ", uiSecondaryText()));
        rows.push_back(uiSectionHeader(previewHints.releaseNotesHeading, uiSecondaryText()));
        rows.push_back(notesPanel(previewNotes(updatePackage_->release.releaseNotes)));
        rows.push_back(ftxui::hbox({target(uiPrimaryButton("Start update"), "update.start", UiTargetKind::Button,
                                    [self] { self->beginUpdateDownload(); }),
                                    styledText(string(" ") + previewHints.start, uiMutedText()),
                                    ftxui::text("  "),
                                    target(uiSecondaryButton("Cancel"), "update.cancel", UiTargetKind::Button,
                                           [self] { self->cancelSoftwareUpdate(); }),
                                    styledText(string(" ") + previewHints.cancel, uiMutedText()),
                                    ftxui::text("  "),
                                    styledText(previewHints.readNotes, uiMutedText())}));
      }
      break;
    case UpdateWizardStep::Downloading: {
      string asset = "update package";
      uint64_t downloaded = 0;
      uint64_t total = 0;
      double speed = 0.0;
      if (updateDownloadState_ != nullptr) {
        lock_guard<mutex> lock(updateDownloadState_->mutex);
        asset = updateDownloadState_->assetName.empty() ? asset : updateDownloadState_->assetName;
        downloaded = updateDownloadState_->downloadedBytes;
        total = updateDownloadState_->totalBytes;
        speed = updateDownloadState_->bytesPerSecond;
      }
      rows.push_back(uiHeaderText("Downloading Inventatory " +
                                      (updatePackage_.has_value() ? updatePackage_->release.latestVersion : "update"),
                                  uiTitleColor()));
      rows.push_back(styledText(asset, uiLinkColor()));
      const double fraction = total == 0 ? 0.0 : min(1.0, static_cast<double>(downloaded) / static_cast<double>(total));
      rows.push_back(styledText(formatBytes(downloaded) +
                                    (total == 0 ? " downloaded" : " of " + formatBytes(total) + "  " +
                                                                   to_string(static_cast<int>(fraction * 100.0)) + "%"),
                                uiSecondaryText()));
      if (speed > 0.0) rows.push_back(styledText(formatBytes(static_cast<uint64_t>(speed)) + "/s, " +
                                                    formatEta(updateEtaSeconds(downloaded, total, speed)),
                                                uiMutedText()));
      rows.push_back(target(uiSecondaryButton("Cancel"), "update.cancel", UiTargetKind::Button,
                            [self] { self->cancelSoftwareUpdate(); }));
      rows.push_back(styledText("Esc cancel until installation handoff", uiMutedText()));
      break;
    }
    case UpdateWizardStep::Verifying:
      rows.push_back(uiHeaderText("Checking the update", uiTitleColor()));
      rows.push_back(styledText("Verifying SHA-256 checksums...", uiLinkColor()));
      rows.push_back(styledText("The package and installer must match the published release hashes.", uiSecondaryText()));
      break;
    case UpdateWizardStep::HandingOff:
      rows.push_back(uiHeaderText("Finishing the update", uiTitleColor()));
      rows.push_back(styledText("Handing the verified package to the installer...", uiLinkColor()));
      rows.push_back(styledText("Inventatory will close briefly and restart with the new version.", uiSecondaryText()));
      break;
    case UpdateWizardStep::Complete:
      rows.push_back(uiHeaderText("Inventatory was updated", uiSuccessColor()));
      rows.push_back(styledText("Now running " + (updateCompletionVersion_.empty() ? softwareVersion() : updateCompletionVersion_),
                                uiLinkColor()));
      rows.push_back(uiSectionHeader("Complete release notes", uiSecondaryText()));
      rows.push_back(notesPanel(updateCompletionNotes_));
      rows.push_back(target(uiPrimaryButton("Continue"), "update.continue", UiTargetKind::Button,
                            [self] { self->dismissUpdateResult(); }));
      rows.push_back(styledText("Enter continue   Up/Down read notes", uiMutedText()));
      break;
    case UpdateWizardStep::Failed:
      rows.push_back(uiHeaderText("Update could not be completed", uiDangerColor()));
      rows.push_back(styledText(updateError_.empty() ? "Your previous Inventatory installation is still active." : updateError_,
                                uiWarnColor()));
      rows.push_back(styledText("You can retry from this screen or return to Inventatory.", uiSecondaryText()));
      rows.push_back(ftxui::hbox({target(uiPrimaryButton("Retry"), "update.retry", UiTargetKind::Button,
                                  [self] { self->retrySoftwareUpdate(); }),
                                  ftxui::text("  "),
                                  target(uiSecondaryButton("Return"), "update.return", UiTargetKind::Button,
                                         [self] { self->dismissUpdateResult(); })}));
      rows.push_back(styledText("R retry   Enter / Esc return", uiMutedText()));
      break;
  }
  return ftxui::vbox(move(rows)) | ftxui::size(ftxui::WIDTH, ftxui::LESS_THAN, width);
}

ftxui::Element App::renderUpdateUi() const {
  return renderOnboardingFrame(renderUpdateContent());
}

void App::beginUpdateCheckIfDue() {
  const auto now = static_cast<int64_t>(time(nullptr));
  if (updateCheckFuture_.valid() ||
      !isUpdateCheckDue(settings_.updateChecksEnabled, settings_.lastUpdateCheckUnixSeconds, now)) {
    return;
  }
  updateCheckFailed_ = false;
  updateCheckFuture_ = async(launch::async, [version = softwareVersion()] { return checkLatestRelease(version); });
  beginScanFirmwareCheck();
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
  beginScanFirmwareCheck();
  setMessage(started ? "Checking for software updates" : "Already checking for software updates", 4);
  dirty_ = true;
}

void App::processUpdateCheck() {
  if (!updateCheckFuture_.valid() || updateCheckFuture_.wait_for(chrono::seconds(0)) != future_status::ready) return;
  const auto result = updateCheckFuture_.get();
  updateCheckFailed_ = !result.completed;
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
      persistenceError_ = "Could not save update-check results; they remain in memory.";
      setMessage(persistenceError_ + " Press R to retry.", 5);
    } else {
      appSettingsSavePending_ = false;
    }
    if (result.updateAvailable) setMessage("Inventatory " + result.latestVersion + " is available in Updates", 6);
  } else {
    setMessage("Could not reach the software release channel", 5);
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
