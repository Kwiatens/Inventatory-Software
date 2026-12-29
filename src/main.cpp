// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "App.h"
#include "platform/system/UpdateService.h"
#include "platform/system/Console.h"
#include "platform/system/ProcessLocale.h"

#include <cstdlib>
#include <filesystem>
#include <functional>
#include <string>
#include <iostream>

namespace {

// A failed launch runs in a window that closes on exit, so the reason is held on screen briefly.
void reportLaunchProblem(const std::string& message, int holdMs) {
  std::cerr << message << '\n';
  if (holdMs <= 0) return;
  std::cerr << "Press Enter to close this window.\n";
  inventatory::waitForAcknowledgement(holdMs);
}

constexpr const char* kCloseItYourself =
#ifdef _WIN32
    "Close 'inventatory' in the Task Manager and start Inventatory again.";
#else
    "Close the 'inventatory' process in the system monitor, or with `pkill -x inventatory`, and start Inventatory again.";
#endif

// Announces the wait with a dot per second, so a slow handover does not look like a hang.
std::function<void(int)> waitingDots(const char* announcement, bool& announced) {
  return [announcement, &announced](int) {
    if (!announced) {
      std::cout << announcement << std::flush;
      announced = true;
    }
    std::cout << '.' << std::flush;
  };
}

// Takes the workspace from a running background service. Returns false if it still runs afterwards.
bool takeOverFromBackgroundService(inventatory::BackgroundController& controller) {
  // The long grace period matters only when busy. A service that never answers is terminated,
  // which leaves SQLite and the state files consistent.
  constexpr int kGracefulMs = 12000;
  constexpr int kForcedMs = 3000;
  bool announced = false;
  const auto result = controller.stopBackgroundService(kGracefulMs, kForcedMs,
                                                       waitingDots("Closing Inventatory in the background", announced));
  if (announced) std::cout << '\n';
  switch (result) {
    case inventatory::BackgroundStopResult::NotRunning:
    case inventatory::BackgroundStopResult::Stopped: return true;
    case inventatory::BackgroundStopResult::Forced:
      std::cerr << "Inventatory in the background didn't respond, so it was closed.\n";
      return true;
    case inventatory::BackgroundStopResult::Failed: break;
  }
  reportLaunchProblem(std::string("Inventatory is still running in the background and couldn't be closed.\n") +
                          kCloseItYourself,
                      60000);
  return false;
}

// Takes the workspace from Inventatory open in another window, which saves and closes. A window that
// is lost, hidden or stuck is terminated, so starting Inventatory always opens it.
bool takeOverFromOtherWindow(inventatory::BackgroundController& controller) {
  // Closing saves and stops network work within a few seconds; the rest is margin.
  constexpr int kGracefulMs = 8000;
  constexpr int kForcedMs = 3000;
  bool announced = false;
  const auto result = controller.stopInteractiveInstance(kGracefulMs, kForcedMs,
                                                         waitingDots("Closing Inventatory in your other window",
                                                                     announced));
  if (announced) std::cout << '\n';
  switch (result) {
    case inventatory::BackgroundStopResult::NotRunning:
    case inventatory::BackgroundStopResult::Stopped: return true;
    case inventatory::BackgroundStopResult::Forced:
      std::cerr << "Your other Inventatory window didn't respond, so it was closed.\n";
      return true;
    case inventatory::BackgroundStopResult::Failed: break;
  }
  reportLaunchProblem(std::string("Inventatory is still open in another window and couldn't be closed.\n") +
                          kCloseItYourself,
                      60000);
  return false;
}

int runInventatory(bool startInBackground, std::filesystem::path& updateMarkerPath) {
  inventatory::BackgroundController backgroundController;
#ifndef _WIN32
  // A background service waits while a terminal session owns the workspace, then takes over.
  if (startInBackground) backgroundController.waitForWorkspaceRelease();
#else
  if (startInBackground && backgroundController.interactiveInstanceRunning()) return 0;
#endif
  if (!backgroundController.acquireSingleInstance(startInBackground)) {
    if (startInBackground) return 0;
    if (!takeOverFromOtherWindow(backgroundController)) return 1;
    if (!backgroundController.acquireSingleInstance(false)) {
      reportLaunchProblem("Inventatory was just opened somewhere else, so this window will close.", 15000);
      return 0;
    }
  }
  if (!startInBackground && !takeOverFromBackgroundService(backgroundController)) return 1;
  inventatory::App app(startInBackground, backgroundController);
  const int exitCode = app.run();
  if (app.updateInstallerLaunched()) updateMarkerPath = app.updateMarkerPath();
  if (app.workAbandoned() && updateMarkerPath.empty()) {
    // A network worker outlived the shutdown deadline. Everything is saved, and destroying App would
    // block on that worker.
    std::cout.flush();
    std::cerr.flush();
    std::_Exit(exitCode);
  }
  return exitCode;
}

}  // namespace

int main(int argc, char* argv[]) {
  if (argc == 2 && std::string(argv[1]) == "--version") {
#ifdef Inventatory_VERSION_STRING
    std::cout << Inventatory_VERSION_STRING << '\n';
#else
    std::cout << "dev\n";
#endif
    return 0;
  }
  const bool startInBackground = argc == 2 && std::string(argv[1]) == "--background";
#ifndef _WIN32
  if (!startInBackground && !inventatory::ensureTerminalAttached(argc, argv)) {
    return 1;
  }
#endif
  if (!inventatory::applyProcessLocale()) {
    // The background service draws no UI, so a missing UTF-8 locale must not stop it.
    // A restart loop would silently disable Scan R1 bridging.
    if (!startInBackground) {
      std::cerr
          << "Inventatory needs a terminal with UTF-8. Set LANG to a UTF-8 locale, like en_US.UTF-8, and start it again.\n";
      return 1;
    }
  }
  std::filesystem::path updateMarkerPath;
  const int exitCode = runInventatory(startInBackground, updateMarkerPath);
  // Relaunch only after the app and single-instance lock are fully torn down.
  if (!updateMarkerPath.empty()) inventatory::relaunchAfterUpdate(updateMarkerPath);
  return exitCode;
}
