// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Start, main loop and shutdown.

#include "App.h"
#include "import/csv/CsvFormat.h"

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
#include <iostream>
#include <utility>
#include <thread>

namespace inventatory {

using namespace std;

namespace {

KeyEvent translateEvent(const ftxui::Event& event) {
  static const std::pair<ftxui::Event, KeyType> kKeys[] = {
      {ftxui::Event::Return, KeyType::Enter},
      {ftxui::Event::Escape, KeyType::Escape},
      {ftxui::Event::CtrlH, KeyType::CtrlBackspace},
      {ftxui::Event::CtrlZ, KeyType::CtrlZ},
      {ftxui::Event::Tab, KeyType::Tab},
      {ftxui::Event::TabReverse, KeyType::TabReverse},
      {ftxui::Event::ArrowUp, KeyType::Up},
      {ftxui::Event::ArrowDown, KeyType::Down},
      {ftxui::Event::ArrowLeft, KeyType::Left},
      {ftxui::Event::ArrowRight, KeyType::Right},
      {ftxui::Event::Home, KeyType::Home},
      {ftxui::Event::End, KeyType::End},
      {ftxui::Event::PageUp, KeyType::PageUp},
      {ftxui::Event::PageDown, KeyType::PageDown},
      {ftxui::Event::Delete, KeyType::Delete},
  };
  for (const auto& [key, type] : kKeys) {
    if (event == key) return {type, '\0', {}};
  }
  if (event == ftxui::Event::Backspace) {
    return {controlModifierPressed() ? KeyType::CtrlBackspace : KeyType::Backspace, '\0', {}};
  }
  if (event.is_character() && !event.character().empty()) {
    const auto& text = event.character();
    return {KeyType::Character, text.size() == 1 ? text[0] : '\0', text};
  }
  return {KeyType::Unknown, '\0', {}};
}

}  // namespace

int App::run() {
#if defined(_WIN32)
  // Windows Terminal does not advertise truecolor, so set it before any RGB color is built.
  // Otherwise FTXUI falls back to ANSI and collapses the palette.
  ftxui::Terminal::SetColorSupport(ftxui::Terminal::Color::TrueColor);
#endif
  if (!startInBackground_) {
    initializeConsoleWindow();
#ifndef _WIN32
    if (settings_.completedOnboardingVersion >= 1) {
      string shortcutError;
      createDesktopShortcut(shortcutError);
    }
#endif
  }
  running_ = true;
  if (startInBackground_ && backgroundController_.interactiveInstanceRunning()) {
    running_ = false;
  }
  // Rewrite the startup entry only once a background choice is recorded, so a fresh
  // install never removes an existing one.
  if (settings_.backgroundConsentAsked || settings_.backgroundServiceEnabled) {
    string startupError;
    if (!setBackgroundStartupEnabled(settings_.backgroundServiceEnabled, startupError)) {
      setMessage("Couldn't change what starts with your computer: " + startupError, 5);
    }
  }
  // Windows sign-in launches with --background: no FTXUI, only the Scan R1 bridge and tray.
  const bool backgroundStarted = backgroundController_.start(
      startInBackground_ || settings_.backgroundServiceEnabled, startInBackground_,
      [this] { backgroundQuitRequested_.store(true); }, [this] { foregroundRequested_.store(true); });
  bool backgroundServiceUnavailable = false;
  if (!backgroundStarted && startInBackground_) {
    // A background process its controller cannot reach can never be told to quit, so it exits.
    // The saved preference stays: the failure may be transient (e.g. not ready at sign-in).
    cerr << "Inventatory background service could not start its controller; exiting.\n";
    running_ = false;
    backgroundServiceUnavailable = true;
  } else if (!backgroundStarted && settings_.backgroundServiceEnabled) {
    // The saved setting must not claim a background bridge that failed to start.
    settings_.backgroundServiceEnabled = false;
    settingsDraft_.backgroundServiceEnabled = false;
    string startupError;
    setBackgroundStartupEnabled(false, startupError);
    if (!saveAppSettings(settingsPath_, settings_)) {
      appSettingsSavePending_ = true;
    }
    setMessage("The background service doesn't work here, so it's off now", 7);
  }

  if (backgroundServiceUnavailable) {
    // Skip the loop; shutdown below still stops services and saves.
  } else if (startInBackground_) {
    runBackgroundLoop();
  } else {
    runInteractiveLoop();
  }

  const bool finalSaveSucceeded = stopAndSave();
  // A window that handed over to a new launch leaves the background service to that window.
  const bool handedOver = backgroundController_.handoverRequested();
  backgroundController_.stop();
  if (finalSaveSucceeded && !updateInstallerLaunched_ && !startInBackground_ && !handedOver &&
      settings_.backgroundServiceEnabled) {
    if (!backgroundController_.restartAsBackgroundService()) {
      settings_.backgroundServiceEnabled = false;
      settingsDraft_.backgroundServiceEnabled = false;
      string startupError;
      setBackgroundStartupEnabled(false, startupError);
      if (!saveAppSettings(settingsPath_, settings_)) {
        cerr << "Inventatory could not disable the unavailable background service preference: "
             << (startupError.empty() ? "settings save failed" : startupError) << '\n';
      }
      cerr << "Inventatory background service failed to start after shutdown" << '\n';
      return 1;
    }
  }
  return finalSaveSucceeded && !backgroundServiceUnavailable ? 0 : 1;
}

bool App::stopAndSave() {
  // Stop producers before the final save, so no late callback mutates the store after the snapshot.
  // Drop parked device reports first.
  scannerLink_.dropContacts();
  mdnsService_.stop();
  server_.stop();
  // Update work is cancelled rather than waited for, within the same deadline.
  const auto shutdownDeadline = chrono::steady_clock::now() + chrono::seconds(3);
  stopUpdateWorkUntil(shutdownDeadline);
  stopWorkspaceBoundWorkUntil(shutdownDeadline);
  // Without the folder nothing was loaded, so there is nothing to save either.
  if (discardOnExit_ || folderTrouble_ != FolderTrouble::None || saveWhatWaits()) return true;
  // No frame is left to show this, so report on stderr and keep the state until App destruction.
  cerr << "Your last changes couldn't be saved: "
       << (persistenceError_.empty() ? "there was no reason given" : persistenceError_) << '\n';
  return false;
}

void App::processBackgroundWork() {
  if (inventoryRecoveryRequired_) {
    clearMessageIfExpired();
    openFolderWhenItIsBack();
    return;
  }
  processDeviceRequests();
  if (!discardOnExit_ && inventorySaver_.retryDue(chrono::steady_clock::now())) {
    retrySaveState(true);
    if (inputMode_ == InputMode::ExitConfirmation && !hasPendingPersistence()) inputMode_ = InputMode::None;
  }
  processDeviceSyncEvents();
  clearMessageIfExpired();
  updatePages();
  processUpdateCheck();
  processSoftwareUpdate();
  processScanFirmwareCheck();
  processScanFirmwareDownload();
  processScanFirmwareTransfer();
  processBleProvisioning();
  finishSupplierTest(VendorSetupVendor::DigiKey, "DigiKey");
  finishSupplierTest(VendorSetupVendor::Tme, "TME");
  finishSupplierTest(VendorSetupVendor::Mouser, "Mouser");
  processScanDigiKeyEnrichment();
  processDigiKeyRefresh();
  processTmeRefresh();
  processMouserRefresh();
  processOfferRefresh();
  processVendorNotices();
  processImportLookup();
  processVendorLookup();
  processBomPartPicker();
  processPrinterWork();
  showSlotNews();
}

void App::runBackgroundLoop() {
  while (running_) {
    if (backgroundController_.interactiveInstanceRunning()) {
      running_ = false;
      break;
    }
    if (backgroundQuitRequested_.exchange(false)) {
      running_ = false;
      break;
    }
    if (foregroundRequested_.exchange(false)) {
      runInteractiveLoop();
      continue;
    }
    processBackgroundWork();
    this_thread::sleep_for(chrono::milliseconds(100));
  }
}

void App::runInteractiveLoop() {
  initializeConsoleWindow();
  auto screen = ftxui::ScreenInteractive::Fullscreen();
  screen.ForceHandleCtrlZ(false);
  screen.TrackMouse();
  droppingInput_ = 0;
  setAfterWaitingInput([&screen](function<void()> task) { screen.Post(move(task)); });
  time_t drawnSecond = 0;
  auto renderer = ftxui::Renderer([this, &drawnSecond] {
    dirty_ = false;
    drawnSecond = time(nullptr);
    return renderUi();
  });
  // A file dropped on the terminal arrives as typed characters. A path-looking start is held back for a
  // moment; if the burst turns out to be a file path the import starts, otherwise the keys are replayed.
  struct HeldKeys {
    vector<KeyEvent> keys;
    string text;
    chrono::steady_clock::time_point last;
  } held;
  const auto kBurstGap = chrono::milliseconds(40);
#ifdef _WIN32
  constexpr bool kWindows = true;
#else
  constexpr bool kWindows = false;
#endif
  const auto flushHeld = [this, &held] {
    if (held.keys.empty()) return;
    auto keys = move(held.keys);
    auto text = move(held.text);
    held.keys.clear();
    held.text.clear();
    if (keys.size() >= 3 && importDroppedText(text)) return;
    // A path with a drive letter is never a row of shortcuts, also when there is no file there.
    const auto path = parseDroppedPath(text);
    if (keys.size() >= 4 && path && isWindowsPath(path->u8string())) {
      setMessage("There is no file to open at that path", 6, UiMessageSeverity::Warning);
      return;
    }
    for (const auto& key : keys) handleKey(key);
  };
  auto component = ftxui::CatchEvent(renderer, [this, &screen, &held, &flushHeld, kBurstGap](ftxui::Event event) {
    if (event == ftxui::Event::Custom) return true;  // a tick asks for a new frame
    const auto now = chrono::steady_clock::now();
    if (!held.keys.empty() && now - held.last > kBurstGap) {
      flushHeld();
      if (!running_) screen.ExitLoopClosure()();
    }
    if (!event.is_mouse()) {
      const auto typed = translateEvent(event);
      // The whole UTF-8 text, so that a folder name with other letters doesn't break the path apart.
      const bool character = typed.type == KeyType::Character && !typed.text.empty();
      const bool enter = typed.type == KeyType::Enter;
      if (!held.keys.empty() && (character || enter)) {
        held.keys.push_back(typed);
        held.text += enter ? string("\n") : typed.text;
        held.last = now;
        // A shortcut that started with a drive letter's key goes on as soon as the next key shows what it is.
        if (!enter && !mayBeDroppedPath(held.text, kWindows)) flushHeld();
        return true;
      }
      if (!held.keys.empty()) flushHeld();
      if (held.keys.empty() && character && inputMode_ == InputMode::None && !formOpen() && droppingInput_ == 0 &&
          mayBeDroppedPath(typed.text, kWindows)) {
        held.keys.push_back(typed);
        held.text += typed.text;
        held.last = now;
        return true;
      }
    }
    if (event.is_mouse()) {
      return handleMouse(event.mouse());
    }

    const auto key = translateEvent(event);
    if (key.type == KeyType::Unknown && event != ftxui::Event::Escape) {
      return false;
    }

    handleKey(key);
    if (!running_) {
      screen.ExitLoopClosure()();
    }
    return true;
  });

  // Background work, ten times a second. FTXUI draws a frame for every event but not for a posted
  // function, so an idle window is drawn only when something changed, while something moves, and
  // once a second for the clock in the header, ages and progress counters.
  const auto tick = [this, &screen, &held, &flushHeld, &drawnSecond] {
    if (!held.keys.empty()) {
      flushHeld();
      dirty_ = true;
    }
    if (foregroundRequested_.exchange(false)) {
      // Another launch found this window open; ask the desktop to draw attention.
      requestTerminalAttention();
    }
    if (backgroundQuitRequested_.exchange(false)) {
      running_ = false;
      screen.ExitLoopClosure()();
      return;
    }
    processBackgroundWork();
    if (!running_) {
      screen.ExitLoopClosure()();
      return;
    }
    if (dirty_ || time(nullptr) != drawnSecond) screen.PostEvent(ftxui::Event::Custom);
  };

  thread ticker([this, &screen, &tick] {
    while (running_) {
      screen.Post(tick);
      this_thread::sleep_for(chrono::milliseconds(100));
    }
  });

  screen.Loop(component);
  running_ = false;
  setAfterWaitingInput({});
  if (ticker.joinable()) {
    ticker.join();
  }
}

}  // namespace inventatory
