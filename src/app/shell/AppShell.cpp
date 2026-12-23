// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Inventatory - Application shell rendering and foreground/background loops.

#include "App.h"

#include "core/vendor/VendorRateLimits.h"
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
      setMessage("Unable to update the background startup service: " + startupError, 5);
    }
  }
  // Windows sign-in launches with --background: no FTXUI, only the Scan R1 bridge and tray.
  const bool backgroundStarted = backgroundController_.start(
      startInBackground_ || settings_.backgroundServiceEnabled, startInBackground_, [this] {
        backgroundQuitRequested_.store(true);
      }, [this] { foregroundRequested_.store(true); });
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
    setMessage("Background service unavailable; it was disabled", 7);
  }

  if (backgroundServiceUnavailable) {
    // Skip the loop; shutdown below still stops services and saves.
  } else if (startInBackground_) {
    runBackgroundLoop();
  } else {
    runInteractiveLoop();
  }

  // Stop producers before the final save, so no late callback mutates the store after the snapshot.
  // Drop parked device reports first.
  cancelPendingDeviceRequests();
  mdnsService_.stop();
  server_.stop();
  // Update work is cancelled rather than waited for, within the same deadline.
  const auto shutdownDeadline = chrono::steady_clock::now() + chrono::seconds(3);
  stopUpdateWorkUntil(shutdownDeadline);
  stopWorkspaceBoundWorkUntil(shutdownDeadline);
  const bool finalSaveSucceeded = discardOnExit_ || saveState();
  if (!finalSaveSucceeded) {
    // No frame is left to show this, so report on stderr and keep the state until App destruction.
    cerr << "Inventatory shutdown save failed: "
         << (persistenceError_.empty() ? "unknown persistence error" : persistenceError_) << '\n';
  }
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

void App::processBackgroundWork() {
  if (inventoryRecoveryRequired_) {
    clearMessageIfExpired();
    return;
  }
  processDeviceRequests();
  if (!discardOnExit_ && inventorySaver_.retryDue(chrono::steady_clock::now())) {
    retrySaveState();
    if (exitSavePending_ && !hasPendingPersistence()) {
      exitSavePending_ = false;
      inputMode_ = InputMode::None;
    }
  }
  processDeviceSyncEvents();
  clearMessageIfExpired();
  clearDeleteConfirmationIfExpired();
  processUpdateCheck();
  processSoftwareUpdate();
  processScanFirmwareCheck();
  processScanFirmwareDownload();
  processScanFirmwareTransfer();
  processBleProvisioning();
  finishSupplierTest(digiKeyTestFuture_, "DigiKey");
  finishSupplierTest(tmeTestFuture_, "TME");
  finishSupplierTest(mouserTestFuture_, "Mouser");
  processScanDigiKeyEnrichment();
  processDigiKeyRefresh();
  processTmeRefresh();
  processMouserRefresh();
  processOfferRefresh();
  processVendorNotices();
  processImportSync();
  processVendorLookup();
  processBomPartPicker();
  processPrinterWork();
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
  time_t drawnSecond = 0;
  bool animating = false;
  auto renderer = ftxui::Renderer([this, &drawnSecond, &animating] {
    dirty_ = false;
    drawnSecond = time(nullptr);
    uiTakeAnimationClockRead();
    auto frame = renderUi();
    animating = uiTakeAnimationClockRead();
    return frame;
  });
  // A file dropped on the terminal arrives as typed characters. A path-looking start is held back for a
  // moment; if the burst turns out to be a file path the import starts, otherwise the keys are replayed.
  struct HeldKeys {
    vector<KeyEvent> keys;
    string text;
    chrono::steady_clock::time_point last;
  } held;
  const auto kBurstGap = chrono::milliseconds(40);
  const auto flushHeld = [this, &held] {
    if (held.keys.empty()) return;
    auto keys = move(held.keys);
    auto text = move(held.text);
    held.keys.clear();
    held.text.clear();
    if (keys.size() >= 3 && importDroppedText(text)) return;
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
      const bool character = typed.type == KeyType::Character && typed.ch != '\0';
      const bool enter = typed.type == KeyType::Enter;
      if (!held.keys.empty() && (character || enter)) {
        held.keys.push_back(typed);
        held.text.push_back(enter ? '\n' : typed.ch);
        held.last = now;
        return true;
      }
      if (!held.keys.empty()) flushHeld();
      if (held.keys.empty() && character && inputMode_ == InputMode::None &&
          (typed.ch == '/' || typed.ch == '\'' || typed.ch == '"')) {
        held.keys.push_back(typed);
        held.text.push_back(typed.ch);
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
  const auto tick = [this, &screen, &held, &flushHeld, &drawnSecond, &animating] {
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
    updateWizardTransition();
    processBackgroundWork();
    if (!running_) {
      screen.ExitLoopClosure()();
      return;
    }
    if (dirty_ || animating || time(nullptr) != drawnSecond) screen.PostEvent(ftxui::Event::Custom);
  };

  thread ticker([this, &screen, &tick] {
    while (running_) {
      screen.Post(tick);
      // Tick faster only while the wordmark reveal animates.
      this_thread::sleep_for(chrono::milliseconds(wordmarkRevealRunning() ? 33 : 100));
    }
  });

  screen.Loop(component);
  running_ = false;
  if (ticker.joinable()) {
    ticker.join();
  }
}

void App::processVendorNotices() {
  for (const auto& notice : VendorRateLimits::instance().takeNotices()) {
    setMessage(notice.text, 10, notice.limitReached ? UiMessageSeverity::Error : UiMessageSeverity::Warning);
  }
}

}  // namespace inventatory
