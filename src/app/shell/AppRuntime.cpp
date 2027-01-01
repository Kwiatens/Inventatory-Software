// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Opening and closing a workspace, and stopping the work that runs in the background.

#include "App.h"

#include "platform/digikey/DigiKeyApi.h"
#include "platform/security/CredentialStore.h"
#include "platform/system/StartupRegistration.h"
#include "platform/system/UpdateService.h"
#include "ui/shared/AppUiShared.h"

#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <optional>
#include <utility>
#include <thread>
#include <future>

namespace inventatory {

using namespace std;

void App::activateWorkspaceContext(const InventatoryDataPaths& paths) {
  const auto previousGeneration = workspaceContext_ == nullptr ? 0 : workspaceContext_->generation;
  auto context = make_shared<WorkspaceContext>();
  context->paths = paths;
  context->generation = advanceWorkspaceGeneration(previousGeneration);
  workspaceContext_ = move(context);
  dataPath_ = paths.dataDirectory;
  inventoryPath_ = paths.inventory;
  printerPath_ = paths.printer;
  activityPath_ = paths.activity;
  inventatoryScanConfigPath_ = paths.scanConfig;
  quickLabelsPath_ = paths.dataDirectory / "quick_labels.conf";
  scannerLink_.openWorkspace(workspaceContext_);
}

bool App::workspaceIsCurrent(WorkspaceGeneration generation) const {
  return workspaceContext_ != nullptr && workspaceGenerationMatches(workspaceContext_->generation, generation);
}

namespace {

// Waits for `future` to finish; false means it was still running at `deadline`.
template <typename Future>
bool finishWorker(Future& future, const optional<chrono::steady_clock::time_point>& deadline) {
  if (!future.valid()) return true;
  if (!deadline.has_value()) {
    future.wait();
    return true;
  }
  return future.wait_until(*deadline) == future_status::ready;
}

}  // namespace

void App::stopWorkspaceBoundWork() { stopWorkspaceBoundWorkUntil(nullopt); }

bool App::stopWorkspaceBoundWorkUntil(optional<chrono::steady_clock::time_point> deadline) {
  // Not when the user closes without saving, because this would save everything.
  if (!discardOnExit_) writeStoreAnswers();
  stopPrinterWork();
  digiKeyRefresh_.queue.clear();
  tmeRefresh_.queue.clear();
  mouserRefresh_.queue.clear();
  scanDigiKeyEnrichmentQueue_.clear();
  scanAutoPrintPending_.clear();  // Their lookups are dropped, so these labels would never settle.
  waitingLabels_.clear();
  waitingRackLabels_.clear();
  if (importSyncCancelFlag_ != nullptr) {
    importSyncCancelFlag_->store(true);
  }

  // Workers hold raw pointers into the clients, so reset nothing until every worker has finished.
  bool allFinished = true;
  allFinished = finishWorker(digiKeyRefresh_.future, deadline) && allFinished;
  allFinished = finishWorker(tmeRefresh_.future, deadline) && allFinished;
  allFinished = finishWorker(mouserRefresh_.future, deadline) && allFinished;
  allFinished = finishWorker(importSyncFuture_, deadline) && allFinished;
  allFinished = finishWorker(vendorLookupFuture_, deadline) && allFinished;
  allFinished = finishWorker(scanDigiKeyEnrichmentFuture_, deadline) && allFinished;
  allFinished = finishWorker(bomPickerFuture_, deadline) && allFinished;
  allFinished = finishWorker(offerRefreshFuture_, deadline) && allFinished;
  if (!allFinished) {
    workAbandoned_ = true;
  } else {
    digiKeyRefresh_.stop();  // Workers have finished; this only resets state.
    tmeRefresh_.stop();
    mouserRefresh_.stop();

    importSyncFuture_ = {};
    vendorLookupFuture_ = {};
    offerRefreshFuture_ = {};
    offerCacheValid_ = false;
    importSyncCancelFlag_.reset();
    importSyncRunning_ = false;
    importSyncCancelRequested_ = false;
    importSyncGeneration_ = 0;

    scanDigiKeyEnrichmentFuture_ = {};

    bomPickerFuture_ = {};
  }

  scannerLink_.dropContacts();
  return allFinished;
}

bool App::stopUpdateWorkUntil(chrono::steady_clock::time_point deadline) {
  // Once the installer owns the update, there is nothing left to clean up.
  if (updateInstallerLaunched_) return true;
  if (updateDownloadState_ != nullptr) updateDownloadState_->cancelRequested.store(true);
  bool finished = true;
  finished = finishWorker(updateOperationFuture_, deadline) && finished;
  finished = finishWorker(updateCheckFuture_, deadline) && finished;
  finished = finishWorker(scanFirmwareFuture_, deadline) && finished;
  finished = finishWorker(scanFirmwareDownloadFuture_, deadline) && finished;
  finished = finishWorker(bleProvisionFuture_, deadline) && finished;
  finished = finishWorker(digiKeyTestFuture_, deadline) && finished;
  finished = finishWorker(tmeTestFuture_, deadline) && finished;
  finished = finishWorker(mouserTestFuture_, deadline) && finished;
  if (!finished) {
    workAbandoned_ = true;
    return false;
  }
  discardUpdateDownload();
  return true;
}

void App::requestUserExit() {
  if (importSyncRunning_) {
    setMessage("DigiKey is still filling in an order. Wait for it or stop it first", 4);
    return;
  }
  // If the disk doesn't take what the stores have sent, the user is asked before the app closes.
  if (!hasPendingPersistence()) writeStoreAnswers();
  if (hasPendingPersistence()) {
    inputMode_ = InputMode::ExitConfirmation;
    dirty_ = true;
    return;
  }
  if (backgroundController_.enabled()) {
#ifdef _WIN32
    backgroundController_.hideConsole(true);
#else
    // Linux has no notification-area window. Exit via the normal save path;
    // run() then starts the user service.
    running_ = false;
#endif
  } else {
    running_ = false;
  }
}

// The server's threads get the link and nothing else of the App.
bool App::startScannerServer() {
  server_.setDeviceCredentials(inventatoryScanConfig_.deviceId, inventatoryScanConfig_.token,
                               inventatoryScanReplayStatePath(dataPath_));
  prepareScanFirmwareCourier();
  scannerLink_.setQuickLabels(settings_.quickLabelPresets, settings_.quickLabelRevision);
  return server_.start(settings_.deviceServicePort,
                       [link = &scannerLink_](const DeviceSyncRequest& request, DeviceSyncResponse& response,
                                              string& error) { return link->handleSync(request, response, error); });
}

DeviceServiceRestart App::reportScannerServiceOff() {
  if (scannerKeyringLocked_) {
    setMessage(kScannerKeyringLocked, 8, UiMessageSeverity::Warning);
    return DeviceServiceRestart::KeyringLocked;
  }
  // Most people have no scanner, so there is nothing to tell them.
  if (inventatoryScanConfig_.setupComplete) {
    setMessage("The scanner can't connect until its token is saved. Press R to try again", 6,
               UiMessageSeverity::Warning);
  }
  return DeviceServiceRestart::DisabledUntilPaired;
}

DeviceServiceRestart App::restartDeviceService() {
  mdnsService_.stop();
  server_.stop();
  if (!inventatoryScanConfig_.setupComplete || inventatoryScanConfig_.token.empty() || scannerCredentialSavePending_) {
    return reportScannerServiceOff();
  }
  if (!startScannerServer()) {
    setMessage("The scanner can't connect right now. Everything else works", 6);
    return DeviceServiceRestart::Failed;
  }
  const auto boundAddresses = server_.addresses();
  if (!boundAddresses.empty() && mdnsService_.start(server_.port(), boundAddresses.front())) {
    setMessage("The scanner can connect again", 5);
  } else {
    setMessage("The scanner can connect, but it may not find this computer by itself", 5);
  }
  dirty_ = true;
  return DeviceServiceRestart::Restarted;
}

}  // namespace inventatory
